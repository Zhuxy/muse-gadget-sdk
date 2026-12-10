/*
 * Copyright (c) Meta Platforms, Inc. and affiliates.
 *
 * Licensed under the Apache License, Version 2.0 (the "License");
 * you may not use this file except in compliance with the License.
 * You may obtain a copy of the License at
 *
 *     http://www.apache.org/licenses/LICENSE-2.0
 *
 * Unless required by applicable law or agreed to in writing, software
 * distributed under the License is distributed on an "AS IS" BASIS,
 * WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
 * See the License for the specific language governing permissions and
 * limitations under the License.
 */

/*
 * The board's audio on the musegadgets layer: push-to-talk on mg_voice, the reply
 * player on mg_play, the eyes' mic dot and levels, and muse_gadget's audio
 * hooks (mg_bk.h).
 */
#include <components/log.h>

#include "aitoy_ui.h"
#include "mg_ble_priv.h"
#include "mg_bk.h"
#include "mg_proto.h"
#include "mg_route.h"
#include "mg_voice.h"
#include "mgcommands.h"

#include "aitoy_audio_priv.h"
#include "aitoy_face.h"
#include "aitoy_reach.h"
#include "aitoy_voice.h"

#define MIC_SEEN_CAP_MS 600   /* the dot must reach the panel by then, or the turn sends nothing */

_Static_assert((int)MG_ROUTE_WIFI == AITOY_ROUTE_WIFI && (int)MG_ROUTE_BLE == AITOY_ROUTE_BLE &&
                   (int)MG_ROUTE_QUEUE == AITOY_ROUTE_QUEUE && (int)MG_ROUTE_NONE == AITOY_ROUTE_NONE &&
                   (int)MG_ROUTE_HELD == AITOY_ROUTE_HELD,
               "aitoy_voice's route values are mg_route_t's");
_Static_assert(AITOY_TALK_CAP_MS == MG_MAX_UTTERANCE_S * 1000, "the longest turn is mg_voice's");

/* The Wi-Fi route: a voice note to the agent's chat over the gadget's own VM session (components/mg_chat). */
bool mg_chat_ready(void);
bool mg_chat_note_begin(void);
bool mg_chat_note_audio(const int16_t *pcm, size_t n);
void mg_chat_note_end(bool keep);
static bool s_wifi_turn;   /* the voice task's: this turn is a voice note */

/* Why a press can't reach Muse (aitoy_reach.h): the press's own state, the voice task's; the flags the phone's
 * no_network sets, any task. */
static bool s_press_refused;           /* this press can't reach Muse: no turn, no gesture to the app */
static volatile bool s_phone_press;    /* this press's turn goes through the phone (BLE or held) */
static volatile bool s_phone_wait;     /* a kept turn through the phone waits for its answer (the face thinks) */
static volatile bool s_phone_abort;    /* the phone has no internet: the turn through it ends, nothing kept */

static void reach_show(aitoy_reach_t why)
{
    const char *text = aitoy_reach_text(why);
    if (!text) {
        return;
    }
    BK_LOGI("ptt", "@reach %s\r\n", text);
    if (!aitoy_ui_screen_is_on()) {
        aitoy_ui_screen(true);
    }
    aitoy_ui_caption(text, AITOY_REACH_SHOW_MS);
}

static int route(bool wifi_ready)
{
    int r = (int)mg_voice_route(wifi_ready);
    s_press_refused = false;
    s_phone_press = false;
    s_phone_wait = false;
    s_phone_abort = false;
    aitoy_reach_in_t in = {.set_up = mg_bk_set_up(), .phone_link = mg_bk_connected(), .wifi_session = wifi_ready};
    in.have_state = mg_bk_phone_session_state(&in.state, &in.state_age_ms);
    aitoy_reach_t why = aitoy_reach_press(&in, r);
    if (why == AITOY_REACH_NO_PHONE || why == AITOY_REACH_NO_INTERNET) {
        s_press_refused = true;
        reach_show(why);
        return AITOY_ROUTE_NONE;   /* refused: nothing starts, the eyes stay where they were */
    }
    s_phone_press = r == AITOY_ROUTE_BLE || r == AITOY_ROUTE_HELD;
    return r;
}

static bool begin(int r, bool from_client)
{
    if (from_client) {
        s_phone_abort = false;   /* a new capture the app asked for: an older no_network ended its own turn */
    } else if (s_phone_abort) {
        return false;   /* no_network came during the press's pre-roll */
    }
    s_wifi_turn = r == AITOY_ROUTE_WIFI && !from_client;
    if (s_wifi_turn) {
        return mg_chat_note_begin();
    }
    return mg_voice_begin((mg_route_t)r, from_client);
}

static bool audio(const int16_t *pcm, size_t n)
{
    if (s_phone_abort && !s_wifi_turn) {
        return false;   /* the phone has no internet: the turn ends now */
    }
    return s_wifi_turn ? mg_chat_note_audio(pcm, n) : mg_voice_audio(pcm, n);
}

static void end(bool keep)
{
    if (s_wifi_turn) {
        s_wifi_turn = false;
        mg_chat_note_end(keep);
        return;
    }
    mg_voice_end(keep && !s_phone_abort);
}

static bool gesture(bool down)
{
    if (down && s_press_refused) {
        return false;   /* the eyes said why; the app gets nothing of it */
    }
    return mg_voice_gesture(down);
}

static bool mic_seen(int64_t *seen_us)
{
    if (aitoy_ui_wait_mic_dot(MIC_SEEN_CAP_MS)) {
        *seen_us = (int64_t)aitoy_audio_now_us();   /* the dot is on the panel by now: the capture's clock */
        return true;
    }
    BK_LOGW("ptt", "the mic dot wasn't on the panel within %d ms: the turn fails closed, nothing sent\r\n",
            MIC_SEEN_CAP_MS);
    return false;
}

/* The storage component's USB (ait_usb.c): a host's 1200-baud restart never cuts a recording. */
bool aitoy_restart_hold(void);
void aitoy_restart_release(void);

static bool mic_hold(bool on)
{
    static bool said;
    if (!on) {
        aitoy_restart_release();
        return true;
    }
    if (aitoy_restart_hold()) {
        said = false;
        return true;
    }
    if (!said) {
        said = true;
        BK_LOGI("ptt", "the gadget is restarting (a host's 1200 baud): the mic doesn't start\r\n");
    }
    return false;
}

static const aitoy_voice_ops_t s_ops = {
    .route = route,
    .gesture = gesture,
    .begin = begin,
    .audio = audio,
    .end = end,
    .capture_requested = mg_voice_capture_requested,
    .claim_turn = mg_voice_claim_turn,
    .barge_pause = mg_voice_barge_pause,
    .held_begin = mg_voice_held_begin,
    .hold = mg_voice_hold,
    .mic_seen = mic_seen,
    .wifi_ready = mg_chat_ready,
    .mic_hold = mic_hold,
};

/* The mic dot from the key's touch-down; the eyes listen once a turn opens. */
static void ui_mic(bool on, void *arg)
{
    (void)arg;
    aitoy_ui_set_mic(on);
}

static void ui_listening(bool on, void *arg)
{
    (void)arg;
    mg_bk_ui_listening(on);
}

static void ui_level(int level, void *arg)
{
    (void)arg;
    mg_bk_ui_level(level);
}

/* The turn's face timer (aitoy_face.h), under mg_lock: the protocol's own state is read with it. */
static aitoy_face_t s_face;

static void face_act(aitoy_face_act_t act, const char *why)
{
    if (act == AITOY_FACE_NONE) {
        return;
    }
    BK_LOGI("ptt", "face: %s (%s)\r\n", act == AITOY_FACE_DONE ? "done" : "idle", why);
    mg_bk_ui_assistant_state(act == AITOY_FACE_DONE ? mg_assistant_state_done : mg_assistant_state_idle);
}

static void ui_turn(const aitoy_voice_turn_t *t, void *arg)
{
    (void)arg;
    if (s_phone_abort) {
        /* ended for the phone's lost internet; the words are up already, the face goes back */
        s_phone_abort = false;
        s_phone_press = false;
        s_phone_wait = false;
        if (t->route == AITOY_ROUTE_BLE || t->route == AITOY_ROUTE_HELD || t->from_client) {
            mg_lock();
            s_face.armed = false;
            mg_unlock();
            face_act(AITOY_FACE_IDLE, "the phone has no internet");
        }
        return;
    }
    if (t->route != AITOY_ROUTE_BLE && t->route != AITOY_ROUTE_QUEUE && t->route != AITOY_ROUTE_HELD) {
        return;   /* refused, or failed closed: never listened */
    }
    s_phone_wait = s_phone_press && t->kept;
    s_phone_press = false;
    mg_lock();
    aitoy_face_act_t act = aitoy_face_turn_end(&s_face, t->kept, (int64_t)aitoy_audio_now_us());
    mg_unlock();
    face_act(act, "a press too short to keep");
}

static void ui_tick(void *arg)
{
    (void)arg;
    if (!mg_active()) {
        return;
    }
    bool playing = mg_voice_audible();
    mg_lock();
    bool reports = mg_proto_get()->reports_state;
    aitoy_face_act_t act = aitoy_face_tick(&s_face, playing, reports, (int64_t)aitoy_audio_now_us());
    mg_unlock();
    face_act(act, act == AITOY_FACE_DONE ? "playback over, the client sends no assistant_state"
                                         : "120 s without an assistant_state");
}

void mg_bk_audio_assistant_state(uint8_t state)
{
    mg_lock();
    aitoy_face_state(&s_face, state, (int64_t)aitoy_audio_now_us());
    mg_unlock();
    if (state != mg_assistant_state_thinking && state != mg_assistant_state_responding) {
        s_phone_wait = false;   /* the turn's answer settled */
    }
}

/* The phone's device-session state. no_network while a turn through it is pending ends the turn: the mic's
 * (the voice task ends it at its next frame: nothing kept) or the wait for its answer (the face goes back). */
void mg_bk_audio_phone_state(uint8_t state)
{
    aitoy_voice_state_t st = aitoy_voice_state();
    bool capturing = (s_phone_press && (st == AITOY_VOICE_PREROLL || st == AITOY_VOICE_TALKING ||
                                        st == AITOY_VOICE_POSTROLL)) ||
                     st == AITOY_VOICE_CLIENT;
    mg_lock();
    bool waiting = s_phone_wait && s_face.armed;
    mg_unlock();
    aitoy_reach_t why = aitoy_reach_state(state, capturing || waiting);
    if (why == AITOY_REACH_GO) {
        return;
    }
    reach_show(why);
    if (capturing) {
        s_phone_abort = true;
        aitoy_voice_kick();
        return;
    }
    s_phone_wait = false;
    mg_lock();
    s_face.armed = false;
    mg_unlock();
    face_act(AITOY_FACE_IDLE, "the phone has no internet");
}

static const aitoy_voice_ui_t s_ui = {
    .mic = ui_mic,
    .listening = ui_listening,
    .level = ui_level,
    .turn = ui_turn,
    .tick = ui_tick,
};

void aitoy_audio_start(void)
{
    aitoy_audio_set_volume(mg_bk_speaker_volume());
    int rc = aitoy_audio_path_start();
    if (rc) {
        BK_LOGE("aud", "audio path failed (%d): no speaker or mic\r\n", rc);
        return;
    }
    if (aitoy_player_start() != 0) {
        BK_LOGE("aud", "no playback task\r\n");
    }
    if (aitoy_voice_start(&s_ops, &s_ui) != 0) {
        BK_LOGE("aud", "no push-to-talk\r\n");
    }
}

/* A key event's time (mg_now_ms, the AON clock in ms) on the audio clock. */
static uint64_t key_us(uint32_t t_ms)
{
    uint64_t now_us = aitoy_audio_now_us();
    uint32_t ago_ms = mg_now_ms() - t_ms;
    return ago_ms < 10000 && now_us > ago_ms * 1000ULL ? now_us - ago_ms * 1000ULL : now_us;
}

/* The talk key's debounced edge; t_ms is its touch-down (or its release). */
void mg_bk_audio_talk(bool down, uint32_t t_ms)
{
    aitoy_voice_talk_key(down, key_us(t_ms));
}

/* The talk key still down at a hold mark of held_ms, at t_ms: from the threshold's on, the press is a turn. */
void mg_bk_audio_talk_held(uint32_t t_ms, uint32_t held_ms)
{
    if (held_ms >= AITOY_HOLD_MS) {
        aitoy_voice_talk_held(key_us(t_ms));
    }
}

void mg_bk_audio_play_kick(void)
{
    aitoy_player_kick();
}

void mg_bk_audio_capture_request(bool start)
{
    (void)start;
    aitoy_voice_kick();   /* the voice task polls mg_voice_capture_requested */
}

void mg_bk_audio_set_volume(uint8_t volume)
{
    aitoy_audio_set_volume(volume);
}

void mg_bk_audio_mic_gain(uint8_t gain)
{
    aitoy_audio_set_mic_level(gain);
}
