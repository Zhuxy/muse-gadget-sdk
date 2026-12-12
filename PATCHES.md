# Patches to existing upstream files

Apply each edit exactly as shown (before -> after). All anchors were verified
unique in upstream HEAD `6a1630e`. New files are copied separately:
`Makefile`, `README-ian.md`, `esp32/devices/sdkconfig.ian`,
`esp32/components/muse/ian_tts.h`, `esp32/components/muse/ian_tts.c`,
`esp32/components/muse/ian_persona.h`, `esp32/components/muse/ian_persona.c`,
`esp32/components/muse/avatar/muse_pixel.c`,
`esp32/components/muse/avatar/danbai_frames.h`.
Whole-file replacements (upstream file replaced by the staging copy, diff
summarised in #11): `esp32/main/avatar_sync.c`,
`esp32/main/sdk_token_console.c`,
`esp32/components/muse/muse_avatar_matte.c`.

---

## 1. `esp32/components/muse/muse_chat_session.cpp` — include

Before:
```cpp
#include "muse_chat_priv.h"
```
After:
```cpp
#include "muse_chat_priv.h"
#include "ian_tts.h"
```

## 2. `esp32/components/muse/muse_chat_session.cpp` — turn state

Before:
```cpp
    bool silent;             /* speaker off: tts_msg is paced by silence, not fetched */
```
After:
```cpp
    bool silent;             /* speaker off: tts_msg is paced by silence, not fetched */
    bool ian_tts;            /* tts_msg is spoken by Ian's TTS backend (ian_tts.c) */
```

## 3. `esp32/components/muse/muse_chat_session.cpp` — cancel on turn end

Before:
```cpp
    turn_reset_streams();
    s_turn.phase = P_IDLE;
```
After:
```cpp
    ian_tts_cancel(s_turn.gen);
    turn_reset_streams();
    s_turn.phase = P_IDLE;
```

## 4. `esp32/components/muse/muse_chat_session.cpp` — start TTS in start_tts()

Before:
```cpp
        m.tts = TTS_ACTIVE;
        s_turn.tts_msg = i;
        s_turn.silent = true;
```
After:
```cpp
        m.tts = TTS_ACTIVE;
        s_turn.tts_msg = i;
        s_turn.silent = true;
        s_turn.ian_tts = false;
        /* Ian's TTS: speak the reply through his backend when the speaker
         * is on. Any failure falls back to the silent pacing below (see
         * decode()); speaker off keeps the original behaviour exactly. */
        if (!s_turn.text && s_turn.texts && muse_settings_speaker_on() &&
            muse_settings_volume() > 0 &&
            ian_tts_start(s_turn.texts + i * TEXT_MAX, s_turn.gen)) {
            s_turn.silent = false;
            s_turn.ian_tts = true;
            m.pcm_frames = (uint32_t)(shown * MIC_RATE / SPEECH_CHARS_PER_S);
            ESP_LOGI(TAG, "speaking message %s via Ian TTS", m.id);
        }
```

Note: `shown` is defined just above this block in upstream
(`size_t shown = s_turn.texts ? CAPTION_LEN(...) : m.len;`), and
`muse_settings.h` is already included, so `muse_settings_speaker_on()` /
`muse_settings_volume()` need no new include.

## 5. `esp32/components/muse/muse_chat_session.cpp` — drain TTS in decode()

Before:
```cpp
    if (s_turn.silent) {
        pace_silently();
        return;
    }
```
After:
```cpp
    if (s_turn.silent) {
        pace_silently();
        return;
    }
    if (s_turn.ian_tts) {
        /* Drain Ian's TTS ring into the reply buffer; pcm_out accounting
         * here is what paces the captions, exactly as the MP3 path does. */
        static int16_t ian_pcm[512];
        while (xStreamBufferSpacesAvailable(s_out) >= sizeof(ian_pcm)) {
            size_t n = ian_tts_read(ian_pcm, 512);
            if (!n) {
                break;
            }
            if (s_turn.gen == s_gen.load()) {
                mark(M_AUDIO);
                xStreamBufferSend(s_out, ian_pcm, n * sizeof(int16_t), 0);
            }
            s_turn.pcm_out += n;
        }
        msg_t &m = s_turn.msgs[s_turn.tts_msg];
        uint32_t produced = ian_tts_frames_produced();
        if (produced > m.pcm_frames) {
            m.pcm_frames = produced;
        }
        ian_tts_state_t st = ian_tts_state(s_turn.gen);
        if (st != IAN_TTS_RUNNING && ian_tts_buffered() == 0) {
            s_turn.ian_tts = false;
            if (st != IAN_TTS_DONE && produced == 0) {
                /* Nothing was spoken: fall back to silent caption pacing. */
                ESP_LOGW(TAG, "Ian TTS failed; showing message %s silently", m.id);
                s_turn.silent = true;
                m.pcm_start = s_turn.pcm_out;
                size_t shown = s_turn.texts
                                   ? CAPTION_LEN(s_turn.texts + s_turn.tts_msg * TEXT_MAX)
                                   : m.len;
                m.pcm_frames = (uint32_t)(shown * MIC_RATE / TEXT_CHARS_PER_S);
                pace_silently();
                return;
            }
            m.pcm_end = s_turn.pcm_out;
            m.pcm_frames = s_turn.pcm_out - m.pcm_start;
            m.tts = TTS_FINISHED;
            s_turn.tts_msg = -1;
        }
        return;
    }
```

## 6. `esp32/components/muse/Kconfig` — IAN_TTS options

Before:
```kconfig
    config MUSE_REPLY_NOTIFY
```
After:
```kconfig
    config IAN_TTS
        bool "Speak replies through Ian's TTS backend"
        depends on MUSE_HATCH
        default y
        help
            Each finished reply message is POSTed to IAN_TTS_URL (direct
            connection, bypassing the per-network proxy) and the streamed
            PCM16/24kHz reply is played through the speaker, captions
            following the audio. Speaker off keeps silent caption pacing,
            and any fetch failure falls back to it. Needs IAN_TTS_TOKEN;
            without one the integration is inert.

    config IAN_TTS_URL
        string "Ian TTS backend URL"
        depends on IAN_TTS
        default "https://lab.ianonai.work/tts"

    config IAN_TTS_TOKEN
        string "Ian TTS bearer token"
        depends on IAN_TTS
        default ""
        help
            Set by the Makefile from ~/.config/muse-gadget/tts-token via
            the gitignored devices/sdkconfig.ian.local. Never commit it.

    config IAN_TTS_VOICE
        string "Ian TTS voice"
        depends on IAN_TTS
        default "Dean"
        help
            A MiMo preset voice name (Dean, Mia, Chloe, Milo, ...).

    config MUSE_REPLY_NOTIFY
```

## 7. `esp32/components/muse/CMakeLists.txt` — compile ian_tts.c + ian_persona.c

`ian_tts.c` only matters with the chat session, so it stays gated on
`CONFIG_IAN_TTS` inside the `CONFIG_MUSE_HATCH` block. `ian_persona.c` is
different: the pixel renderer (`avatar/muse_pixel.c`, always compiled), the
settings UI (#10) and the voice-note head (#9, also reached from
`muse_chat_link.c` when `CONFIG_MUSE_HATCH` is off) all reference it, so it
is appended **unconditionally inside `CONFIG_MUSE_ENABLED`** — gating it on
`CONFIG_IAN_TTS` or `CONFIG_MUSE_HATCH` would leave dangling references and
fail the link in those configurations. Its only external needs are
`nvs_flash` (already in `muse_priv_requires`) and, under
`CONFIG_MUSE_AVATAR_SYNC`, `muse_avatar_select()` from `esp32/main`.

Before:
```cmake
        list(APPEND srcs "muse_chat.c" "muse_account_api.c" "muse_chat_session.cpp" "muse_options_json.c")
```
After:
```cmake
        list(APPEND srcs "muse_chat.c" "muse_account_api.c" "muse_chat_session.cpp" "muse_options_json.c")
        if(CONFIG_IAN_TTS)
            list(APPEND srcs "ian_tts.c")
        endif()
```

Before (anchor unique in the file; the similar line in the
`CONFIG_MUSE_BOARD_WXM_WG1200` block further down is a longer list):
```cmake
    list(APPEND srcs "muse_chat_text.c")
```
After:
```cmake
    list(APPEND srcs "muse_chat_text.c")
    list(APPEND srcs "ian_persona.c")   # ian: dual persona, see ian_persona.h
```

## 8. `esp32/.gitignore` — keep the generated token fragment out of git

Before:
```gitignore
# Your own avatar (tools/muse/AVATAR_RECIPE.md): built when present, never committed.
components/muse/avatar/
```
After:
```gitignore
# Your own avatar (tools/muse/AVATAR_RECIPE.md): built when present, never committed.
components/muse/avatar/

# Ian's generated TTS token fragment (Makefile gen-local): never committed.
devices/sdkconfig.ian.local
```

Already covered by upstream .gitignore, no change needed: `/backups/` (root),
`build-*/` and `sdkconfig` (esp32/), `components/muse/avatar/` (esp32/).

---

## 9. `esp32/components/muse/muse_chat_priv.h` — persona marker in voice notes

Dual persona: the voice note's `message` field (empty upstream) always
carries a persona marker that says who to reply as —
`[persona:danbai] reply as Danbai, not R.Daneel. ` in Danbai mode,
`[persona:daneel] reply as R.Daneel, not Danbai. ` in Daneel mode.
Both directions, explicit: on 2026-12-12 an unmarked Daneel turn after a
Danbai stretch kept answering as the cat, and a bare `[persona:danbai]`
tag after a long Daneel stretch was overridden by the conversation
context and answered as R.Daneel (the board itself had switched — TTS
log showed persona=danbai, 冰糖 voice, meow). The
`ESP_PLATFORM` guard keeps host test harnesses (`esp32/tests/*_harness.c`
include this header and call `muse_note_head`) linking without
`ian_persona.c` — on host the head is always the Daneel one. All four
anchors verified unique in the file at `6a1630e`.

Before:
```c
#include "muse_chat.h"
```
After:
```c
#include "muse_chat.h"
#ifdef ESP_PLATFORM
#include "ian_persona.h"   /* ian: dual persona marker in voice notes */
#endif
```

Before:
```c
#define MUSE_NOTE_FIELDS \
    "\"message\":\"\",\"output_modality\":\"text\",\"device\":\"" MUSE_CHAT_SPOKEN_DEVICE "\"," \
    "\"items\":[{\"type\":\"file\"," \
    "\"mime_type\":\"audio/wav\",\"filename\":\"voice_note.wav\",\"data_base64\":\""
```
After:
```c
#define MUSE_NOTE_FIELDS \
    "\"message\":\"\",\"output_modality\":\"text\",\"device\":\"" MUSE_CHAT_SPOKEN_DEVICE "\"," \
    "\"items\":[{\"type\":\"file\"," \
    "\"mime_type\":\"audio/wav\",\"filename\":\"voice_note.wav\",\"data_base64\":\""
/* ian: dual persona -- the marker rides in `message`, the one free-text
 * field a voice note carries, so the cloud Muse answers in character.
 * Both personas are marked, and the marker says who to reply as, not just
 * a tag: a bare [persona:danbai] was once overridden by a long Daneel
 * stretch in the conversation context, and an unmarked Daneel turn after
 * a Danbai stretch kept answering as the cat (both 2026-12-12). The two
 * markers are the same length, so MUSE_NOTE_HEAD_MAX covers either. */
#define MUSE_NOTE_FIELDS_DANBAI \
    "\"message\":\"[persona:danbai] reply as Danbai, not R.Daneel. \",\"output_modality\":\"text\",\"device\":\"" MUSE_CHAT_SPOKEN_DEVICE "\"," \
    "\"items\":[{\"type\":\"file\"," \
    "\"mime_type\":\"audio/wav\",\"filename\":\"voice_note.wav\",\"data_base64\":\""
#define MUSE_NOTE_FIELDS_DANEEL \
    "\"message\":\"[persona:daneel] reply as R.Daneel, not Danbai. \",\"output_modality\":\"text\",\"device\":\"" MUSE_CHAT_SPOKEN_DEVICE "\"," \
    "\"items\":[{\"type\":\"file\"," \
    "\"mime_type\":\"audio/wav\",\"filename\":\"voice_note.wav\",\"data_base64\":\""
```

Before:
```c
#define MUSE_NOTE_HEAD_MAX (1 + 16 + MUSE_CHAT_NODE_MAX + sizeof(MUSE_NOTE_FIELDS))
```
After:
```c
#define MUSE_NOTE_HEAD_MAX (1 + 16 + MUSE_CHAT_NODE_MAX + sizeof(MUSE_NOTE_FIELDS_DANBAI))
```

Before:
```c
    memcpy(out + n, MUSE_NOTE_FIELDS, sizeof(MUSE_NOTE_FIELDS));
    return n + sizeof(MUSE_NOTE_FIELDS) - 1;
```
After:
```c
    const char *fields = MUSE_NOTE_FIELDS;
    size_t fields_len = sizeof(MUSE_NOTE_FIELDS);
#ifdef ESP_PLATFORM
    if (ian_persona_is_danbai()) {
        fields = MUSE_NOTE_FIELDS_DANBAI;
        fields_len = sizeof(MUSE_NOTE_FIELDS_DANBAI);
    } else {
        fields = MUSE_NOTE_FIELDS_DANEEL;
        fields_len = sizeof(MUSE_NOTE_FIELDS_DANEEL);
    }
#endif
    memcpy(out + n, fields, fields_len);
    return n + fields_len - 1;
```

Note: both callers size their buffer with `MUSE_NOTE_HEAD_MAX`
(`muse_chat_session.cpp` `open_note()`, `muse_chat_link.c`), so the longer
marked heads fit by construction (the two markers are the same length). `ian_persona_is_danbai()` only reads the
atomic cache here in practice — the render loop's first frame loads it from
NVS at boot, before any note can be recorded.

## 10. `esp32/components/muse/muse_settings_ui.c` — Persona row on the Avatar page

Settings > Avatar gains a **Persona** row above Source: it shows
`R.Daneel` / `Danbai`, a tap switches, and `tick_avatar()` keeps the label
current (so a serial-console switch shows up too). `ian_persona_set()`
persists the choice and syncs the avatar source, so the Source row below
flips to Built-in / My Muse at the same time. All five anchors verified
unique in the file at `6a1630e`. The whole block already sits inside
`#if CONFIG_MUSE_AVATAR_SYNC`; the include is unconditional because
`ian_persona.c` is always compiled (#7).

Before:
```c
#if CONFIG_MUSE_AVATAR_SYNC
#include "muse_avatar.h"
#endif
```
After:
```c
#if CONFIG_MUSE_AVATAR_SYNC
#include "muse_avatar.h"
#endif
#include "ian_persona.h"   /* ian: dual persona (R.Daneel / Danbai) */
```

Before:
```c
static lv_obj_t *s_avatar, *s_avatar_source, *s_avatar_status, *s_home_avatar, *s_avatar_refresh;
```
After:
```c
static lv_obj_t *s_avatar, *s_avatar_source, *s_avatar_status, *s_home_avatar, *s_avatar_refresh;
static lv_obj_t *s_persona;   /* ian: Persona row value on the Avatar page */
```

Before:
```c
static void on_avatar_source(lv_event_t *e) {
```
After:
```c
static void on_persona(lv_event_t *e) {   /* ian: tap toggles the persona */
    (void)e;
    ian_persona_set(ian_persona_is_danbai() ? IAN_PERSONA_DANEEL : IAN_PERSONA_DANBAI);
}
static void on_avatar_source(lv_event_t *e) {
```

Before:
```c
    set_text(s_avatar_source, muse_avatar_source() == MUSE_AVATAR_PERSONAL ? "My Muse" : "Built-in");
```
After:
```c
    set_text(s_persona, ian_persona_is_danbai() ? "Danbai" : "R.Daneel");   /* ian */
    set_text(s_avatar_source, muse_avatar_source() == MUSE_AVATAR_PERSONAL ? "My Muse" : "Built-in");
```

Before:
```c
    row(list, NULL, "Source", &s_avatar_source, on_avatar_source, NULL);
```
After:
```c
    row(list, NULL, "Persona", &s_persona, on_persona, NULL);   /* ian */
    row(list, NULL, "Source", &s_avatar_source, on_avatar_source, NULL);
```

The serial-console twin (`persona`, `persona=danbai`, `persona=daneel`,
replying `@persona {...}`) lives in the whole-file replacement
`esp32/main/avatar_sync.c` (#11), not in a patch here.

## 11. Whole-file replacements already in staging (recorded 2026-12-12)

These staging files replace their upstream counterparts wholesale; the
differences against upstream HEAD `6a1630e` are only the lines below
(verified by diff). Re-apply by copying the staging file over, or replay
the listed changes onto a newer upstream.

### `esp32/main/avatar_sync.c`

- `busy()` internal-RAM gate for avatar fetches lowered **48 KB -> 12 KB**
  (`heap_caps_get_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT) < 12 * 1024`):
  the s3-216 idles at ~22 KB internal free, so the 48 KB gate never opened
  and the HD avatar never synced.
- Matte diagnostics: `ESP_LOGW("link.avatar", "matte: not a white
  candidate %dx%d", ...)` when the white-matte candidate check fails, and
  `ESP_LOGI("link.avatar", "matte: masked=%d applied=%d removed=%u
  softened=%u", ...)` after each mask attempt.
- Matte queue allocation is `count * 3` bytes of packed 24-bit indices
  (see `muse_avatar_matte.c` below), and `stats` is zero-initialized so the
  diagnostic log is not garbage when that allocation fails.
- Persona console commands in `avatar_sync_console()` (2026-12-12):
  `persona` reports, `persona=danbai` / `persona=daneel` switch via
  `ian_persona_set()`; all reply `@persona {"persona":"..."}`.
  `#include "ian_persona.h"` added (main already `REQUIRES muse`, whose
  `INCLUDE_DIRS "."` exposes the header).

### `esp32/components/muse/muse_avatar_matte.c` (+ `.h`)

- White test relaxed for the cloud avatar's off-white background:
  `limits(p,&c) >= 240 && c <= 16` -> `>= 215 && c <= 24`.
- Border gate relaxed: `matches*100u >= total*98u` -> `>= total*90u`.
- Flood-fill queue entries are packed 24-bit pixel indices (3 bytes, was a
  `uint32_t` each): at 466x466 the upstream queue is 868 KB, and with the
  217 KB mask it no longer fits beside the still within the avatar
  allocator's 1 MB PSRAM reserve on the s3-216 (free PSRAM measured
  1.98 MB with the unmatted still up, ~151 KB short), so the matte stayed
  pending and the white background showed until a retry found room.
  466*466 < 2^24, so packing is lossless and saves 217 KB. The header's
  queue type/comment change with it; the only caller is `avatar_sync.c`.
  (2026-12-12, after Ian saw the white background come back on a reboot
  and then clear on its own when a retry succeeded.)

### `esp32/main/sdk_token_console.c`

- CR fix in the line reader: `if (c == '\r') return;` ->
  `if (c == '\r') c = '\n';` — `idf.py monitor` sends CR on Enter, so
  console commands never submitted.

### `esp32/devices/sdkconfig.ian` (new file, loaded last by the Makefile)

- TTS: `CONFIG_IAN_TTS=y`, URL `https://lab.ianonai.work/tts`, voice
  `Dean` (token stays in the gitignored `sdkconfig.ian.local`, #8).
- `CONFIG_MUSE_CJK_FONT=y` + `CONFIG_MUSE_CJK_FONT_NOTO=y` (Chinese
  captions; without them CJK renders as tofu boxes).
- `CONFIG_MUSE_AVATAR_SYNC=y` + `CONFIG_MUSE_AVATAR_WHITE_MATTE=y`
  (HD personal avatar with white-background matte).
- Memory for `link.register` on the s3-216 (internal/DMA RAM was ~450 B
  short): `CONFIG_SPIRAM_MALLOC_ALWAYSINTERNAL=4096`,
  `CONFIG_ESP_WIFI_DYNAMIC_RX_BUFFER_NUM=32`,
  `CONFIG_ESP_WIFI_DYNAMIC_TX_BUFFER_NUM=16`.

## 12. TTS no-voice fixes in `ian_tts.c` (2026-12-12)

Ian reported replies frequently came out silent while the backend showed
no failures: any board-side failure silenced the whole message.

- Stale keep-alive retry: when `open`/`write`/`fetch_headers` fails and
  the chunk has produced no audio yet, the client is destroyed and the
  chunk is retried exactly once on a fresh connection (the kept-alive TLS
  session is often closed by the backend/Caddy during idle gaps; first
  use after the gap was failing). Cancelled jobs do not retry.
- `ian_tts_start()` now logs `ian_tts: busy, dropping` when it refuses a
  job because the previous one has not settled, instead of dropping
  silently.
- Cancel does not force-close the HTTP client from another task:
  `esp_http_client` is not thread-safe, and the running job already
  notices `s_cancel` between reads (worst case it settles after the
  current read times out).

## 13. Avatar cache saved=0 fixes (2026-12-12)

The HD avatar re-downloaded on every boot (`saved=0`): the cache write
failed silently. Prime suspect: this board ran other firmware (wuerfel)
before, so the `files` partition holds foreign data — not blank, not
LittleFS. Upstream mounts with `format_if_mount_failed=false` and only
formats a fully blank partition, so mount fails forever and nothing logs.

- `esp32/main/avatar_files.c` is now also a whole-file staging
  replacement: mount failures log once (`link.avatar`: owner-data refusal,
  missing partition, register error, and "files partition is not blank
  and not littlefs: not formatting it ... run >avatar.format once").
  New `muse_avatar_files_format()`: unmount, `esp_littlefs_format("files")`,
  remount. Erases everything in `files`.
- `esp32/main/avatar_sync.c`: console command `>avatar.format` queues a
  `JOB_FORMAT` on the avatar worker (see #14; originally synchronous with
  an err-busy refusal, now shared with the Settings UI). Cache writes no
  longer abort on `busy()`:
  `cache_proceed()` only checks cancellation, and the `busy()` gates at
  `cache_write()` entry and in `cache_retry()` are gone — RAM/DMA pressure
  mid-write used to kill every save on this board. Every `cache_write()`
  failure path now logs its reason (cancelled / not mounted / slot check /
  no writable slot / mkdir errno / write errno / old slot would not go).

## 14. Format cache in Settings > Avatar (2026-12-12)

Ian's serial monitor input does not work yet (the CR fix in #11 is not
flashed/verified), so `>avatar.format` alone is not reachable. The format
now also lives in Settings > Avatar as a tappable **Format cache** row
whose value shows the state (`Tap to format` / `Formatting...` /
`Formatted` / `Format failed`, kept current by `tick_avatar()`).

One shared path: `muse_avatar_format_cache()` queues `JOB_FORMAT` on the
avatar worker; the worker formats between syncs (safe to tap mid-sync),
resets cache state and the save-retry backoff, and the next refresh
re-downloads and saves. The console command queues the same job and
replies `@avatar.format ok queued`. Works in Built-in source too (the
worker starts, formats, exits); the refresh after it only runs in
My Muse source.

`esp32/main/avatar_sync.c` (whole-file staging replacement) carries the
job, `s_format_status`, and the two public functions. Two patch sites
elsewhere:

### `esp32/components/muse/muse_avatar.h`

Before:
```c
void muse_avatar_refresh(void);
```
After:
```c
void muse_avatar_refresh(void);
/* ian: format the files partition (avatar cache) from Settings; queued on
 * the avatar worker, result via muse_avatar_format_status(). */
void muse_avatar_format_cache(void);
const char *muse_avatar_format_status(void);
```

### `esp32/components/muse/muse_settings_ui.c` (anchors include #10)

Before:
```c
static lv_obj_t *s_persona;   /* ian: Persona row value on the Avatar page */
```
After:
```c
static lv_obj_t *s_persona;   /* ian: Persona row value on the Avatar page */
static lv_obj_t *s_avatar_format;   /* ian: Format cache row value */
```

Before:
```c
static void on_avatar_refresh(lv_event_t *e) { (void)e; muse_avatar_refresh(); }
```
After:
```c
static void on_avatar_refresh(lv_event_t *e) { (void)e; muse_avatar_refresh(); }
static void on_avatar_format(lv_event_t *e) { (void)e; muse_avatar_format_cache(); }   /* ian */
```

Before:
```c
    set_text(s_avatar_status, muse_avatar_status());
```
After:
```c
    set_text(s_avatar_status, muse_avatar_status());
    set_text(s_avatar_format, muse_avatar_format_status());   /* ian */
```

Before:
```c
    row(list, LV_SYMBOL_TRASH, "Clear saved avatar", NULL, on_avatar_clear, NULL);
```
After:
```c
    row(list, LV_SYMBOL_TRASH, "Clear saved avatar", NULL, on_avatar_clear, NULL);
    row(list, LV_SYMBOL_TRASH, "Format cache", &s_avatar_format, on_avatar_format, NULL);   /* ian */
```

## 15. Per-persona side chats (2026-12-12)

Ian chose: R.Daneel and Danbai each talk in their own side chat, not the
main chat. Protocol (Linux SDK `link_client.py`): `POST /chat/stream`
and `POST /chat/subscribe` bodies carrying `"session_id":"<uuid>"`
target that side chat; absent/`{}` is the main chat. The IDs are local
config only: `~/.config/muse-gadget/{daneel,danbai}-chat-id` → Makefile
`gen-local` → gitignored `sdkconfig.ian.local` →
`CONFIG_IAN_DANEEL_CHAT_ID` / `CONFIG_IAN_DANBAI_CHAT_ID`. Empty or
malformed ID = main chat (old behavior). `ian_persona_chat_id()`
(staging `ian_persona.h/.c`) returns the current persona's configured
ID; `ian_persona_set()` additionally calls `muse_hatch_persona_changed()`.

### `esp32/components/muse/Kconfig` (after #6)

Before:
```kconfig
    config IAN_TTS_VOICE
        string "Ian TTS voice"
        depends on IAN_TTS
        default "Dean"
        help
            A MiMo preset voice name (Dean, Mia, Chloe, Milo, ...).

    config MUSE_REPLY_NOTIFY
```
After: same, with `IAN_DANEEL_CHAT_ID` and `IAN_DANBAI_CHAT_ID` string
options inserted before `MUSE_REPLY_NOTIFY` — `depends on MUSE_ENABLED`
(not `IAN_TTS`: routing is independent of speech, and the link path
needs them too), `default ""`, help naming the ID files and the
never-commit rule.

### `esp32/components/muse/muse_chat_priv.h` (after #9)

- After `muse_hatch_chat_forget();` declaration, add
  `void muse_hatch_persona_changed(void);` (defined in both
  `muse_chat_session.cpp` and `muse_chat_link.c`, whichever is built).
- Before the `MUSE_CHAT_SPOKEN_DEVICE` comment, add the session-ID
  helpers: `MUSE_CHAT_SESSION_MAX 64`,
  `muse_chat_session_id_valid()` (hex/dash only, so no JSON escaping),
  `muse_chat_persona_session_id()` (effective ID or `""`; guarded by
  `ESP_PLATFORM && CONFIG_MUSE_ENABLED` so host harnesses and the
  HOMEHUB_VOICE build see `""` and never reference `ian_persona.c`),
  and `muse_chat_session_field()` writing `"session_id":"<id>",` or
  nothing.
- `MUSE_NOTE_HEAD_MAX` grows by `16 + MUSE_CHAT_SESSION_MAX`.
- In `muse_note_head()`, after the node field:
  `n += muse_chat_session_field(out + n, cap - n, muse_chat_persona_session_id());`

### `esp32/components/muse/muse_chat_session.cpp`

1. Command enum: add `CMD_PERSONA` after the `CMD_PHOTO` block.
2. `conn_t`: add `char sub_session[MUSE_CHAT_SESSION_MAX + 1];` after
   `sub_id` — the chat the live subscription belongs to (`""` = main;
   zeroed by `disconnect()` with the rest of `s_conn`).
3. `open_subscription()`: body becomes `{"session_id":"..."}` for the
   current persona or `"{}"`; stores the effective ID in
   `s_conn.sub_session`, logs side-vs-main (never the ID), clears
   `sub_session` on failure. Seq trackers already reset here, so a
   resubscribe starts the new chat's numbering clean.
4. `send_chat()`: after `node_id`, add `session_id` when configured —
   covers dictation transcripts, typed/console turns and option-widget
   replies (`provided` body).
5. `on_event()` presence: `agent.status` accepted when
   `s_conn.sub_session[0]` (subscribed side chat, `is_thread` true) or
   upstream's `!is_thread` main-chat rule.
6. New `subscription_follow_persona()` before `handle()`: no-op when
   disconnected (next connect subscribes to the then-current persona)
   or already following; otherwise fails any in-flight turn
   (`turn_fail("PERSONA SWITCHED")` — its reply belongs to the old
   chat), `pending_clear()`, `muse_options_clear()`, presence unknown,
   `send_reset(sub_id)`, reopen; reopen failure drops the connection
   so auto-reconnect resubscribes. Stale frames on the old stream find
   no stream slot and are dropped by `on_frame`.
7. `handle()`: `CMD_PERSONA` → `subscription_follow_persona()`.
   `hatch_task` loop also polls it after draining commands, so a
   dropped post (queue full) or a switch while disconnected still
   lands. `muse_hatch_persona_changed()` posts `CMD_PERSONA`.

### `esp32/components/muse/muse_chat_link.c` (no-PSRAM path)

This path *can* route: it posts the same note head (session_id comes
free from `muse_note_head`) and subscribes per turn. Changes: snapshot
`s_turn.session` at `muse_hatch_turn_begin()` (so a mid-recording
persona switch cannot subscribe to a different chat than the note went
to), subscribe body `{"session_id":"..."}`/`"{}"` in
`muse_hatch_turn_end()`, and `muse_hatch_persona_changed()` as a no-op
(no long-lived subscription to move). Not exercised on the s3-216
(`CONFIG_MUSE_HATCH=y` there); kept consistent for other boards.

### Staging files

- `ian_persona.h/.c`: `ian_persona_chat_id()` + the
  `muse_hatch_persona_changed()` call in `ian_persona_set()`.
- `Makefile`: `gen-local` also reads the two chat-ID files (trim,
  UUID-shape check, missing/invalid = empty + clear echo) and always
  emits all three `CONFIG_IAN_*` lines; IDs are never printed.
- `README-ian.md`: "Each persona has its own chat" section.
