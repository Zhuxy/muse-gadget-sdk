/*
 * Ian's TTS fetch task. See ian_tts.h.
 *
 * One job at a time. The job's text is split into sentence chunks of at most
 * CHUNK_CHARS Unicode code points (the backend truncates at 600), each chunk
 * is one POST, and the streamed 24 kHz PCM16 is resampled to 16 kHz into a
 * PSRAM ring buffer that muse_chat_session.cpp drains at speaker pace.
 * Any failure ends the job as IAN_TTS_FAILED; the session falls back to
 * silent caption pacing when no audio was produced, or finishes the message
 * after the partial audio when some was.
 *
 * Memory: ring, job text and task stack live in PSRAM. The HTTP/TLS session
 * is the one unavoidable internal-RAM consumer (mbedTLS allocations go to
 * PSRAM via CONFIG_MBEDTLS_EXTERNAL_MEM_ALLOC, already in sdkconfig.defaults);
 * buffers are kept small because internal RAM on the 2.16 board settles at
 * roughly 14-35 KB free with Wi-Fi and the tunnel up.
 *
 * Persona (ian_persona.h): snapshotted when the job starts, so switching
 * mid-sentence never changes the voice halfway. Danbai speaks with the
 * female preset voice Mia and the last chunk of the message carries
 * "meow":true (the backend appends a meow); every request names the
 * persona so the backend can tell the two apart. Daneel keeps
 * CONFIG_IAN_TTS_VOICE (Dean) and never meows.
 */

#include "ian_tts.h"
#include "ian_persona.h"

#if CONFIG_IAN_TTS

#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "esp_timer.h"

#include "cJSON.h"
#include "esp_crt_bundle.h"
#include "esp_heap_caps.h"
#include "esp_http_client.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/idf_additions.h"
#include "freertos/semphr.h"
#include "freertos/task.h"

static const char *TAG = "ian_tts";

#define IN_RATE 24000
#define OUT_RATE 16000
#define CHUNK_CHARS 500          /* backend truncates at 600 code points */
#define FIRST_CHUNK_CHARS 60     /* ian: small first chunk -> first audio sooner */
#define TEXT_CAP 4096            /* spoken text cap, bytes (reply text kept is 1 KB on this board) */
#define RING_FRAMES (192 * 1024 / 2)  /* 192 KB of 16 kHz PCM in PSRAM: 6 s */
#define HTTP_TIMEOUT_MS 12000
#define READ_BYTES 2048          /* one HTTP read: ~42 ms of 24 kHz audio */
#define TASK_STACK 12288

/* ---- Ring buffer (producer: TTS task, consumer: session task) ---- */

static int16_t *s_ring;
static size_t s_head;            /* write index, frames */
static size_t s_tail;            /* read index, frames */
static size_t s_count;           /* frames buffered */
static SemaphoreHandle_t s_lock;

static size_t ring_space(void)
{
    return RING_FRAMES - s_count;
}

/* ---- Job state ---- */

static char *s_text;             /* PSRAM, TEXT_CAP */
static _Atomic int s_job_persona; /* ian_persona_t, snapshotted at job start */
static _Atomic uint32_t s_job_gen;
static _Atomic int s_state;      /* ian_tts_state_t */
static _Atomic bool s_cancel;
static _Atomic uint32_t s_produced;
static SemaphoreHandle_t s_wake; /* given when a job is posted */
static bool s_task_started;

bool ian_tts_available(void)
{
    return CONFIG_IAN_TTS_TOKEN[0] != '\0' && CONFIG_IAN_TTS_URL[0] != '\0';
}

static bool ensure_started(void)
{
    if (s_task_started) {
        return true;
    }
    s_ring = heap_caps_malloc(RING_FRAMES * sizeof(int16_t), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    s_text = heap_caps_malloc(TEXT_CAP, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    s_lock = xSemaphoreCreateMutex();
    s_wake = xSemaphoreCreateBinary();
    if (!s_ring || !s_text || !s_lock || !s_wake) {
        ESP_LOGE(TAG, "allocation failed");
        return false;
    }
    extern void ian_tts_task(void *arg);
    if (xTaskCreatePinnedToCoreWithCaps(ian_tts_task, "ian_tts", TASK_STACK, NULL, 4, NULL, 1,
                                        MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT) != pdPASS) {
        ESP_LOGE(TAG, "task create failed");
        return false;
    }
    s_task_started = true;
    return true;
}

bool ian_tts_start(const char *text, uint32_t gen)
{
    if (!ian_tts_available() || !text || !text[0]) {
        return false;
    }
    if (atomic_load(&s_state) == IAN_TTS_RUNNING) {
        ESP_LOGW(TAG, "busy, dropping");   /* previous job not settled yet */
        return false;   /* one message at a time; caller paces silently */
    }
    if (!ensure_started()) {
        return false;
    }
    strlcpy(s_text, text, TEXT_CAP);
    xSemaphoreTake(s_lock, portMAX_DELAY);
    s_head = s_tail = s_count = 0;
    xSemaphoreGive(s_lock);
    atomic_store(&s_produced, 0);
    atomic_store(&s_cancel, false);
    atomic_store(&s_job_persona, (int)ian_persona_get());
    atomic_store(&s_job_gen, gen);
    atomic_store(&s_state, IAN_TTS_RUNNING);
    xSemaphoreGive(s_wake);
    return true;
}

void ian_tts_cancel(uint32_t gen)
{
    if (atomic_load(&s_job_gen) != gen) {
        return;
    }
    atomic_store(&s_cancel, true);
    if (s_lock) {
        xSemaphoreTake(s_lock, portMAX_DELAY);
        s_head = s_tail = s_count = 0;
        xSemaphoreGive(s_lock);
    }
    if (atomic_load(&s_state) != IAN_TTS_RUNNING) {
        atomic_store(&s_state, IAN_TTS_IDLE);
    }
    /* A running job notices s_cancel and settles to IDLE itself. */
}

ian_tts_state_t ian_tts_state(uint32_t gen)
{
    if (atomic_load(&s_job_gen) != gen) {
        return IAN_TTS_IDLE;
    }
    return (ian_tts_state_t)atomic_load(&s_state);
}

size_t ian_tts_read(int16_t *dst, size_t max_frames)
{
    if (!s_ring || !max_frames) {
        return 0;
    }
    xSemaphoreTake(s_lock, portMAX_DELAY);
    size_t n = s_count < max_frames ? s_count : max_frames;
    size_t first = RING_FRAMES - s_tail;
    if (first > n) {
        first = n;
    }
    memcpy(dst, s_ring + s_tail, first * sizeof(int16_t));
    if (n > first) {
        memcpy(dst + first, s_ring, (n - first) * sizeof(int16_t));
    }
    s_tail = (s_tail + n) % RING_FRAMES;
    s_count -= n;
    xSemaphoreGive(s_lock);
    return n;
}

size_t ian_tts_buffered(void)
{
    if (!s_lock) {
        return 0;
    }
    xSemaphoreTake(s_lock, portMAX_DELAY);
    size_t n = s_count;
    xSemaphoreGive(s_lock);
    return n;
}

uint32_t ian_tts_frames_produced(void)
{
    return atomic_load(&s_produced);
}

/* ---- Producer side ---- */

/* Push resampled frames, waiting for room; false when cancelled. */
static bool ring_push(const int16_t *pcm, size_t frames)
{
    size_t off = 0;
    while (off < frames) {
        if (atomic_load(&s_cancel)) {
            return false;
        }
        xSemaphoreTake(s_lock, portMAX_DELAY);
        size_t space = ring_space();
        size_t n = frames - off < space ? frames - off : space;
        size_t first = RING_FRAMES - s_head;
        if (first > n) {
            first = n;
        }
        memcpy(s_ring + s_head, pcm + off, first * sizeof(int16_t));
        if (n > first) {
            memcpy(s_ring, pcm + off + first, (n - first) * sizeof(int16_t));
        }
        s_head = (s_head + n) % RING_FRAMES;
        s_count += n;
        xSemaphoreGive(s_lock);
        off += n;
        if (off < frames) {
            vTaskDelay(pdMS_TO_TICKS(10));   /* speaker drains at real time */
        }
    }
    atomic_fetch_add(&s_produced, (uint32_t)frames);
    return true;
}

/* Linear resampler 24 kHz -> 16 kHz, state carried across reads/chunks. */
typedef struct {
    uint32_t pos;    /* Q16 input position relative to the next input block */
    int16_t prev;
} resampler_t;

static size_t resample24to16(resampler_t *r, const int16_t *in, size_t n, int16_t *out)
{
    const uint32_t step = (uint32_t)(((uint64_t)IN_RATE << 16) / OUT_RATE);
    size_t o = 0;
    if (!n) {
        return 0;
    }
    while ((r->pos >> 16) < n) {
        size_t i = r->pos >> 16;
        int32_t a = i ? in[i - 1] : r->prev;
        int32_t b = in[i];
        out[o++] = (int16_t)(a + (int32_t)(((int64_t)(b - a) * (int64_t)(r->pos & 0xffff)) >> 16));
        r->pos += step;
    }
    r->pos -= n << 16;
    r->prev = in[n - 1];
    return o;
}

/*
 * Light cleanup so markup is not read aloud: drop [[hatch_widget:...]]
 * markers, markdown emphasis/heading/backtick characters and bare URLs.
 * In place; returns the new length. Deliberately conservative: anything
 * unrecognised is spoken as-is.
 */
static size_t clean_text(char *s)
{
    char *r = s, *w = s;
    while (*r) {
        if (strncmp(r, "[[hatch_widget:", 15) == 0) {
            char *end = strstr(r, "]]");
            if (!end) {
                break;
            }
            r = end + 2;
            continue;
        }
        if (strncmp(r, "http://", 7) == 0 || strncmp(r, "https://", 8) == 0) {
            while (*r && *r != ' ' && *r != '\n' && *r != '\t') {
                r++;
            }
            continue;
        }
        char c = *r++;
        if (c == '*' || c == '#' || c == '`' || c == '>' || c == '_') {
            continue;
        }
        *w++ = c;
    }
    *w = '\0';
    /* Collapse the whitespace the removals may have doubled. */
    r = w = s;
    bool space = true;   /* also trims the front */
    while (*r) {
        if (*r == ' ' || *r == '\t' || *r == '\r') {
            if (!space) {
                *w++ = ' ';
                space = true;
            }
            r++;
        } else {
            *w++ = *r++;
            space = false;
        }
    }
    while (w > s && (w[-1] == ' ' || w[-1] == '\n')) {
        w--;
    }
    *w = '\0';
    return (size_t)(w - s);
}

/* UTF-8 code points in s[0..n). */
static size_t utf8_chars(const char *s, size_t n)
{
    size_t chars = 0;
    for (size_t i = 0; i < n; i++) {
        if (((unsigned char)s[i] & 0xc0) != 0x80) {
            chars++;
        }
    }
    return chars;
}

/*
 * Length in bytes of the next chunk: up to CHUNK_CHARS code points, cut at
 * the last sentence end (。！？.!? or newline) past half the budget when one
 * exists, never inside a UTF-8 sequence.
 */
static size_t next_chunk(const char *s, size_t len, size_t budget)
{
    size_t chars = 0, i = 0, last_break = 0;
    while (i < len && chars < budget) {
        unsigned char c = (unsigned char)s[i];
        size_t step = c < 0x80 ? 1 : (c & 0xe0) == 0xc0 ? 2 : (c & 0xf0) == 0xe0 ? 3 : 4;
        if (i + step > len) {
            step = len - i;
        }
        bool sentence_end = (step == 1 && (c == '.' || c == '!' || c == '?' || c == ',' || c == ';' || c == '\n')) ||
                            (step == 3 && memcmp(s + i, "，", 3) == 0) ||
                            (step == 3 && memcmp(s + i, "、", 3) == 0) ||
                            (step == 3 && memcmp(s + i, "；", 3) == 0) ||
                            (step == 3 && memcmp(s + i, "。", 3) == 0) ||
                            (step == 3 && memcmp(s + i, "！", 3) == 0) ||
                            (step == 3 && memcmp(s + i, "？", 3) == 0);
        i += step;
        chars++;
        if (sentence_end && chars > budget / 3) {
            last_break = i;
        }
    }
    if (i >= len) {
        return len;
    }
    return last_break ? last_break : i;
}

/*
 * POST one chunk and stream its PCM into the ring. False on any failure.
 * `persona` is the job's snapshot; `last` marks the message's final chunk
 * (only whitespace after it), which is where Danbai's meow goes.
 */
static bool fetch_chunk(const char *text, size_t len, ian_persona_t persona,
                        bool last, resampler_t *rs, uint8_t *read_buf,
                        int16_t *pcm_out)
{
    cJSON *root = cJSON_CreateObject();
    if (!root) {
        return false;
    }
    /* cJSON needs a NUL-terminated copy of the chunk. */
    char *chunk = heap_caps_malloc(len + 1, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!chunk) {
        cJSON_Delete(root);
        return false;
    }
    memcpy(chunk, text, len);
    chunk[len] = '\0';
    bool danbai = persona == IAN_PERSONA_DANBAI;
    cJSON_AddStringToObject(root, "text", chunk);
    cJSON_AddStringToObject(root, "voice", danbai ? "Mia" : CONFIG_IAN_TTS_VOICE);
    cJSON_AddStringToObject(root, "persona", ian_persona_name(persona));
    if (danbai && last) {
        cJSON_AddBoolToObject(root, "meow", true);
    }
    cJSON_AddStringToObject(root, "format", "pcm16");
    char *body = cJSON_PrintUnformatted(root);
    cJSON_Delete(root);
    heap_caps_free(chunk);
    if (!body) {
        return false;
    }

    esp_http_client_config_t cfg = {
        .url = CONFIG_IAN_TTS_URL,
        .method = HTTP_METHOD_POST,
        .timeout_ms = HTTP_TIMEOUT_MS,
        .buffer_size = 2048,
        .buffer_size_tx = 2048,
        .crt_bundle_attach = esp_crt_bundle_attach,
        .disable_auto_redirect = true,
        /* No .transport: direct connection, bypassing the network proxy. */
    };
    /* ian: keep one client (and its TLS session) across chunks and turns;
     * a fresh handshake on this CPU costs most of the subtitle->voice gap. */
    static esp_http_client_handle_t c;
    cfg.keep_alive_enable = true;

    bool ok = false;
    size_t body_len = strlen(body);
    int64_t t0 = esp_timer_get_time();
    uint32_t produced_before = atomic_load(&s_produced);
    /* ian: a kept-alive connection the backend/Caddy has since closed
     * fails open/write/fetch_headers on first use after an idle gap.
     * Retry exactly once on a fresh connection when this chunk has not
     * produced audio yet, instead of losing the whole message's voice. */
    for (int attempt = 0; attempt < 2; attempt++) {
        if (!c) {
            c = esp_http_client_init(&cfg);
            if (!c) {
                cJSON_free(body);
                return false;
            }
            char auth[sizeof("Bearer ") + sizeof(CONFIG_IAN_TTS_TOKEN)];
            snprintf(auth, sizeof(auth), "Bearer %s", CONFIG_IAN_TTS_TOKEN);
            esp_http_client_set_header(c, "Authorization", auth);
            esp_http_client_set_header(c, "Content-Type", "application/json");
        }
        t0 = esp_timer_get_time();
        const char *stage = NULL;
        if (esp_http_client_open(c, (int)body_len) != ESP_OK) {
            stage = "open";
        } else if (esp_http_client_write(c, body, (int)body_len) != (int)body_len) {
            stage = "write";
        } else if (esp_http_client_fetch_headers(c) < 0) {
            stage = "fetch headers";
        }
        if (!stage) {
            break;
        }
        ESP_LOGW(TAG, "%s failed (attempt %d)", stage, attempt + 1);
        esp_http_client_close(c);
        esp_http_client_cleanup(c);
        c = NULL;
        if (attempt == 1 || atomic_load(&s_produced) != produced_before ||
            atomic_load(&s_cancel)) {
            goto out;
        }
        ESP_LOGW(TAG, "retrying chunk on a fresh connection");
    }
    ESP_LOGI(TAG, "headers after %lld ms", (esp_timer_get_time() - t0) / 1000);
    int status = esp_http_client_get_status_code(c);
    if (status != 200) {
        ESP_LOGW(TAG, "backend HTTP %d", status);
        goto out;
    }
    {
        uint8_t carry = 0;
        bool have_carry = false;
        for (;;) {
            if (atomic_load(&s_cancel)) {
                goto out;
            }
            int n = esp_http_client_read(c, (char *)read_buf, READ_BYTES);
            if (n < 0) {
                ESP_LOGW(TAG, "read failed");
                goto out;
            }
            if (n == 0) {
                break;   /* end of chunked body */
            }
            if (!have_carry && atomic_load(&s_produced) == 0) {
                ESP_LOGI(TAG, "first PCM after %lld ms", (esp_timer_get_time() - t0) / 1000);
            }
            /* Reassemble PCM16 frames across odd read boundaries. */
            size_t off = 0;
            if (have_carry) {
                int16_t sample = (int16_t)(carry | ((uint16_t)read_buf[0] << 8));
                size_t m = resample24to16(rs, &sample, 1, pcm_out);
                if (!ring_push(pcm_out, m)) {
                    goto out;
                }
                off = 1;
                have_carry = false;
            }
            size_t frames = ((size_t)n - off) / 2;
            if (frames) {
                /* read_buf may be unaligned for int16 after a carry byte;
                 * copy through pcm_out's tail space is not safe, so stage
                 * via a small aligned buffer in chunks. */
                int16_t stage[256];
                size_t done = 0;
                while (done < frames) {
                    size_t take = frames - done < 256 ? frames - done : 256;
                    memcpy(stage, read_buf + off + done * 2, take * 2);
                    size_t m = resample24to16(rs, stage, take, pcm_out);
                    if (!ring_push(pcm_out, m)) {
                        goto out;
                    }
                    done += take;
                }
                off += frames * 2;
            }
            if (off < (size_t)n) {
                carry = read_buf[off];
                have_carry = true;
            }
        }
        ok = true;
    }
out:
    if (!ok && c) {
        esp_http_client_close(c);
        esp_http_client_cleanup(c);
        c = NULL;   /* next chunk re-inits; success keeps the session warm */
    }
    cJSON_free(body);
    return ok;
}

void ian_tts_task(void *arg)
{
    (void)arg;
    uint8_t *read_buf = heap_caps_malloc(READ_BYTES, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    /* Resampled output for one stage block: 256 in -> at most 172 out. */
    int16_t *pcm_out = heap_caps_malloc(512 * sizeof(int16_t), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!read_buf || !pcm_out) {
        ESP_LOGE(TAG, "task allocation failed");
        atomic_store(&s_state, IAN_TTS_FAILED);
        vTaskDelete(NULL);
        return;
    }
    for (;;) {
        xSemaphoreTake(s_wake, portMAX_DELAY);
        if (atomic_load(&s_state) != IAN_TTS_RUNNING) {
            continue;
        }
        size_t len = clean_text(s_text);
        ian_persona_t persona = (ian_persona_t)atomic_load(&s_job_persona);
        ESP_LOGI(TAG, "speaking %u chars (%u bytes) as %s",
                 (unsigned)utf8_chars(s_text, len), (unsigned)len,
                 ian_persona_name(persona));
        resampler_t rs = { 0, 0 };
        bool ok = len > 0;
        size_t off = 0;
        while (ok && off < len) {
            if (atomic_load(&s_cancel)) {
                ok = false;
                break;
            }
            size_t chunk = next_chunk(s_text + off, len - off, off == 0 ? FIRST_CHUNK_CHARS : CHUNK_CHARS);
            /* Skip leading whitespace/newlines between chunks. */
            while (chunk && (s_text[off] == ' ' || s_text[off] == '\n')) {
                off++;
                chunk--;
            }
            if (chunk) {
                /* Last chunk = only whitespace remains after this one. */
                bool last = true;
                for (size_t i = off + chunk; i < len; i++) {
                    char c = s_text[i];
                    if (c != ' ' && c != '\n' && c != '\t' && c != '\r') {
                        last = false;
                        break;
                    }
                }
                ok = fetch_chunk(s_text + off, chunk, persona, last, &rs,
                                 read_buf, pcm_out);
            }
            off += chunk;
        }
        if (atomic_load(&s_cancel)) {
            atomic_store(&s_state, IAN_TTS_IDLE);
            ESP_LOGI(TAG, "cancelled");
        } else if (ok) {
            atomic_store(&s_state, IAN_TTS_DONE);
            ESP_LOGI(TAG, "done, %u frames", (unsigned)atomic_load(&s_produced));
        } else {
            atomic_store(&s_state, IAN_TTS_FAILED);
            ESP_LOGW(TAG, "failed after %u frames", (unsigned)atomic_load(&s_produced));
        }
    }
}

#endif /* CONFIG_IAN_TTS */
