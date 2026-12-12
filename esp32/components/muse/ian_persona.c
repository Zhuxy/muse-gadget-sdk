/*
 * Ian's dual persona state. See ian_persona.h.
 *
 * Compiled unconditionally inside CONFIG_MUSE_ENABLED (PATCHES.md #7):
 * the pixel renderer, the settings UI and the voice-note head all ask for
 * the persona even when CONFIG_IAN_TTS is off, so gating this file on the
 * TTS option would leave dangling references.
 */

#include "ian_persona.h"

#include <stdatomic.h>
#include <stdint.h>

#include "esp_log.h"
#include "muse_chat_priv.h"   /* muse_hatch_persona_changed() */
#include "nvs.h"
#include "sdkconfig.h"

#if CONFIG_MUSE_AVATAR_SYNC
#include "muse_avatar.h"
#endif

static const char *TAG = "ian_persona";

#define PERSONA_NVS_NS "ian"
#define PERSONA_NVS_KEY "persona"

/* -1 = not loaded yet; otherwise ian_persona_t. */
static _Atomic int s_persona = -1;

static ian_persona_t load_from_nvs(void)
{
    uint8_t v = IAN_PERSONA_DANEEL;
    nvs_handle_t h;
    if (nvs_open(PERSONA_NVS_NS, NVS_READONLY, &h) == ESP_OK) {
        if (nvs_get_u8(h, PERSONA_NVS_KEY, &v) != ESP_OK ||
            v > IAN_PERSONA_DANBAI) {
            v = IAN_PERSONA_DANEEL;
        }
        nvs_close(h);
    }
    return (ian_persona_t)v;
}

ian_persona_t ian_persona_get(void)
{
    int cur = atomic_load(&s_persona);
    if (cur < 0) {
        /* First ask loads from NVS. In practice this is the render loop
         * or the settings UI at boot, long before a voice note is built,
         * so the note-head path only ever reads the cache. The CAS keeps
         * a racing ian_persona_set() from being overwritten by the older
         * value just read from flash. */
        int loaded = (int)load_from_nvs();
        int expected = -1;
        if (atomic_compare_exchange_strong(&s_persona, &expected, loaded)) {
            cur = loaded;
            ESP_LOGI(TAG, "persona is %s", ian_persona_name((ian_persona_t)cur));
        } else {
            cur = expected;   /* someone set it while we were loading */
        }
    }
    return (ian_persona_t)cur;
}

bool ian_persona_is_danbai(void)
{
    return ian_persona_get() == IAN_PERSONA_DANBAI;
}

const char *ian_persona_name(ian_persona_t persona)
{
    return persona == IAN_PERSONA_DANBAI ? "danbai" : "daneel";
}

const char *ian_persona_chat_id(void)
{
    /* The IDs live in the gitignored sdkconfig.ian.local (Makefile
     * gen-local, from ~/.config/muse-gadget/{daneel,danbai}-chat-id);
     * unset or empty means the main chat, the pre-routing behavior. */
    if (ian_persona_is_danbai()) {
#ifdef CONFIG_IAN_DANBAI_CHAT_ID
        return CONFIG_IAN_DANBAI_CHAT_ID;
#else
        return "";
#endif
    }
#ifdef CONFIG_IAN_DANEEL_CHAT_ID
    return CONFIG_IAN_DANEEL_CHAT_ID;
#else
    return "";
#endif
}

void ian_persona_set(ian_persona_t persona)
{
    if (persona != IAN_PERSONA_DANBAI) {
        persona = IAN_PERSONA_DANEEL;
    }
    atomic_store(&s_persona, (int)persona);

    /* Each persona talks in its own side chat: the chat session must
     * move its reply subscription to the new persona's chat (a no-op
     * when the ID is unchanged or the link path subscribes per turn).
     * Queued to the session task, so this never blocks on the network. */
    muse_hatch_persona_changed();

    nvs_handle_t h;
    if (nvs_open(PERSONA_NVS_NS, NVS_READWRITE, &h) == ESP_OK) {
        if (nvs_set_u8(h, PERSONA_NVS_KEY, (uint8_t)persona) == ESP_OK) {
            nvs_commit(h);
        }
        nvs_close(h);
    } else {
        ESP_LOGW(TAG, "could not persist persona; switch lasts until reboot");
    }

#if CONFIG_MUSE_AVATAR_SYNC
    /* Danbai's face is the pixel renderer, so the HD personal image must
     * not cover it; Daneel goes back to the personal image. Both this and
     * the settings Source row write the same avatar-source setting, so
     * toggling Source by hand can desync face from persona until the
     * persona is switched again. */
    muse_avatar_select(persona == IAN_PERSONA_DANBAI ? MUSE_AVATAR_BUILTIN
                                                     : MUSE_AVATAR_PERSONAL);
#endif
    ESP_LOGI(TAG, "persona set to %s", ian_persona_name(persona));
}
