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
 * The gadget's Wi-Fi on Armino (mg_wifi.h). The CP runs the radio and the supplicant; this AP side drives them
 * through the SDK's Wi-Fi API (bk_wifi_*, mailbox calls to the CP) and hears back through its events.
 *
 * One attempt = configure the network and start the station; the supplicant tries a couple of scans, then reports
 * the outcome (connected and an address, or a disconnect with a reason). Every retry, and every drop after a link
 * was up, goes through mgw_backoff_ms(): 1, 2, 4 ... 60 s. A background retry waits while a voice turn streams.
 *
 * A saved network's kind (MGW_AUTH_*) is pinned at every join, as the ESP32's threshold is: a PSK network joins only
 * an access point with WPA2-Personal or better, an SAE one only WPA3 (its transition mode too), never open, WEP or
 * WPA. An SAE network's join is held to SAE with protected management frames required before it starts (the station
 * config's security, which tools/sdk_wifi_sae_only.patch makes the CP honor); for the others the CP's supplicant
 * takes the security from the access point (wlan_sta_set offers PSK and SAE for any password). Either way the check
 * is also on the link as it comes up (and on the access points a move to a stronger one picks): a weaker one is left
 * as a failed attempt.
 *
 * SDK notes: the fast-connect info (BSSID, PSK) stays in the CP's RAM (is_not_support_auto_fci): left on, the CP
 * writes it to easyflash at every new link. bk_wifi_sta_stop() on the AP removes the station's lwIP netif and
 * nothing in the SDK adds it back, so a restart adds it again (host_wlan_add_netif).
 */
#include <stdio.h>
#include <string.h>

#include <components/event.h>
#include <components/log.h>
#include <components/netif.h>
#include <modules/wifi.h>
#include <modules/wifi_types.h>
#include <os/mem.h>
#include <os/os.h>

#include "mg_wifi.h"
#include "mg_wifi_priv.h"

#define TAG "mg.wifi"

#define TASK_STACK 4096
#define QUEUE_LEN 16
#define ATTEMPT_MS 30000        /* no outcome by then: a failed attempt (the SDK's DHCP timeout is 20 s) */
#define TRIAL_MS 60000          /* a setup join's whole budget (the phone's window is 120 s) */
#define TRIAL_TRIES 3
#define BUSY_DEFER_MS 5000
#define IGNORE_LOCAL_MS 2000    /* the disconnect our own restart causes */
#define RSSI_EVERY_MS 10000
#define SCAN_MS 8000
#define SCAN_MAX_APS 48

int host_wlan_add_netif(uint8_t *mac);   /* lwip_intf_v2_1 port/net.h */
bool wifi_sta_is_started(void);          /* bk_wifi wifi_api.c */

enum {
	M_WAKE = 1,       /* Link setup's request (s_req) or the saved networks (s_stored) changed */
	M_SCAN,           /* a = token, or -1 */
	M_CONNECTED,
	M_DISCONNECTED,   /* a = reason, b = local */
	M_GOT_IP,
	M_DHCP_TIMEOUT,
	M_SCAN_DONE,
};

typedef struct {
	uint8_t type;
	uint8_t b;
	uint8_t attempt;   /* the radio attempt an SDK event was posted under (s_attempt) */
	uint8_t pad;
	int32_t a;
} msg_t;

typedef struct {
	char ssid[MGW_SSID_MAX + 1];
	char pass[MGW_PASS_MAX + 1];
	int auth;   /* MGW_AUTH_* */
} net_t;

static const mg_wifi_ops_t *s_ops;
static beken_mutex_t s_mtx;
static beken_queue_t s_q;
static beken_thread_t s_task;
static volatile bool s_started;

/* under s_mtx */
static mgw_store_t s_store;
#ifndef MG_PSRAM_BSS
#define MG_PSRAM_BSS
#endif
static mgw_rec_t s_rec MG_PSRAM_BSS;   /* PSRAM: the SRAM heap is what Wi-Fi sends from */
static mgw_rec_t s_undo MG_PSRAM_BSS;  /* the record the last mg_wifi_save replaced */
static uint32_t s_undo_seq;            /* the store's seq that save wrote (0: nothing to take back) */
static mg_wifi_status_t s_st;
static int8_t s_cand;            /* the saved network being joined (0: the first) */
/* Link setup's latest request: its callers only write it, the task takes it every round (M_WAKE, else within a
 * second), so a full queue loses none, and a request the task hasn't taken yet is replaced by a later one. */
enum { REQ_NONE = 0, REQ_JOIN, REQ_END };
static uint8_t s_req, s_req_token;
/* The saved networks changed (a join from the console, a forget): the task retargets at its next round, whether or not
 * its wake-up found room in the queue. Under s_mtx. */
static bool s_stored;
static bool s_req_adopt;
static net_t s_req_net;

/* the task's own: the join across the saved networks (app.c join_saved_networks) */
static bool s_tried[MGW_KNOWN_MAX];   /* this round */
#define SCAN_JOIN (-3)                /* s_scan_token: a scan for the join */
#define SCAN_STALE (-4)               /* ...that the join no longer waits for (retargeted meanwhile) */
#define SCAN_NODE (-5)                /* ...a look for a stronger access point of the network we're on */
/* The strongest access point of a network, as the ESP32 joins it (WIFI_CONNECT_AP_BY_SIGNAL): Beken's supplicant
 * joins by name and takes whichever access point it sees first, which in a mesh is often a far one. Some seconds
 * after a join by name the task scans; an access point of the same network >= NODE_MARGIN_DB stronger becomes the
 * one the radio joins (wifi_sta_config_t.bssid with CONFIG_BSSID_CONNECT on the CP), until a join to it fails or
 * the network changes. */
#define NODE_CHECK_MS 6000
#define NODE_MARGIN_DB 10
static bool s_node_lock;
static uint8_t s_node_bssid[6], s_node_chan;
static char s_node_ssid[MGW_SSID_MAX + 1];
static uint32_t s_node_check_at;      /* 0: none due */
static uint32_t s_seen[SCAN_MAX_APS]; /* the last scan's names (CRC-32), for "hidden" */
static int s_seen_n;
static uint32_t s_seen_at;
#define SEEN_FRESH_MS (10u * 60u * 1000u)

/* the task's own */
static bool s_sta_on;            /* the station is started with s_radio */
static bool s_drain_owed;        /* a stop's event barrier didn't reach the event task: its attempt number stays */
static net_t s_radio;            /* the network configured into the radio */
static volatile uint8_t s_attempt;   /* each radio start and stop: an SDK event posted under an earlier one is stale */
static net_t s_trial;            /* the setup join being tried, and its token */
static uint8_t s_trial_token;
static bool s_trial_on, s_trial_told;
static uint32_t s_trial_until, s_trial_tries;
static int s_trial_reason;       /* its last attempt's disconnect reason */
static uint32_t s_attempt_until, s_next_at, s_up_at, s_ignore_local_until, s_rssi_at;
static bool s_deferred;          /* a retry is waiting for a voice turn (logged once) */
static int s_scan_token = -2;    /* -2 none */
static uint32_t s_scan_until;
static uint8_t s_mac[6];

static uint32_t now_ms(void)
{
	return rtos_get_time();
}

static bool after(uint32_t t, uint32_t now)
{
	return (int32_t)(now - t) >= 0;
}

static void copy(char *dst, size_t cap, const char *src)
{
	size_t n = src ? strlen(src) : 0;
	if (n >= cap) {
		n = cap - 1;
	}
	memcpy(dst, src ? src : "", n);
	dst[n] = 0;
}

static void wipe(void *p, size_t n)
{
	volatile uint8_t *v = p;
	while (n--) {
		*v++ = 0;
	}
}

static bool post(uint8_t type, int32_t a, uint8_t b)
{
	msg_t m = {.type = type, .a = a, .b = b, .attempt = s_attempt};
	if (!s_q || rtos_push_to_queue(&s_q, &m, 0) != BK_OK) {
		BK_LOGW(TAG, "queue full: event %u dropped\r\n", type);
		return false;
	}
	return true;
}

const char *mg_wifi_state_name(mg_wifi_state_t st)
{
	static const char *const n[] = {"off", "no network", "joining", "waiting", "up"};
	return (unsigned)st < sizeof(n) / sizeof(n[0]) ? n[st] : "?";
}

/* ---- status ---- */

static void set_state(mg_wifi_state_t st)
{
	mg_wifi_status_t copy_st;
	rtos_lock_mutex(&s_mtx);
	bool changed = s_st.state != st;
	s_st.state = st;
	s_st.trial = s_trial_on;
	s_st.stored = (s_rec.flags & MGW_F_NETWORK) != 0;
	s_st.known = (uint8_t)mgw_known_count(&s_rec);
	s_st.endpoints = s_rec.noise_host[0] || s_rec.api_url_v2[0];
	copy(s_st.ssid, sizeof(s_st.ssid), s_radio.ssid);
	if (st != MG_WIFI_UP) {
		s_st.rssi = 0;
		s_st.ip[0] = s_st.gw[0] = s_st.dns[0] = 0;
	}
	copy_st = s_st;
	rtos_unlock_mutex(&s_mtx);
	if (changed && s_ops->changed) {
		s_ops->changed(&copy_st);
	}
}

static void refresh_link(void)
{
	wifi_link_status_t ls;
	netif_ip4_config_t ip;
	memset(&ls, 0, sizeof(ls));
	memset(&ip, 0, sizeof(ip));
	bool have_ls = bk_wifi_sta_get_link_status(&ls) == BK_OK;
	wipe(ls.password, sizeof(ls.password));
	bool have_ip = bk_netif_get_ip4_config(NETIF_IF_STA, &ip) == BK_OK;
	rtos_lock_mutex(&s_mtx);
	if (have_ls) {
		s_st.rssi = ls.rssi;
		s_st.channel = ls.channel;
	}
	if (have_ip) {
		copy(s_st.ip, sizeof(s_st.ip), ip.ip);
		copy(s_st.gw, sizeof(s_st.gw), ip.gateway);
		copy(s_st.dns, sizeof(s_st.dns), ip.dns);
	}
	rtos_unlock_mutex(&s_mtx);
}

void mg_wifi_status(mg_wifi_status_t *out)
{
	if (!s_mtx) {
		memset(out, 0, sizeof(*out));
		return;
	}
	rtos_lock_mutex(&s_mtx);
	*out = s_st;
	uint32_t now = now_ms();
	out->up_ms = s_st.state == MG_WIFI_UP ? now - s_up_at : 0;
	out->next_ms = s_st.state == MG_WIFI_WAITING && !after(s_next_at, now) ? s_next_at - now : 0;
	rtos_unlock_mutex(&s_mtx);
}

/* The servers the gadget sends its account and VM credentials to: only the ones the Muse app sends, exactly (the
 * ESP32's muse_server_hosts.h, the same as Link setup takes); empty means the default. */
static bool api_allowed(const char *url)
{
	return !url || !url[0] || !strcmp(url, MGW_DEFAULT_API_URL) || !strcmp(url, "https://hatch-api.meta.ai");
}

static bool noise_allowed(const char *host)
{
	return !host || !host[0] || !strcmp(host, MGW_DEFAULT_NOISE_HOST);
}

void mg_wifi_endpoints(char *noise_host, size_t nh_cap, char *api_url_v2, size_t api_cap)
{
	static const mgw_rec_t none;
	const mgw_rec_t *r = s_mtx ? &s_rec : &none;
	if (s_mtx) {
		rtos_lock_mutex(&s_mtx);
	}
	if (noise_host) {
		copy(noise_host, nh_cap, r->noise_host[0] && noise_allowed(r->noise_host) ? r->noise_host : MGW_DEFAULT_NOISE_HOST);
	}
	if (api_url_v2) {
		copy(api_url_v2, api_cap, r->api_url_v2[0] && api_allowed(r->api_url_v2) ? r->api_url_v2 : MGW_DEFAULT_API_URL);
	}
	if (s_mtx) {
		rtos_unlock_mutex(&s_mtx);
	}
}

bool mgw_preferred_vm(char *out, size_t cap)
{
	bool have = false;
	if (s_mtx) {
		rtos_lock_mutex(&s_mtx);
		have = s_rec.preferred_vm[0] != 0;
		copy(out, cap, s_rec.preferred_vm);
		rtos_unlock_mutex(&s_mtx);
	} else {
		copy(out, cap, "");
	}
	return have;
}

bool mg_wifi_setup_node_id(char *out, size_t cap)
{
	bool have = false;
	if (s_mtx) {
		rtos_lock_mutex(&s_mtx);
		have = s_rec.node_id[0] != 0;
		copy(out, cap, s_rec.node_id);
		rtos_unlock_mutex(&s_mtx);
	} else {
		copy(out, cap, "");
	}
	return have;
}

bool mg_wifi_started(void)
{
	return s_started;
}

const mg_wifi_ops_t *mgw_ops(void)
{
	return s_ops;
}

/* ---- the radio ---- */

static bk_err_t on_wifi_event(void *arg, event_module_t m, int id, void *data);

/* Every SDK event posted before this call has reached on_wifi_event/on_netif_event (and so the queue, under the
 * attempt number it ran under) when it returns true. At the pinned SDK, bk_event_register_cb is a synchronous message
 * through the event task's own queue (bk_event/event.c: the task takes messages in order and signals the caller once
 * it took this one); the callback is registered already, so it changes nothing and the task answers
 * BK_ERR_EVENT_CB_EXIST. Any other error came before the message reached the task (no memory for it or its
 * semaphore, the queue refused it): false, nothing is known about the earlier events. */
static bool events_drain(void)
{
	bk_err_t rc = bk_event_register_cb(EVENT_MOD_WIFI, EVENT_ID_ALL, on_wifi_event, NULL);
	return rc == BK_OK || rc == BK_ERR_EVENT_CB_EXIST;
}

/* The station stops; its attempt's events are all in before the number moves. The CP confirms the stop on the same
 * mailbox channel, after the events it sent before, and the Wi-Fi driver task posts those to the event task before
 * it takes the confirmation (bk_wifi_driver/wdrv_main.c, wdrv_rx.c), so when the CP's stop went through, a delayed
 * connect, drop or DHCP timeout of this attempt isn't counted as the next one's. The SDK's bk_wifi_sta_stop reports
 * success even when the CP's stop failed or timed out; then only link_is_ours and the local-disconnect window catch
 * a late event. A barrier that doesn't reach the event task (tried a few
 * times) leaves the number where it is, owed to the next stop: false, and no attempt starts on it. */
static bool radio_stop(void)
{
	if (s_sta_on) {
		s_ignore_local_until = now_ms() + IGNORE_LOCAL_MS;
		if (wifi_sta_is_started()) {
			bk_wifi_sta_stop();          /* removes the station's netif ... */
			host_wlan_add_netif(s_mac);  /* ... which only bk_wifi_init() would add back */
		}
		s_sta_on = false;
		s_drain_owed = true;
	}
	for (int i = 0; s_drain_owed && i < 3; i++) {
		if (events_drain()) {
			s_drain_owed = false;
			s_attempt++;
		} else {
			rtos_delay_milliseconds(10);
		}
	}
	if (s_drain_owed) {
		BK_LOGW(TAG, "the stopped station's events aren't known to be in: no new attempt yet\r\n");
	}
	return !s_drain_owed;
}

static void schedule_retry(void);

static void radio_join(const net_t *n)
{
	wifi_sta_config_t c;
	if (!radio_stop()) {
		schedule_retry();   /* a later round stops again first */
		return;
	}
	memset(&c, 0, sizeof(c));
	copy(c.ssid, sizeof(c.ssid), n->ssid);
	copy(c.password, sizeof(c.password), n->pass);
	/* An SAE network goes to the CP as SAE only: SAE alone, protected management frames required, never WPA2-PSK
	 * (tools/sdk_wifi_sae_only.patch). For any other kind the security stays unset and the CP's supplicant takes it
	 * from the access point. Either way the kind is checked again on the link (link_kind_ok). */
	if (n->auth == MGW_AUTH_SAE) {
		c.security = WIFI_SECURITY_WPA3_SAE;
	}
	c.is_not_support_auto_fci = 1;   /* fast-connect info in RAM only (never easyflash) */
	c.auto_reconnect_count = 2;      /* a couple of tries per attempt, then the outcome is reported */
	c.disable_auto_reconnect_after_disconnect = true;   /* a drop comes back to us (backoff) */
	bool node = s_node_lock && !strcmp(s_node_ssid, n->ssid);
	if (node) {
		memcpy(c.bssid, s_node_bssid, sizeof(c.bssid));
		c.channel = s_node_chan;
	} else {
		s_node_lock = false;
	}
	if (&s_radio != n) {
		s_radio = *n;
	}
	s_attempt++;   /* events from before this start are an earlier attempt's */
	if (node) {
		BK_LOGI(TAG, "joining \"%s\"%s at its access point %02x:%02x:%02x:%02x:%02x:%02x (ch %u)\r\n", n->ssid,
			n->pass[0] ? "" : " (open)", s_node_bssid[0], s_node_bssid[1], s_node_bssid[2], s_node_bssid[3],
			s_node_bssid[4], s_node_bssid[5], (unsigned)s_node_chan);
	} else {
		BK_LOGI(TAG, "joining \"%s\"%s\r\n", n->ssid, n->pass[0] ? "" : " (open)");
	}
	bk_err_t rc = bk_wifi_sta_set_config(&c);
	if (rc == BK_OK) {
		rc = bk_wifi_sta_start();
	}
	wipe(&c, sizeof(c));
	s_sta_on = true;   /* started or not, the next restart stops it first */
	s_attempt_until = now_ms() + ATTEMPT_MS;
	if (rc != BK_OK) {
		BK_LOGW(TAG, "the station didn't start (%d)\r\n", (int)rc);
		s_attempt_until = now_ms();   /* fails at the next round */
	}
	set_state(MG_WIFI_JOINING);
}

/* Whether an access point's security is what a network of this kind may join (the ESP32 wifi_mgr's threshold):
 * WPA2-Personal or better for PSK; WPA3 for SAE (its transition mode too: the supplicant takes SAE over PSK there);
 * OWE for OWE. Open, and a network saved without a kind (the console's joins), take any. */
static bool kind_ok(int auth, wifi_security_t sec)
{
	switch (auth) {
	case MGW_AUTH_PSK:
		return sec == WIFI_SECURITY_WPA2_TKIP || sec == WIFI_SECURITY_WPA2_AES || sec == WIFI_SECURITY_WPA2_MIXED ||
		       sec == WIFI_SECURITY_WPA3_SAE || sec == WIFI_SECURITY_WPA3_WPA2_MIXED;
	case MGW_AUTH_SAE:
		return sec == WIFI_SECURITY_WPA3_SAE || sec == WIFI_SECURITY_WPA3_WPA2_MIXED;
	case MGW_AUTH_OWE:
		return sec == WIFI_SECURITY_OWE;
	default:
		return true;
	}
}

/* What the radio should be on: the setup's trial network, else the saved network being joined (the first unless
 * the join moved on to another). */
static bool target(net_t *out)
{
	bool have = false;
	if (s_trial_on) {
		*out = s_trial;
		return true;
	}
	mgw_net_t n;
	rtos_lock_mutex(&s_mtx);
	if (!mgw_known_get(&s_rec, s_cand, &n)) {
		s_cand = 0;
	}
	if (mgw_known_get(&s_rec, s_cand, &n)) {
		copy(out->ssid, sizeof(out->ssid), n.ssid);
		copy(out->pass, sizeof(out->pass), n.pass);
		out->auth = mgw_known_auth(&s_rec, s_cand);
		have = true;
	}
	wipe(&n, sizeof(n));
	rtos_unlock_mutex(&s_mtx);
	return have;
}

/* Whether the last scan (if recent) showed a name: 1 it did, 0 it didn't (a hidden network), -1 no recent scan. */
static int seen(const char *ssid)
{
	if (!s_seen_at || now_ms() - s_seen_at > SEEN_FRESH_MS) {
		return -1;
	}
	uint32_t h = mgw_crc32(ssid, strlen(ssid));
	for (int i = 0; i < s_seen_n; i++) {
		if (s_seen[i] == h) {
			return 1;
		}
	}
	return 0;
}

static bool same(const net_t *a, const net_t *b)
{
	return !strcmp(a->ssid, b->ssid) && !strcmp(a->pass, b->pass) && a->auth == b->auth;
}

/* Join the target now, or go quiet when there is none. */
static void retarget(void)
{
	net_t n;
	if (!target(&n)) {
		radio_stop();
		memset(&s_radio, 0, sizeof(s_radio));
		set_state(MG_WIFI_NO_NETWORK);
		return;
	}
	rtos_lock_mutex(&s_mtx);
	s_st.failures = 0;
	rtos_unlock_mutex(&s_mtx);
	memset(s_tried, 0, sizeof(s_tried));
	if (s_scan_token == SCAN_JOIN) {
		s_scan_token = SCAN_STALE;
	}
	radio_join(&n);
	wipe(&n, sizeof(n));
}

/* The join moves on to saved network k (this round). */
static void join_known(int k, const char *how)
{
	net_t n;
	rtos_lock_mutex(&s_mtx);
	s_cand = (int8_t)k;
	rtos_unlock_mutex(&s_mtx);
	if (!target(&n)) {
		schedule_retry();
		return;
	}
	BK_LOGI(TAG, "saved network %d of %u: \"%s\" (%s)\r\n", k + 1, (unsigned)s_st.known, n.ssid, how);
	radio_join(&n);
	wipe(&n, sizeof(n));
}

/* The round is over (every saved network the scan showed, and the hidden ones, tried): back to the first, after
 * the backoff. */
static void round_over(void)
{
	memset(s_tried, 0, sizeof(s_tried));
	rtos_lock_mutex(&s_mtx);
	s_cand = 0;
	rtos_unlock_mutex(&s_mtx);
	schedule_retry();
}

/* After a scan for the join: the strongest saved network it shows not yet tried, else a hidden one by name. */
static void join_pick(const mgw_ap_t *aps, int n)
{
	rtos_lock_mutex(&s_mtx);
	int k = mgw_known_best(&s_rec, aps, n, s_tried);
	bool by_name = false;
	if (k < 0) {
		k = mgw_known_next_hidden(&s_rec, s_tried);
		by_name = k >= 0;
	}
	rtos_unlock_mutex(&s_mtx);
	if (k < 0) {
		BK_LOGI(TAG, "no other saved network in range\r\n");
		round_over();
		return;
	}
	s_tried[k] = true;
	join_known(k, by_name ? "hidden: joined by name" : "the strongest saved network in range");
}

/* The join couldn't reach saved network s_cand: with others saved, scan for the strongest of them (or, if no
 * scan runs, the next in order); with one, the backoff. */
static void scan_start(int token);
static void join_next(void)
{
	int count = s_st.known, cand = s_cand;
	if (count <= 1) {
		schedule_retry();
		return;
	}
	s_tried[cand] = true;
	if (s_scan_token == -2) {
		scan_start(SCAN_JOIN);
		if (s_scan_token == SCAN_JOIN) {
			s_next_at = now_ms() + SCAN_MS + 2000;   /* the scan's end decides; this is only its bound */
			set_state(MG_WIFI_WAITING);
			return;
		}
	}
	for (int k = 0; k < count; k++) {
		if (!s_tried[k]) {
			s_tried[k] = true;
			join_known(k, "next in order (no scan)");
			return;
		}
	}
	round_over();
}

static void schedule_retry(void)
{
	rtos_lock_mutex(&s_mtx);
	uint32_t f = ++s_st.failures;
	rtos_unlock_mutex(&s_mtx);
	uint32_t wait = mgw_backoff_ms(f);
	s_next_at = now_ms() + wait;
	BK_LOGI(TAG, "next try in %u s\r\n", (unsigned)(wait / 1000));
	set_state(MG_WIFI_WAITING);
}

static bool wrong_password(int reason)
{
	return reason == WIFI_REASON_WRONG_PASSWORD || reason == WIFI_REASON_4WAY_HANDSHAKE_TIMEOUT ||
	       reason == WIFI_REASON_IEEE_802_1X_AUTH_FAILED;
}

/* Why a setup join failed, for Link setup's wifi_failed, from the last attempt's reason (wifi_err_reason_t). */
static int setup_reason(int reason, bool out_of_time)
{
	switch (reason) {
	case WIFI_REASON_NO_AP_FOUND:
		return MG_WIFI_SETUP_NOT_FOUND;
	case WIFI_REASON_WRONG_PASSWORD:
	case WIFI_REASON_4WAY_HANDSHAKE_TIMEOUT:
	case WIFI_REASON_IEEE_802_1X_AUTH_FAILED:
		return MG_WIFI_SETUP_WRONG_PASSWORD;
	case WIFI_REASON_GROUP_CIPHER_NOT_VALID:
	case WIFI_REASON_PAIRWISE_CIPHER_NOT_VALID:
	case WIFI_REASON_AKMP_NOT_VALID:
	case WIFI_REASON_UNSUPPORTED_RSN_IE_VERSION:
	case WIFI_REASON_INVALID_RSN_IE_CAPAB:
	case WIFI_REASON_CIPHER_SUITE_REJECTED:
	case WIFI_REASON_BAD_CIPHER_OR_AKM:
		return MG_WIFI_SETUP_UNSUPPORTED_SECURITY;
	case WIFI_REASON_DHCP_TIMEOUT:
		return MG_WIFI_SETUP_NO_IP;
	case WIFI_REASON_TIMEOUT:
		return MG_WIFI_SETUP_TIMEOUT;
	default:
		return out_of_time ? MG_WIFI_SETUP_TIMEOUT : MG_WIFI_SETUP_FAILED;
	}
}

static void trial_failed(int result)
{
	uint8_t tok = s_trial_token;
	s_trial_on = false;
	wipe(&s_trial, sizeof(s_trial));
	BK_LOGI(TAG, "setup network: couldn't join (result %d)\r\n", result);
	if (s_ops->setup_result) {
		s_ops->setup_result(tok, result);
	}
	retarget();   /* back to the stored network, if any */
}

static void attempt_failed(int reason);

/* The link coming up is on an access point the network's kind allows; else it is left, as a failed attempt (an
 * unreadable link status counts as not allowed). */
static bool link_kind_ok(void)
{
	if (s_radio.auth != MGW_AUTH_PSK && s_radio.auth != MGW_AUTH_SAE && s_radio.auth != MGW_AUTH_OWE) {
		return true;
	}
	wifi_link_status_t ls;
	memset(&ls, 0, sizeof(ls));
	bool have = bk_wifi_sta_get_link_status(&ls) == BK_OK;
	wipe(ls.password, sizeof(ls.password));
	if (have && kind_ok(s_radio.auth, ls.security)) {
		return true;
	}
	BK_LOGW(TAG, "\"%s\": the access point's security (%d) is below the network's saved kind: left\r\n", s_radio.ssid,
		have ? (int)ls.security : -1);
	radio_stop();
	rtos_lock_mutex(&s_mtx);
	s_st.last_reason = WIFI_REASON_AKMP_NOT_VALID;
	rtos_unlock_mutex(&s_mtx);
	attempt_failed(WIFI_REASON_AKMP_NOT_VALID);
	return false;
}

/* The SDK's events reach this task late, through its own event task (radio_stop drains them before the attempt
 * number moves). A link or an address counts only when the radio, asked now, is connected on the network this
 * attempt configured (and the station has an address); a drop, or a DHCP timeout once the station has its address,
 * is stale while the radio is still up on it. */
static bool link_is_ours(bool need_ip)
{
	wifi_link_status_t ls;
	memset(&ls, 0, sizeof(ls));
	bool up = bk_wifi_sta_get_link_status(&ls) == BK_OK &&
		  (ls.state == WIFI_LINKSTATE_STA_CONNECTED || ls.state == WIFI_LINKSTATE_STA_GOT_IP) &&
		  !strcmp(ls.ssid, s_radio.ssid);
	wipe(ls.password, sizeof(ls.password));
	if (up && need_ip) {
		netif_ip4_config_t ip;
		memset(&ip, 0, sizeof(ip));
		up = bk_netif_get_ip4_config(NETIF_IF_STA, &ip) == BK_OK && ip.ip[0] && strcmp(ip.ip, "0.0.0.0") != 0;
	}
	return up;
}

/* An attempt ended without a link, or the link dropped. */
static void attempt_failed(int reason)
{
	if (s_node_lock) {
		BK_LOGI(TAG, "the chosen access point didn't take: by name again\r\n");
		s_node_lock = false;
	}
	s_node_check_at = 0;
	if (s_trial_on) {
		s_trial_tries++;
		s_trial_reason = reason;
		bool out_of_time = after(s_trial_until, now_ms());
		if (!s_trial_told && (wrong_password(reason) || s_trial_tries >= TRIAL_TRIES || out_of_time)) {
			trial_failed(setup_reason(reason, out_of_time));
			return;
		}
		schedule_retry();
		return;
	}
	if (s_st.state == MG_WIFI_UP) {
		memset(s_tried, 0, sizeof(s_tried));   /* a drop: the same network again first (a new round) */
		schedule_retry();
		return;
	}
	join_next();
}

/* The setup join's whole budget (TRIAL_MS) is over without an outcome: one timeout, then the stored network. */
static bool trial_out_of_time(void)
{
	if (!s_trial_on || s_trial_told || !after(s_trial_until, now_ms())) {
		return false;
	}
	BK_LOGW(TAG, "setup network: no link within %u s\r\n", (unsigned)(TRIAL_MS / 1000));
	trial_failed(setup_reason(s_trial_reason, true));
	return true;
}

static void on_up(void)
{
	if (trial_out_of_time()) {
		return;   /* too late for the setup: back to the stored network */
	}
	if (s_st.state != MG_WIFI_UP && !link_kind_ok()) {
		return;
	}
	s_up_at = now_ms();
	s_node_check_at = (!s_node_lock && !s_trial_on) ? (s_up_at + NODE_CHECK_MS) | 1u : 0;
	s_rssi_at = s_up_at + RSSI_EVERY_MS;
	rtos_lock_mutex(&s_mtx);
	s_st.failures = 0;
	s_st.last_reason = 0;
	rtos_unlock_mutex(&s_mtx);
	refresh_link();
	set_state(MG_WIFI_UP);
	mg_wifi_status_t st;
	mg_wifi_status(&st);
	BK_LOGI(TAG, "up on \"%s\": %s, gw %s, %d dBm, ch %u\r\n", st.ssid, st.ip, st.gw, st.rssi, st.channel);
	if (s_ops->changed) {
		s_ops->changed(&st);   /* the address and RSSI are news even if the state was already up */
	}
	if (s_trial_on && !s_trial_told) {
		s_trial_told = true;
		BK_LOGI(TAG, "setup network joined\r\n");
		if (s_ops->setup_result) {
			s_ops->setup_result(s_trial_token, MG_WIFI_SETUP_JOINED);
		}
	}
	if (!s_trial_on) {
		/* joined saved network k: first from now on (tried first next time), and "hidden" as the last scan saw
		 * it */
		rtos_lock_mutex(&s_mtx);
		int k = s_cand;
		mgw_net_t n;
		bool have = mgw_known_get(&s_rec, k, &n);
		int vis = have ? seen(n.ssid) : -1;
		int hidden = vis < 0 ? -1 : !vis;
		if (have && (k > 0 || (hidden >= 0 && hidden != n.hidden))) {
			static mgw_rec_t r MG_PSRAM_BSS;
			r = s_rec;
			if (mgw_known_remember(&r, n.ssid, n.pass, hidden, -1) && mgw_store_save(&s_store, &r) == 0) {
				s_rec = r;
				s_cand = 0;
				if (k > 0) {
					BK_LOGI(TAG, "\"%s\" is the first saved network now\r\n", n.ssid);
				} else {
					BK_LOGI(TAG, "\"%s\": %s\r\n", n.ssid, hidden ? "hidden (not in the last scan)" : "not hidden");
				}
			}
			wipe(&r, sizeof(r));
		}
		wipe(&n, sizeof(n));
		rtos_unlock_mutex(&s_mtx);
		memset(s_tried, 0, sizeof(s_tried));
		set_state(MG_WIFI_UP);
		mg_wifi_muse_auto();
	}
}

/* ---- scans ---- */

/* After a join by name: the strongest access point of the network we're on; >= NODE_MARGIN_DB above ours, join it. */
static void node_pick(const wifi_scan_result_t *r)
{
	wifi_link_status_t ls;
	memset(&ls, 0, sizeof(ls));
	if (s_st.state != MG_WIFI_UP || bk_wifi_sta_get_link_status(&ls) != BK_OK) {
		return;
	}
	wipe(ls.password, sizeof(ls.password));
	int best = -1;
	for (int i = 0; i < r->ap_num; i++) {
		if (!strcmp(r->aps[i].ssid, s_radio.ssid) && kind_ok(s_radio.auth, r->aps[i].security) &&
		    (best < 0 || r->aps[i].rssi > r->aps[best].rssi)) {
			best = i;
		}
	}
	if (best < 0) {
		return;
	}
	const wifi_scan_ap_info_t *b = &r->aps[best];
	bool same = !memcmp(b->bssid, ls.bssid, sizeof(ls.bssid));
	BK_LOGI(TAG, "access points of \"%s\": on %02x:..:%02x:%02x at %d dBm; the strongest %02x:..:%02x:%02x at %d dBm (ch %u)\r\n",
		s_radio.ssid, ls.bssid[0], ls.bssid[4], ls.bssid[5], ls.rssi, b->bssid[0], b->bssid[4], b->bssid[5], b->rssi,
		(unsigned)b->channel);
	if (same || b->rssi < ls.rssi + NODE_MARGIN_DB) {
		return;
	}
	memcpy(s_node_bssid, b->bssid, sizeof(s_node_bssid));
	s_node_chan = b->channel;
	copy(s_node_ssid, sizeof(s_node_ssid), s_radio.ssid);
	s_node_lock = true;
	BK_LOGI(TAG, "moving to the stronger access point (%d dB better)\r\n", b->rssi - ls.rssi);
	net_t n = s_radio;
	radio_join(&n);
	wipe(&n, sizeof(n));
}

static void scan_start(int token)
{
	if (s_scan_token != -2) {
		if (token >= 0 && s_ops->scan_result) {
			s_ops->scan_result((uint8_t)token, NULL, 0);   /* one at a time */
		}
		return;
	}
	if (bk_wifi_scan_start(NULL) != BK_OK) {
		BK_LOGW(TAG, "scan didn't start\r\n");
		if (token >= 0 && s_ops->scan_result) {
			s_ops->scan_result((uint8_t)token, NULL, 0);
		}
		return;
	}
	s_scan_token = token;
	s_scan_until = now_ms() + SCAN_MS;
}

static void scan_finish(bool done)
{
	static mgw_ap_t aps[SCAN_MAX_APS] MG_PSRAM_BSS;
	int n = 0;
	int token = s_scan_token;
	if (token == -2) {
		return;
	}
	s_scan_token = -2;
	if (done) {
		wifi_scan_result_t r;
		memset(&r, 0, sizeof(r));
		if (bk_wifi_scan_get_result(&r) == BK_OK) {
			if (token == SCAN_NODE) {
				node_pick(&r);
			}
			for (int i = 0; i < r.ap_num && n < SCAN_MAX_APS; i++) {
				copy(aps[n].ssid, sizeof(aps[n].ssid), r.aps[i].ssid);
				aps[n].rssi = (int8_t)(r.aps[i].rssi < -127 ? -127 : r.aps[i].rssi > 0 ? 0 : r.aps[i].rssi);
				aps[n].secure = r.aps[i].security != WIFI_SECURITY_NONE;
				n++;
			}
			bk_wifi_scan_free_result(&r);
		}
	}
	n = mgw_scan_tidy(aps, n);
	if (done) {
		s_seen_n = n;
		for (int i = 0; i < n; i++) {
			s_seen[i] = mgw_crc32(aps[i].ssid, strlen(aps[i].ssid));
		}
		s_seen_at = now_ms() ? now_ms() : 1;
	}
	if (token == SCAN_STALE || token == SCAN_NODE) {
		return;
	}
	if (token == SCAN_JOIN) {
		BK_LOGI(TAG, "scan for the saved networks%s: %d networks in range\r\n", done ? "" : " (timed out)", n);
		join_pick(aps, n);
		return;
	}
	if (token >= 0) {
		BK_LOGI(TAG, "setup scan: %d networks\r\n", n);
		if (s_ops->scan_result) {
			s_ops->scan_result((uint8_t)token, aps, n);
		}
		return;
	}
	BK_LOGI(TAG, "@wifi scan%s: %d networks\r\n", done ? "" : " timed out", n);
	for (int i = 0; i < n && i < 20; i++) {
		BK_LOGI(TAG, "@wifi scan %4d dBm %s \"%s\"\r\n", aps[i].rssi, aps[i].secure ? "secure" : "open  ", aps[i].ssid);
	}
}

/* ---- events from the SDK (its event task: post and return) ---- */

static bk_err_t on_wifi_event(void *arg, event_module_t m, int id, void *data)
{
	(void)arg;
	(void)m;
	switch (id) {
	case EVENT_WIFI_STA_CONNECTED:
		post(M_CONNECTED, 0, 0);
		break;
	case EVENT_WIFI_STA_DISCONNECTED: {
		const wifi_event_sta_disconnected_t *d = data;
		post(M_DISCONNECTED, d ? d->disconnect_reason : 0, d ? d->local_generated : 0);
		break;
	}
	case EVENT_WIFI_SCAN_DONE:
		post(M_SCAN_DONE, 0, 0);
		break;
	default:
		break;
	}
	return BK_OK;
}

static bk_err_t on_netif_event(void *arg, event_module_t m, int id, void *data)
{
	(void)arg;
	(void)m;
	const netif_event_got_ip4_t *e = data;
	if (id != EVENT_NETIF_GOT_IP4 && id != EVENT_NETIF_DHCP_TIMEOUT) {
		return BK_OK;
	}
	if (e && e->netif_if != NETIF_IF_STA) {
		return BK_OK;
	}
	post(id == EVENT_NETIF_GOT_IP4 ? M_GOT_IP : M_DHCP_TIMEOUT, 0, 0);
	return BK_OK;
}

/* ---- the task ---- */

/* A setup join: its network on trial now (the stored ones stay stored). */
static void trial_start(const net_t *n, uint8_t token)
{
	mg_wifi_state_t st = s_st.state;
	s_trial = *n;
	s_trial_token = token;
	s_trial_on = true;
	s_trial_told = false;
	s_trial_tries = 0;
	s_trial_reason = 0;
	s_trial_until = now_ms() + TRIAL_MS;
	if (st == MG_WIFI_UP && same(n, &s_radio)) {
		on_up();   /* already on it: joined now */
	} else {
		retarget();
	}
}

/* The setup session ended: adopt (its commit stored the network: stay on it) or back to the stored ones. */
static void trial_end(bool adopt)
{
	mg_wifi_state_t st = s_st.state;
	bool was = s_trial_on;
	s_trial_on = false;
	wipe(&s_trial, sizeof(s_trial));
	if (!was) {
		return;
	}
	net_t n;
	bool have = target(&n);
	if (adopt && have && same(&n, &s_radio)) {
		BK_LOGI(TAG, "setup network stored\r\n");
		set_state(st);   /* refresh the stored flag */
		if (st == MG_WIFI_UP) {
			mg_wifi_muse_auto();   /* the new device token, over this network */
		}
	} else if (!have || !same(&n, &s_radio) || st != MG_WIFI_UP) {
		BK_LOGI(TAG, "setup ended without storing its network: back to the stored one\r\n");
		retarget();
	} else {
		/* it tried the network the gadget is on: stay on it, the trial flag cleared so the VM session runs again */
		BK_LOGI(TAG, "setup ended without storing its network: still on the stored one\r\n");
		set_state(st);
		mg_wifi_muse_auto();
	}
	wipe(&n, sizeof(n));
}

/* The saved networks changed: the task retargets at its next round (the wake-up only hurries it). */
static void stored_changed(void)
{
	rtos_lock_mutex(&s_mtx);
	s_stored = true;
	rtos_unlock_mutex(&s_mtx);
	(void)post(M_WAKE, 0, 0);
}

/* A change to the saved networks, and Link setup's latest request, if any (every round of the task). */
static void take_request(void)
{
	net_t n;
	rtos_lock_mutex(&s_mtx);
	uint8_t req = s_req, token = s_req_token;
	bool adopt = s_req_adopt, stored = s_stored;
	n = s_req_net;
	s_req = REQ_NONE;
	s_stored = false;
	wipe(&s_req_net, sizeof(s_req_net));
	rtos_unlock_mutex(&s_mtx);
	if (stored) {
		retarget();
	}
	if (req == REQ_JOIN) {
		trial_start(&n, token);
	} else if (req == REQ_END) {
		trial_end(adopt);
	}
	wipe(&n, sizeof(n));
}

static void handle(const msg_t *m)
{
	mg_wifi_state_t st = s_st.state;
	uint32_t now = now_ms();
	if ((m->type == M_CONNECTED || m->type == M_DISCONNECTED || m->type == M_GOT_IP || m->type == M_DHCP_TIMEOUT) &&
	    m->attempt != s_attempt) {
		return;   /* an earlier attempt's: never this one's outcome */
	}
	switch (m->type) {
	case M_SCAN:
		scan_start(m->a);
		break;
	case M_CONNECTED:
		if (st == MG_WIFI_JOINING && link_is_ours(false) && link_kind_ok()) {
			BK_LOGI(TAG, "associated, waiting for an address\r\n");
			s_attempt_until = now + ATTEMPT_MS;
		}
		break;
	case M_GOT_IP:
		if ((st == MG_WIFI_JOINING || st == MG_WIFI_UP) && link_is_ours(true)) {
			on_up();
		} else if (st == MG_WIFI_JOINING || st == MG_WIFI_UP) {
			BK_LOGW(TAG, "an address for a link that isn't this attempt's: not taken\r\n");
		}
		break;
	case M_DHCP_TIMEOUT:
		if (st == MG_WIFI_JOINING && link_is_ours(true)) {
			BK_LOGW(TAG, "a DHCP timeout while the station has its address on \"%s\": an earlier attempt's, not taken\r\n",
				s_radio.ssid);
		} else if (st == MG_WIFI_JOINING) {
			BK_LOGW(TAG, "no address (DHCP timeout)\r\n");
			rtos_lock_mutex(&s_mtx);
			s_st.last_reason = WIFI_REASON_DHCP_TIMEOUT;
			rtos_unlock_mutex(&s_mtx);
			attempt_failed(WIFI_REASON_DHCP_TIMEOUT);
		}
		break;
	case M_DISCONNECTED:
		if (m->b && !after(s_ignore_local_until, now)) {
			break;   /* our own restart */
		}
		if (st != MG_WIFI_JOINING && st != MG_WIFI_UP) {
			break;
		}
		if (link_is_ours(false)) {
			BK_LOGW(TAG, "a drop (reason %d) while the radio is up on \"%s\": an earlier attempt's, not taken\r\n",
				(int)m->a, s_radio.ssid);
			break;
		}
		rtos_lock_mutex(&s_mtx);
		s_st.last_reason = m->a;
		if (st == MG_WIFI_UP) {
			s_st.drops++;
		}
		rtos_unlock_mutex(&s_mtx);
		BK_LOGW(TAG, "%s \"%s\" (reason %d%s)\r\n", st == MG_WIFI_UP ? "lost" : "couldn't join", s_radio.ssid,
			(int)m->a, m->b ? ", local" : "");
		attempt_failed((int)m->a);
		break;
	case M_SCAN_DONE:
		scan_finish(true);
		break;
	default:
		break;
	}
}

static void tick(void)
{
	if (trial_out_of_time()) {
		return;
	}
	uint32_t now = now_ms();
	mg_wifi_state_t st = s_st.state;
	if (st == MG_WIFI_JOINING && after(s_attempt_until, now)) {
		BK_LOGW(TAG, "no link to \"%s\" after %u s\r\n", s_radio.ssid, (unsigned)(ATTEMPT_MS / 1000));
		rtos_lock_mutex(&s_mtx);
		s_st.last_reason = WIFI_REASON_TIMEOUT;
		rtos_unlock_mutex(&s_mtx);
		attempt_failed(WIFI_REASON_TIMEOUT);
	} else if (st == MG_WIFI_WAITING && s_scan_token != SCAN_JOIN && after(s_next_at, now)) {
		if (!s_trial_on && s_ops->busy && s_ops->busy()) {
			s_next_at = now + BUSY_DEFER_MS;   /* a voice turn streams: its audio first */
			if (!s_deferred) {
				s_deferred = true;
				BK_LOGI(TAG, "a voice turn streams: the next try waits for it\r\n");
			}
		} else {
			s_deferred = false;
			net_t n;
			if (target(&n)) {
				radio_join(&n);
			} else {
				retarget();
			}
			wipe(&n, sizeof(n));
		}
	} else if (st == MG_WIFI_UP && s_node_check_at && after(s_node_check_at, now) && s_scan_token == -2) {
		if (s_ops->busy && s_ops->busy()) {
			s_node_check_at = (now + BUSY_DEFER_MS) | 1u;   /* a voice turn streams: no scan under it */
		} else {
			s_node_check_at = 0;
			scan_start(SCAN_NODE);
		}
	} else if (st == MG_WIFI_UP && after(s_rssi_at, now)) {
		s_rssi_at = now + RSSI_EVERY_MS;
		refresh_link();
	}
	if (s_scan_token != -2 && after(s_scan_until, now)) {
		scan_finish(false);
	}
}

static uint32_t wait_ms(void)
{
	uint32_t now = now_ms(), w = 1000;
	uint32_t t = s_st.state == MG_WIFI_JOINING ? s_attempt_until : s_st.state == MG_WIFI_WAITING ? s_next_at : 0;
	if (t) {
		w = after(t, now) ? 0 : t - now;
	}
	return w > 1000 ? 1000 : w;
}

static void task(void *arg)
{
	(void)arg;
	retarget();
	for (;;) {
		msg_t m;
		if (rtos_pop_from_queue(&s_q, &m, wait_ms()) == BK_OK) {
			handle(&m);
		}
		take_request();
		tick();
	}
}

/* ---- the record ---- */

int mg_wifi_save(const mg_wifi_save_t *s)
{
	if (!s_mtx) {
		return -1;
	}
	if (!api_allowed(s->api_url_v2) || !noise_allowed(s->noise_host)) {
		BK_LOGE(TAG, "save: a Muse endpoint the Muse app doesn't send: refused\r\n");
		return -3;
	}
	if ((s->ssid && (!mgw_ssid_ok(s->ssid) || !mgw_pass_ok(s->pass) || !mgw_auth_fits(s->auth, s->pass))) ||
	    (s->api_url_v2 && strlen(s->api_url_v2) > MGW_URL_MAX) ||
	    (s->noise_host && strlen(s->noise_host) > MGW_URL_MAX) ||
	    (s->preferred_vm_id && strlen(s->preferred_vm_id) > MGW_VM_ID_MAX)) {
		BK_LOGE(TAG, "save: a field is too long for the record\r\n");
		return -2;
	}
	int vis = s->ssid ? seen(s->ssid) : -1;
	rtos_lock_mutex(&s_mtx);
	static mgw_rec_t r MG_PSRAM_BSS;
	r = s_rec;
	if (s->ssid) {
		/* first among the saved networks, alongside the others (remember_joined_wifi); hidden when the last
		 * scan didn't show it */
		(void)mgw_known_remember(&r, s->ssid, s->pass, vis < 0 ? -1 : !vis, s->auth);
	}
	/* the account's username and the v1 API URL aren't kept: nothing reads them */
	memset(r.username, 0, sizeof(r.username));
	memset(r.api_url, 0, sizeof(r.api_url));
	copy(r.api_url_v2, sizeof(r.api_url_v2), s->api_url_v2);
	copy(r.noise_host, sizeof(r.noise_host), s->noise_host);
	copy(r.preferred_vm, sizeof(r.preferred_vm), s->preferred_vm_id);
	/* the node id the committed set names: the device_id its tokens are refreshed with (one that doesn't fit is
	 * saved as none, never cut) */
	bool id_fits = !s->node_id || strlen(s->node_id) < sizeof(r.node_id);
	copy(r.node_id, sizeof(r.node_id), id_fits ? s->node_id : NULL);
	if (!id_fits) {
		BK_LOGW(TAG, "the setup's node id is longer than the record keeps: saved as none\r\n");
	}
	s_undo_seq = 0;
	int rc = mgw_store_save(&s_store, &r);
	if (rc == 0) {
		s_undo = s_rec;
		s_undo_seq = s_store.seq;
		s_rec = r;
		s_cand = 0;
	}
	int known = mgw_known_count(&s_rec);
	wipe(&r, sizeof(r));
	rtos_unlock_mutex(&s_mtx);
	BK_LOGI(TAG, "record %s (network %s, %d saved, endpoints %s)\r\n", rc ? "NOT stored" : "stored",
		s->ssid ? "first" : "kept", known, s->noise_host && s->noise_host[0] ? "yes" : "none");
	return rc;
}

static int save_rec(const mgw_rec_t *r);

/* Only the setup's own save: while it is still the newest copy, erase it (the copy before it is current again);
 * after another save (a join reordering the networks, the console), write the record it replaced. */
int mg_wifi_save_undo(void)
{
	if (!s_mtx) {
		return -1;
	}
	rtos_lock_mutex(&s_mtx);
	int rc = -1;
	if (s_undo_seq && s_store.seq == s_undo_seq) {
		rc = mgw_store_undo(&s_store);
		if (rc == 0) {
			mgw_store_t probe;
			(void)mgw_store_load(&probe, s_store.f, &s_rec);
			s_store = probe;
			s_cand = 0;
		}
	} else if (s_undo_seq) {
		rc = save_rec(&s_undo);
	}
	if (rc == 0) {
		s_undo_seq = 0;
		wipe(&s_undo, sizeof(s_undo));
	}
	rtos_unlock_mutex(&s_mtx);
	BK_LOGI(TAG, "record: the setup's save %s\r\n", rc ? "NOT taken back" : "taken back");
	return rc;
}

static int save_rec(const mgw_rec_t *r)
{
	int rc;
	if (!(r->flags & MGW_F_NETWORK) && !r->username[0] && !r->api_url[0] && !r->api_url_v2[0] && !r->noise_host[0] &&
	    !r->node_id[0] && !r->preferred_vm[0]) {
		rc = mgw_store_erase(&s_store);
	} else {
		rc = mgw_store_save(&s_store, r);
	}
	if (rc == 0) {
		s_rec = *r;
		s_cand = 0;
	}
	return rc;
}

int mg_wifi_set_network(const char *ssid, const char *pass)
{
	if (!s_started) {
		return -1;
	}
	if (!mgw_ssid_ok(ssid) || !mgw_pass_ok(pass ? pass : "")) {
		return -2;
	}
	int vis = seen(ssid);
	rtos_lock_mutex(&s_mtx);
	static mgw_rec_t r MG_PSRAM_BSS;
	r = s_rec;
	(void)mgw_known_remember(&r, ssid, pass ? pass : "", vis < 0 ? -1 : !vis, MGW_AUTH_UNKNOWN);
	int rc = save_rec(&r);
	wipe(&r, sizeof(r));
	rtos_unlock_mutex(&s_mtx);
	if (rc == 0) {
		stored_changed();
	}
	return rc;
}

int mg_wifi_forget(void)
{
	if (!s_mtx) {
		return -1;
	}
	rtos_lock_mutex(&s_mtx);
	static mgw_rec_t r MG_PSRAM_BSS;
	r = s_rec;
	mgw_known_forget_all(&r);
	int rc = save_rec(&r);
	wipe(&r, sizeof(r));
	rtos_unlock_mutex(&s_mtx);
	if (rc == 0 && s_started) {
		stored_changed();
	}
	return rc;
}

int mg_wifi_forget_network(const char *ssid)
{
	if (!s_mtx) {
		return -1;
	}
	rtos_lock_mutex(&s_mtx);
	static mgw_rec_t r MG_PSRAM_BSS;
	r = s_rec;
	bool was_first = mgw_known_find(&r, ssid) == 0;
	int rc = mgw_known_forget(&r, ssid) ? save_rec(&r) : 1;
	wipe(&r, sizeof(r));
	rtos_unlock_mutex(&s_mtx);
	if (rc == 0 && s_started && (was_first || !strcmp(s_radio.ssid, ssid))) {
		stored_changed();   /* the network it was on (or would join first) is gone */
	} else if (rc == 0 && s_started) {
		set_state(s_st.state);   /* the count */
	}
	return rc;
}

int mg_wifi_known_count(void)
{
	if (!s_mtx) {
		return -1;
	}
	rtos_lock_mutex(&s_mtx);
	int n = mgw_known_count(&s_rec);
	rtos_unlock_mutex(&s_mtx);
	return n;
}

int mg_wifi_known(char (*names)[MGW_SSID_MAX + 1], bool *hidden, int max)
{
	int n = 0;
	if (!s_mtx) {
		return 0;
	}
	rtos_lock_mutex(&s_mtx);
	mgw_net_t net;
	for (int i = 0; i < max && mgw_known_get(&s_rec, i, &net); i++, n++) {
		copy(names[i], MGW_SSID_MAX + 1, net.ssid);
		if (hidden) {
			hidden[i] = net.hidden;
		}
	}
	wipe(&net, sizeof(net));
	rtos_unlock_mutex(&s_mtx);
	return n;
}

int mg_wifi_forget_endpoints(void)
{
	if (!s_mtx) {
		return -1;
	}
	rtos_lock_mutex(&s_mtx);
	static mgw_rec_t r MG_PSRAM_BSS;
	r = s_rec;
	int rc = 0;
	if (r.username[0] || r.api_url[0] || r.api_url_v2[0] || r.noise_host[0] || r.node_id[0] || r.preferred_vm[0]) {
		memset(r.username, 0, sizeof(r.username));
		memset(r.api_url, 0, sizeof(r.api_url));
		memset(r.api_url_v2, 0, sizeof(r.api_url_v2));
		memset(r.noise_host, 0, sizeof(r.noise_host));
		memset(r.node_id, 0, sizeof(r.node_id));
		memset(r.preferred_vm, 0, sizeof(r.preferred_vm));
		rc = save_rec(&r);
	}
	wipe(&r, sizeof(r));
	s_st.endpoints = false;
	rtos_unlock_mutex(&s_mtx);
	return rc;
}

/* ---- Link setup ---- */

int mg_wifi_setup_join(uint8_t token, const char *ssid, const char *pass, int auth)
{
	if (!s_started || !mgw_ssid_ok(ssid) || !mgw_pass_ok(pass) || !mgw_auth_fits(auth, pass)) {
		return -1;
	}
	rtos_lock_mutex(&s_mtx);
	copy(s_req_net.ssid, sizeof(s_req_net.ssid), ssid);
	copy(s_req_net.pass, sizeof(s_req_net.pass), pass);
	s_req_net.auth = auth;
	s_req_token = token;
	s_req = REQ_JOIN;
	rtos_unlock_mutex(&s_mtx);
	(void)post(M_WAKE, 0, 0);   /* else the task takes it within a second */
	return 0;
}

void mg_wifi_setup_end(bool adopt)
{
	if (!s_started) {
		return;
	}
	rtos_lock_mutex(&s_mtx);
	wipe(&s_req_net, sizeof(s_req_net));
	s_req_adopt = adopt;
	s_req = REQ_END;
	rtos_unlock_mutex(&s_mtx);
	(void)post(M_WAKE, 0, 0);
}

int mg_wifi_scan(int token)
{
	if (!s_started) {
		return -1;
	}
	return post(M_SCAN, token, 0) ? 0 : -1;
}

/* ---- start ---- */

int mg_wifi_load(const mg_wifi_ops_t *ops)
{
	beken_mutex_t m = NULL;
	if (s_mtx) {
		return 0;
	}
	/* Unreadable isn't empty or older: a copy that couldn't be read may hold the newest record, which a save numbered
	 * from the other copy would overwrite. Not loaded then, and the next call reads again. */
	int rc = mgw_store_load(&s_store, &ops->flash, &s_rec);
	if (rc < 0 || s_store.partial) {
		wipe(&s_rec, sizeof(s_rec));
		BK_LOGE(TAG, "record: unreadable (not loaded)\r\n");
		return -2;
	}
	if (rtos_init_mutex(&m) != BK_OK) {
		BK_LOGE(TAG, "no memory\r\n");
		return -1;
	}
	s_ops = ops;
	BK_LOGI(TAG, "record: %s, %d saved network%s%s\r\n", rc == 0 ? "found" : "none", mgw_known_count(&s_rec),
		mgw_known_count(&s_rec) == 1 ? "" : "s", s_rec.noise_host[0] ? ", Muse endpoints" : "");
	__atomic_store_n(&s_mtx, m, __ATOMIC_RELEASE);   /* the record's calls work from here */
	return 0;
}

int mg_wifi_start(const mg_wifi_ops_t *ops)
{
	if (s_started) {
		return 0;
	}
	if (mg_wifi_load(ops) != 0 || rtos_init_queue(&s_q, "mg_wifi", sizeof(msg_t), QUEUE_LEN) != BK_OK ||
	    mg_wifi_muse_init() != 0) {
		BK_LOGE(TAG, "no memory\r\n");
		return -1;
	}
	bk_wifi_sta_get_mac(s_mac);
	BK_LOG_ON_ERR(bk_event_register_cb(EVENT_MOD_WIFI, EVENT_ID_ALL, on_wifi_event, NULL));
	BK_LOG_ON_ERR(bk_event_register_cb(EVENT_MOD_NETIF, EVENT_ID_ALL, on_netif_event, NULL));
	s_st.state = MG_WIFI_NO_NETWORK;
	s_started = true;
	if (mg_wifi_link_start() != 0) {
		BK_LOGE(TAG, "the VM session task didn't start\r\n");
	}
	if (rtos_create_thread(&s_task, BEKEN_APPLICATION_PRIORITY, "mg_wifi", task, TASK_STACK, NULL) != BK_OK) {
		BK_LOGE(TAG, "no memory for the task\r\n");
		s_started = false;
		return -2;
	}
	return 0;
}
