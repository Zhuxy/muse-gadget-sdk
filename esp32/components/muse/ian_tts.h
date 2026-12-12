/*
 * Ian's TTS: speak gadget replies through his own backend
 * (POST CONFIG_IAN_TTS_URL, Bearer token, JSON {text, voice, format:"pcm16"}
 * -> chunked raw PCM16 mono 24 kHz). The fetch runs on its own task and
 * resamples to the speaker pipeline's 16 kHz into a PSRAM ring buffer;
 * muse_chat_session.cpp drains the ring into its reply stream buffer so
 * caption pacing and turn accounting stay exactly where they were.
 *
 * The backend is domestic (Tencent Cloud), so requests connect DIRECT and
 * deliberately do not use the per-network proxy that cloud traffic uses.
 */
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "sdkconfig.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef enum {
    IAN_TTS_IDLE = 0,   /* no job, or the last job was consumed/cancelled */
    IAN_TTS_RUNNING,    /* fetching / streaming */
    IAN_TTS_DONE,       /* all chunks fetched; ring may still hold audio */
    IAN_TTS_FAILED,     /* fetch failed; ring may hold partial audio */
} ian_tts_state_t;

#if CONFIG_IAN_TTS

/* True when built in and a token is configured. */
bool ian_tts_available(void);

/*
 * Start speaking `text` (copied; capped, see ian_tts.c) for turn `gen`.
 * Returns false when unavailable, busy with another turn, or out of memory;
 * the caller then falls back to silent caption pacing.
 */
bool ian_tts_start(const char *text, uint32_t gen);

/* Stop the job for `gen` (no-op for other generations) and drop its audio. */
void ian_tts_cancel(uint32_t gen);

/* State of the job for `gen`; IAN_TTS_IDLE for any other generation. */
ian_tts_state_t ian_tts_state(uint32_t gen);

/* Copy up to `max_frames` of 16 kHz mono PCM out of the ring. */
size_t ian_tts_read(int16_t *dst, size_t max_frames);

/* Frames currently buffered in the ring. */
size_t ian_tts_buffered(void);

/* Frames produced so far by the current job (for caption pacing). */
uint32_t ian_tts_frames_produced(void);

#else /* !CONFIG_IAN_TTS: stubs so muse_chat_session.cpp needs no #ifdefs */

static inline bool ian_tts_available(void) { return false; }
static inline bool ian_tts_start(const char *text, uint32_t gen)
{
    (void)text;
    (void)gen;
    return false;
}
static inline void ian_tts_cancel(uint32_t gen) { (void)gen; }
static inline ian_tts_state_t ian_tts_state(uint32_t gen)
{
    (void)gen;
    return IAN_TTS_IDLE;
}
static inline size_t ian_tts_read(int16_t *dst, size_t max_frames)
{
    (void)dst;
    (void)max_frames;
    return 0;
}
static inline size_t ian_tts_buffered(void) { return 0; }
static inline uint32_t ian_tts_frames_produced(void) { return 0; }

#endif /* CONFIG_IAN_TTS */

#ifdef __cplusplus
}
#endif
