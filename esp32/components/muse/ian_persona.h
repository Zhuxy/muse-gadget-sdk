/*
 * Ian's dual persona: R.Daneel (default) <-> Danbai (蛋白, the cat).
 *
 * One switch drives the whole character: the pixel face (avatar/muse_pixel.c),
 * the TTS voice and closing meow (ian_tts.c), the avatar source (HD personal
 * image for Daneel, built-in pixel renderer for Danbai) and the
 * "[persona:danbai] reply as Danbai, not R.Daneel. " /
 * "[persona:daneel] reply as R.Daneel, not Danbai. " marker put in
 * voice-note messages so the cloud Muse answers in character -- both
 * directions are marked and say who to reply as, because a bare tag was
 * once overridden by the conversation context (muse_chat_priv.h,
 * PATCHES.md). Each persona also has its own side chat
 * (CONFIG_IAN_DANEEL_CHAT_ID / CONFIG_IAN_DANBAI_CHAT_ID, set locally by
 * the Makefile; empty = the main chat), so the two characters keep
 * separate conversation contexts instead of contaminating one.
 *
 * The choice persists in NVS (namespace "ian", key "persona") and is cached
 * in an atomic after the first read, so the render loop, the TTS task and
 * the note-head builder can ask without touching flash. This header is
 * deliberately free of ESP-IDF includes: muse_chat_priv.h includes it and
 * is also compiled by host test harnesses (which guard the call with
 * ESP_PLATFORM and always see Daneel).
 */
#pragma once

#include <stdbool.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef enum {
    IAN_PERSONA_DANEEL = 0,   /* default: R.Daneel, HD avatar, Dean voice */
    IAN_PERSONA_DANBAI = 1,   /* 蛋白: pixel cat face, 冰糖 voice, meow */
} ian_persona_t;

/* Current persona; lazily loaded from NVS on first call, then cached. */
ian_persona_t ian_persona_get(void);

bool ian_persona_is_danbai(void);

/* "daneel" / "danbai" (TTS request field, console replies). */
const char *ian_persona_name(ian_persona_t persona);

/*
 * The current persona's side-chat id (the session_id POST /chat/stream
 * and /chat/subscribe carry), or "" for the main chat. Compile-time
 * config strings only: safe on the session task and in the note-head
 * builder, no flash reads, no allocation.
 */
const char *ian_persona_chat_id(void);

/*
 * Switch persona: update the cache, persist to NVS, and sync the avatar
 * source (Danbai -> built-in pixel face, Daneel -> personal HD image).
 * May write flash (NVS + avatar source), so call it from UI events or the
 * serial console, like muse_avatar_select() itself -- never from the
 * render loop or an audio task.
 */
void ian_persona_set(ian_persona_t persona);

#ifdef __cplusplus
}
#endif
