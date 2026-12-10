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
 * Muse Link setup v5 through the shared core (xplat/mg_link_setup), with its
 * Wi-Fi step: Wi-Fi is "optional" (none in SAFE), so the app may hand over a
 * network with the tokens or skip it. The set lives in the core's two-slot
 * flash store, the network and the Muse endpoints in the Wi-Fi record
 * (components/mg_wifi), both stored in the same commit, which a journal makes
 * whole across a reset (ls_commit). Every core call holds
 * mg_lock (the core asks for one at a time): GATT writes and polls on the mg
 * worker, the keys' presses and the S1 hold's reset on the key task, mg.clear on the
 * console's, a revoked refresh token on the Muse request's, the Wi-Fi task's
 * results through mg_bk_setup_wifi_result() and mg_bk_setup_wifi_scan_result().
 */
#include <stddef.h>
#include <stdio.h>
#include <string.h>

#include <components/log.h>
#include <os/os.h>

#include "mg_link_setup.h"
#include "mgls_crypto.h"
#include "mg_wifi.h"
#include "mg_wifi_core.h"
#include "mgls_store.h"

#if !MGLS_ENABLE_WIFI
#error "components/mg_setup builds the core with MGLS_ENABLE_WIFI=1"
#endif

#include "mg_bk.h"
#include "mg_bk_priv.h"

#define TAG "mg.setup"

static mgls_t s_ls;
static mglss_t s_store;
static mglss_flash_t s_flash;
static mgls_config_t s_cfg;
static uint8_t s_bd[6];
static bool s_ws_lent;
/* The workspace (about 4.4 KB) lives for good, in PSRAM: the SRAM heap is what Wi-Fi sends from. */
static uint32_t s_ws[(sizeof(mgls_workspace_t) + 3) / 4] __attribute__((section(".psram.bss")));
static bool s_prompt;
/* The running session's prompt was confirmed (a press on the gadget, MGLS_EV_CONFIRMED): from then on its phone may
 * hold a new pair and have revoked the old one (it mints one only with pairing_confirmed's sdk_token). Under mg_lock. */
static bool s_confirmed;
/* The Wi-Fi step's operations: the core's token for each, and the Wi-Fi task's own small one (a new operation
 * makes any late result for the old one miss). A scan's list waits here while the core's TX buffer is busy
 * (mgls_wifi_scan_result() said MGLS_AGAIN). */
static uint32_t s_join_core, s_scan_core;
static uint8_t s_join_tok, s_scan_tok, s_next_tok;
static mgw_ap_t s_scan_aps[24];
static int s_scan_n;
static bool s_scan_pending;
/* The setup the gadget holds (mg_bk_setup_owner_gen, the Wi-Fi VM session's binding): bumped under mg_lock by a
 * setup commit that stored its set (or may have) and by every clear or unpair; a token refresh leaves it. */
static uint32_t s_owner_gen;
/* The set the store holds proves nothing (no token proof, no tokens for the Wi-Fi session or its refresh): a clear or
 * unpair whose erase left it standing, until an erase or a new setup's commit gets through, and a commit whose set
 * and Wi-Fi record may not agree, until a boot settles its journal (a boot that can't keeps it). Under mg_lock. */
static bool s_quarantine;
/* A setup commit's journal isn't settled (mg_bk_setup_journal_open): the boot's recovery couldn't (Wi-Fi then stays
 * off), or a commit left it for the next boot. No setup commits until a boot settles it. */
static bool s_journal_open;

static void owner_changed(void)
{
	__atomic_fetch_add(&s_owner_gen, 1, __ATOMIC_ACQ_REL);
	mg_wifi_owner_changed();   /* a tunnel batch being handed over finishes first; none of the former owner's after */
}

/* The set the store holds proves nothing from now on, and the connected central's proof and device session end. */
static void quarantine(void)
{
	owner_changed();
	s_quarantine = true;
	mg_proto_proof_reset(mg_proto_get());
}

static uint8_t next_tok(void)
{
	if (++s_next_tok == 0) {
		s_next_tok = 1;
	}
	return s_next_tok;
}

static int fl_erase(void *ctx, uint32_t addr, uint32_t len)
{
	(void)ctx;
	return mg_bk_flash_erase(addr, len);
}

static int fl_write(void *ctx, uint32_t addr, const void *data, uint32_t len)
{
	(void)ctx;
	return mg_bk_flash_write(addr, data, len);
}

static int fl_read(void *ctx, uint32_t addr, void *data, uint32_t len)
{
	(void)ctx;
	return mg_bk_flash_read(addr, data, len);
}

static void *ls_borrow(void *ctx, size_t need)
{
	(void)ctx;
	if (need > sizeof(s_ws) || s_ws_lent) {
		return NULL;
	}
	s_ws_lent = true;
	return s_ws;
}

static void ls_release(void *ctx, void *ws)
{
	(void)ctx;
	(void)ws;
	s_ws_lent = false;
}

static int ls_notify(void *ctx, const uint8_t *data, size_t len)
{
	(void)ctx;
	return mg_bk_ble_setup_notify(data, len);
}

static void ls_disconnect(void *ctx)
{
	(void)ctx;
	mg_bk_ble_disconnect();
}

static int ls_random(void *ctx, uint8_t *out, size_t len)
{
	(void)ctx;
	return mg_bk_random(out, len) ? 0 : -1;
}

static int mgw_auth(uint8_t a)
{
	switch (a) {
	case MGLS_WIFI_AUTH_OPEN:
		return MGW_AUTH_OPEN;
	case MGLS_WIFI_AUTH_OWE:
		return MGW_AUTH_OWE;
	case MGLS_WIFI_AUTH_PSK:
		return MGW_AUTH_PSK;
	case MGLS_WIFI_AUTH_SAE:
		return MGW_AUTH_SAE;
	default:
		return MGW_AUTH_UNKNOWN;
	}
}

/* ---- the commit's journal ----
 * A setup commit writes two records: the Wi-Fi record (usr_config 7-8), then the token set. Before the first, the
 * Wi-Fi record's two sectors are copied to 11-12 and a header naming the new set (a hash of its K) goes to 13; once
 * both records are known to agree, the header is erased, and only once it reads back gone the copies. A boot that
 * finds the header beside a set that isn't the new one (a reset between the two writes, or a commit that failed
 * and whose undo didn't, or whose outcome couldn't be read) copies 11-12 back over 7-8 before Wi-Fi starts, so the
 * old set keeps its own network and endpoints and a new set never runs with the old ones. A boot that can't settle
 * it keeps Wi-Fi off. A journal left open is never written over: no setup commits until a boot settles it, and what
 * the Wi-Fi record takes meanwhile (a forgotten network, a reordering after a join) the boot's copy-back undoes. */
#define J_COPY 11
#define J_HEAD 13
#define J_SECTOR 4096u
#define J_MAGIC 0x314A474Du   /* "MGJ1" */

typedef struct {
	uint32_t magic;
	uint8_t khash[8];   /* the first bytes of SHA-256(K) of the set the commit stores */
	uint32_t crc;
} jhead_t;

static void k_hash(const uint8_t *k, uint8_t out[8])
{
	uint8_t h[MGLSC_HASH_LEN];
	mglsc_sha256(k, 32, h);
	memcpy(out, h, 8);
	mglsc_wipe(h, sizeof(h));
}

/* usr_config sector from over sector to, read back. 0, or < 0. */
static int sector_copy(int from, int to)
{
	uint8_t a[256], b[256];
	uint32_t src = mg_bk_store_setup_slot(from), dst = mg_bk_store_setup_slot(to);
	int rc = mg_bk_flash_erase(dst, J_SECTOR);
	for (uint32_t off = 0; rc == 0 && off < J_SECTOR; off += sizeof(a)) {
		bool blank = true;
		if (mg_bk_flash_read(src + off, a, sizeof(a))) {
			rc = -1;
			break;
		}
		for (size_t i = 0; i < sizeof(a) && blank; i++) {
			blank = a[i] == 0xFF;
		}
		if (!blank && (mg_bk_flash_write(dst + off, a, sizeof(a)) || mg_bk_flash_read(dst + off, b, sizeof(b)) ||
			       memcmp(a, b, sizeof(a)))) {
			rc = -2;
		}
	}
	mglsc_wipe(a, sizeof(a));
	mglsc_wipe(b, sizeof(b));
	return rc;
}

/* The header in sector 13: 1 a valid one (a commit that may not have finished), 0 none, < 0 unreadable. */
static int journal_head(jhead_t *h)
{
	if (mg_bk_flash_read(mg_bk_store_setup_slot(J_HEAD), h, sizeof(*h))) {
		return -1;
	}
	return h->magic == J_MAGIC && h->crc == mg_bk_crc32(h, offsetof(jhead_t, crc));
}

/* The header first, read back gone, then the copies (they hold the saved networks' passwords and mean nothing
 * without it). A header that stays keeps them for the next boot. 0, or < 0. */
static int journal_end(void)
{
	jhead_t h;
	if (mg_bk_flash_erase(mg_bk_store_setup_slot(J_HEAD), J_SECTOR) || journal_head(&h) != 0) {
		BK_LOGE(TAG, "the setup commit's journal didn't close: its copies stay for the next boot\r\n");
		return -1;
	}
	(void)mg_bk_flash_erase(mg_bk_store_setup_slot(J_COPY), 2 * J_SECTOR);
	return 0;
}

/* The Wi-Fi record's sectors still read as the journal's copies of them: nothing was written over them. */
static bool wifi_as_copied(void)
{
	uint8_t a[256], b[256];
	bool same = true;
	for (int i = 0; i < 2 && same; i++) {
		uint32_t w = mg_bk_store_setup_slot(MG_BK_WIFI_SECTOR + i), c = mg_bk_store_setup_slot(J_COPY + i);
		for (uint32_t off = 0; same && off < J_SECTOR; off += sizeof(a)) {
			same = !mg_bk_flash_read(w + off, a, sizeof(a)) && !mg_bk_flash_read(c + off, b, sizeof(b)) &&
			       !memcmp(a, b, sizeof(a));
		}
	}
	mglsc_wipe(a, sizeof(a));
	mglsc_wipe(b, sizeof(b));
	return same;
}

static int journal_begin(const uint8_t *k)
{
	jhead_t h = {.magic = J_MAGIC}, back;
	uint32_t a = mg_bk_store_setup_slot(J_HEAD);
	if (s_journal_open || journal_head(&back) != 0) {
		return -1;   /* an earlier commit's journal: its copies are the only ones of the record it keeps */
	}
	k_hash(k, h.khash);
	h.crc = mg_bk_crc32(&h, offsetof(jhead_t, crc));
	if (mg_bk_flash_erase(a, J_SECTOR) || sector_copy(MG_BK_WIFI_SECTOR, J_COPY) ||
	    sector_copy(MG_BK_WIFI_SECTOR + 1, J_COPY + 1) || mg_bk_flash_write(a, &h, sizeof(h)) ||
	    mg_bk_flash_read(a, &back, sizeof(back)) || memcmp(&h, &back, sizeof(h))) {
		(void)journal_end();
		return -1;
	}
	return 0;
}

/* Whether the flash holds the set whose K hashes to kh, as the next boot will find it: the store loads again from both
 * slots (the newest valid one wins and what else they hold goes, as at a boot), never trusting the slot it had in RAM.
 * 1 it does, 0 another set or none, < 0 it can't be read. */
static int holds_set(const uint8_t kh[8])
{
	uint8_t k[32], h[8];
	(void)mglss_load(&s_store, &s_flash);
	int kr = mglss_get_k(&s_store, k);
	if (kr < 0) {
		return -1;
	}
	if (kr > 0) {
		return 0;   /* no set */
	}
	k_hash(k, h);
	mglsc_wipe(k, sizeof(k));
	return !memcmp(h, kh, sizeof(h));
}

/* ---- whose data the card and the settings hold ----
 * A record names the set the owner's files on the card belong to (usr_config sector 14), and the settings record
 * carries the set its settings belong to (mg_bk_store.c, written with them): a hash of its K, or no one, or a reset
 * (the S1 reset's and the app's clear's, recorded before the set goes: it matches no set and no one). owner_sync()
 * compares both with the set that stands, at boot and after every change of the set (a setup, the first one included,
 * a re-setup, an unpair, a reset, the app's clear), as the ESP32 wipes the owner's data at every owner change:
 * settings of another owner go back to their defaults at once, recorded as the set's; a card of another owner is the
 * storage component's to format before anyone uses it, which asks first whether the wipe is still due
 * (mg_bk_setup_card_due) and records the owner once it has formatted (mg_bk_setup_card_formatted).
 *
 * The timing is the ESP32's (#674's sweep before auth_ok): a commit's new owner is known from the commit itself, so
 * its settings are reset and the storage holds the card before ls_commit returns, before the core sends auth_ok, and
 * whatever the new owner's phone writes from then on stays: a settings write is stored with its owner, and nobody
 * writes the card until its check is done. No later run wipes them: their owner is the set that stands. A first
 * setup wipes only at its commit, so one that fails keeps what was set by hand.
 *
 * Every change of the set tells the storage first, before anything here can fail, and the storage settles a check
 * only for the set's generation it read (ait_sd.c), so nobody uses a former owner's card whatever happens next. It
 * decides from what stands, so a restart anywhere just runs it again; a blank record, or one holding anything but a
 * whole record, names no one, so whatever it held goes. While the set or the record can't be read nothing more is
 * decided or written: the storage holds the card meanwhile, and owner_sync runs again every OWNER_RETRY_MS
 * (mg_bk_setup_poll), the set loaded again when the boot couldn't read it, until it decides. */
#define O_SECTOR 14
#define O_MAGIC 0x324F474Du   /* "MGO2" */
#define OWNER_RETRY_MS 1000

typedef mg_owner_t owner_t;
enum { O_UNKNOWN = MG_OWNER_UNKNOWN, O_NONE = MG_OWNER_NONE, O_SET = MG_OWNER_SET, O_RESET = MG_OWNER_RESET };

typedef struct {
	uint32_t magic;
	owner_t card;
	uint8_t pad[3];
	uint32_t crc;
} orec_t;

int aitoy_storage_forget_owner(void);   /* aitoy_storage.h */

/* owner_sync couldn't decide (the set or the record can't be read): tried again from mg_bk_setup_poll (mg_lock). */
static bool s_owner_pending;
static uint32_t s_owner_retry_ms;

static void owner_of(const uint8_t *k, owner_t *o)
{
	memset(o, 0, sizeof(*o));
	o->kind = O_SET;
	k_hash(k, o->khash);
}

/* The set that stands: false when it can't be read. */
static bool owner_now(owner_t *o)
{
	uint8_t k[32];
	int kr = mglss_get_k(&s_store, k);
	memset(o, 0, sizeof(*o));
	o->kind = O_NONE;
	if (kr < 0) {
		return false;
	}
	if (kr == 0) {
		owner_of(k, o);
		mglsc_wipe(k, sizeof(k));
	}
	return true;
}

static bool same_owner(const owner_t *a, const owner_t *b)
{
	return (a->kind == O_NONE || a->kind == O_SET) && a->kind == b->kind &&
	       (a->kind == O_NONE || !memcmp(a->khash, b->khash, 8));
}

/* The record: 0 (a blank one, or one that isn't whole, names no one: O_UNKNOWN), or < 0 when it can't be read
 * (nothing known: never taken as no one). */
static int orec_read(orec_t *r)
{
	if (mg_bk_flash_read(mg_bk_store_setup_slot(O_SECTOR), r, sizeof(*r))) {
		return -1;
	}
	if (r->magic != O_MAGIC || r->crc != mg_bk_crc32(r, offsetof(orec_t, crc))) {
		memset(r, 0, sizeof(*r));
		r->card.kind = O_UNKNOWN;
	}
	return 0;
}

/* Erased, written, read back. 0, or < 0. */
static int orec_write(orec_t *r)
{
	orec_t back;
	uint32_t a = mg_bk_store_setup_slot(O_SECTOR);
	r->magic = O_MAGIC;
	r->crc = mg_bk_crc32(r, offsetof(orec_t, crc));
	if (mg_bk_flash_erase(a, J_SECTOR) || mg_bk_flash_write(a, r, sizeof(*r)) || orec_read(&back) != 0) {
		return -1;
	}
	return memcmp(&back, r, sizeof(back)) ? -1 : 0;
}

/* Under mg_lock: settings of another owner than now go back to their defaults, recorded as now's (stored and live).
 * A write that doesn't take leaves the RAM now's, so this boot doesn't reset them again and the new owner's next
 * write stores them with their owner; a boot before that loads the former owner's copy and resets it. Settings a copy
 * of which couldn't be read are read again first; still unknown, nothing is decided, reset or written: false (held,
 * owner_sync tries again). */
static bool settings_follow(const owner_t *now)
{
	owner_t was;
	mg_bk_store_owner(&was);
	if (was.kind == MG_OWNER_UNREADABLE) {
		if (mg_bk_store_reload() != 0) {
			return false;
		}
		mg_bk_ble_forget_owner();   /* the live copies follow what was read */
		mg_bk_store_owner(&was);
	}
	if (same_owner(&was, now)) {
		return true;
	}
	int rc = mg_bk_store_forget_owner(now);   /* the speaker level, the clock, the protocol settings, vibration */
	mg_bk_ble_forget_owner();
	if (rc != 0) {
		BK_LOGE(TAG, "the settings' defaults weren't stored: the new owner's next write stores them, else the next "
			     "boot resets them again\r\n");
	}
	return true;
}

/* Under mg_lock: the owner's settings follow the set that stands, and a card of another owner is the storage's to
 * format. changed: the set may have just changed (a commit, a reset, an unpair, the app's clear): the storage is told
 * first, whatever an earlier spell left pending. Undecided (the set or the record can't be read): the storage holds
 * the card, tried again. */
static void owner_sync(bool changed)
{
	owner_t now;
	orec_t r;
	int told = changed ? aitoy_storage_forget_owner() : 1;   /* it holds the card until its own check */
	bool known = owner_now(&now);
	bool settled = known && settings_follow(&now);
	if (!settled || orec_read(&r) != 0) {
		if (!s_owner_pending) {
			BK_LOGW(TAG, "whose set, settings or card it is can't be read: the card stays unused, tried again\r\n");
			if (!changed) {
				(void)aitoy_storage_forget_owner();   /* nobody uses the card until it's decided (card_due -1) */
			}
		}
		s_owner_pending = true;
		return;
	}
	s_owner_pending = false;
	if (!same_owner(&r.card, &now) && (changed ? told : aitoy_storage_forget_owner()) != 0) {
		BK_LOGW(TAG, "the card's files go once the storage starts\r\n");
	}
}

/* A refused reset's settings owner put back (the RAM owner always; on flash once it reads back). */
static void settings_put_back(const owner_t *was)
{
	if (mg_bk_store_mark_owner(was) != 0) {
		BK_LOGE(TAG, "the settings' reset stays recorded: reset at the next boot unless written first\r\n");
	}
}

/* A refused reset's card record put back once (the record as it was, when it could be read); one that can't be keeps
 * the reset recorded (fail-closed): its files go at the next check, logged. */
static void card_put_back(const orec_t *was, bool had)
{
	orec_t r = *was;
	if (!had || orec_write(&r) != 0) {
		BK_LOGE(TAG, "the card's reset stays recorded: its files go at the next check\r\n");
	}
}

/* Before the S1 reset or the app's clear erases the set: a reset recorded as both owners (the settings' and the
 * card's), so the card and the settings go after it whether or not a set stands (owner_sync), a restart included.
 * Under mg_lock. 0, or < 0: a mark that didn't take, both owners put back (settings_put_back, card_put_back; the
 * refusal while the settings are unknown comes first, in before_erase). *was, *had: the card record as it was, when
 * it could be read; *settings_was: the settings' owner as it was. */
static int owner_reset_mark(orec_t *was, bool *had, owner_t *settings_was)
{
	const owner_t reset = {.kind = O_RESET};
	orec_t r;
	mg_bk_store_owner(settings_was);
	if (mg_bk_store_mark_owner(&reset) != 0) {
		settings_put_back(settings_was);
		return -1;
	}
	*had = orec_read(was) == 0;
	r = *had ? *was : (orec_t){0};
	r.card = reset;
	if (orec_write(&r) != 0) {
		card_put_back(was, *had);   /* a write that failed after its erase, or whose read-back did, left it changed */
		settings_put_back(settings_was);
		return -1;
	}
	return 0;
}

int mg_bk_setup_card_due(void)
{
	owner_t now;
	orec_t r;
	mg_lock();
	bool known = owner_now(&now) && orec_read(&r) == 0;
	mg_unlock();
	return !known ? -1 : !same_owner(&r.card, &now);
}

int mg_bk_setup_card_formatted(void)
{
	owner_t now;
	orec_t r;
	mg_lock();
	int rc = -1;
	if (owner_now(&now) && orec_read(&r) == 0) {
		r.card = now;   /* nobody used the card since the wipe was due: it's this owner's, empty */
		rc = orec_write(&r);
	}
	mg_unlock();
	return rc;
}

/* At boot, before Wi-Fi starts and before any central can prove: a commit the journal says didn't finish. One this
 * boot can't settle leaves the set proving nothing (its records may not agree), as the failed commit did. */
static void journal_recover(void)
{
	jhead_t h;
	int jr = journal_head(&h);
	if (jr == 0) {
		return;   /* none (a torn header came before the Wi-Fi record was touched) */
	}
	int stored = jr < 0 ? -1 : holds_set(h.khash);
	if (stored < 0) {
		s_journal_open = s_quarantine = true;
		BK_LOGW(TAG, "an unfinished setup commit: %s can't be read, so it waits for the next boot\r\n",
			jr < 0 ? "its journal" : "the set");
		return;
	}
	if (!stored && (sector_copy(J_COPY, MG_BK_WIFI_SECTOR) || sector_copy(J_COPY + 1, MG_BK_WIFI_SECTOR + 1))) {
		s_journal_open = s_quarantine = true;
		BK_LOGE(TAG, "an unfinished setup commit: the Wi-Fi record didn't go back (again at the next boot)\r\n");
		return;
	}
	(void)journal_end();
	BK_LOGW(TAG, "an unfinished setup commit: %s\r\n",
		stored ? "the new set and its Wi-Fi record were both stored" : "the Wi-Fi record went back with the old set");
}

bool mg_bk_setup_journal_open(void)
{
	return s_journal_open;
}

/* The Wi-Fi record first (the setup's network, or the saved ones kept, and the endpoints), then the token set, under
 * the journal. Then what the flash holds decides, never a return code alone: the new set stored (or one whose failed
 * commit still left it standing) keeps its record; the old set gets its record back; a set that can't be read keeps
 * the journal, which the next boot settles. The journal closes only once both records agree; until then no other
 * commit runs, and while the set and the record in use may not agree the set proves nothing. */
static int ls_commit(void *ctx, const mgls_credentials_t *cred)
{
	(void)ctx;
	bool net = !(cred->flags & MGLS_CRED_WIFI_SKIPPED) && cred->ssid;
	if (s_journal_open) {
		BK_LOGE(TAG, "commit refused: an earlier commit's Wi-Fi record isn't settled (a restart settles it)\r\n");
		return -5;
	}
	if (!mg_bk_wifi_record()) {
		mg_bk_wifi_load();   /* one that didn't load at boot: never a set without its record */
	}
	if (!mg_bk_wifi_record()) {
		BK_LOGE(TAG, "commit refused: the Wi-Fi record didn't load\r\n");
		return -5;
	}
	char node[MGLS_ID_MAX + 1];
	mg_wifi_save_t w = {
		.node_id = mgls_stored_node_id(&s_cfg, cred->flags, node) > 0 ? node : NULL,   /* the id this set names */
		.ssid = net ? cred->ssid : NULL,
		.pass = net ? cred->password : NULL,
		.auth = net ? mgw_auth(cred->auth) : MGW_AUTH_UNKNOWN,
		.username = cred->username,
		.api_url = cred->api_url,
		.api_url_v2 = cred->api_url_v2,
		.noise_host = cred->noise_host,
		.preferred_vm_id = cred->preferred_vm_id,   /* the VM the app was on during setup (NULL: none) */
	};
	bool journal = journal_begin(cred->k) == 0, settled = true, mixed = false;
	int wrc = journal ? mg_wifi_save(&w) : -4;
	int rc = wrc ? wrc : mglss_commit(&s_store, cred);
	if (rc && !wrc) {
		uint8_t kh[8];
		k_hash(cred->k, kh);
		int held = holds_set(kh);
		if (held > 0) {
			BK_LOGW(TAG, "commit: the store's take-back failed: the new set stands\r\n");
			rc = 0;
		} else if (held < 0) {
			settled = false;
			mixed = true;   /* whose set it is isn't known */
		} else {
			settled = mg_wifi_save_undo() == 0;
			mixed = !settled;   /* the old set with the new record */
		}
	} else if (wrc && journal) {
		/* a failed save leaves the record in use as it was, but may have written: the next boot puts the copies back */
		settled = wifi_as_copied();
	}
	if (!rc) {
		owner_changed();
		s_quarantine = false;
		owner_t nw;
		owner_of(cred->k, &nw);
		/* the new owner's, known from the commit itself: before auth_ok, never after it (settings that can't be read
		 * are held: owner_sync below keeps trying) */
		(void)settings_follow(&nw);
	}
	if (journal && settled) {
		settled = journal_end() == 0;
	}
	if (journal && !settled) {
		s_journal_open = true;
	}
	if (mixed) {
		quarantine();
	}
	owner_sync(true);   /* a set that stands now, the first one too, owns the settings and the card */
	BK_LOGI(TAG, "commit: %s (access %u B, refresh %u B, %s)%s\r\n", rc ? "FAILED" : "ok", (unsigned)cred->access_len,
		(unsigned)cred->refresh_len, net ? "with Wi-Fi" : "Wi-Fi skipped",
		!journal || settled ? "" : ": the next boot settles the Wi-Fi record");
	if (!rc && net) {
		mg_wifi_setup_end(true);
	}
	return rc;
}

static int ls_wifi_join(void *ctx, uint32_t token, const mgls_credentials_t *req)
{
	(void)ctx;
	s_join_core = token;
	s_join_tok = next_tok();
	return mg_wifi_setup_join(s_join_tok, req->ssid, req->password, mgw_auth(req->auth));
}

static int ls_wifi_scan(void *ctx, uint32_t token)
{
	(void)ctx;
	s_scan_core = token;
	s_scan_tok = next_tok();
	s_scan_pending = false;
	return mg_wifi_scan(s_scan_tok);
}

/* A Link setup join's outcome (the Wi-Fi task). Joined is enough: the gadget doesn't check its tokens with Muse
 * before auth_ok; its Muse session starts once the set is stored. */
void mg_bk_setup_wifi_result(uint8_t token, int result)
{
	mg_lock();
	if (token != s_join_tok) {
		mg_unlock();
		return;   /* an earlier join's */
	}
	uint32_t t = s_join_core;
	switch (result) {
	case MG_WIFI_SETUP_JOINED:
		mgls_wifi_progress(&s_ls, t, MGLS_WIFI_CONNECTED);
		mgls_wifi_progress(&s_ls, t, MGLS_WIFI_READY);
		break;
	case MG_WIFI_SETUP_NOT_FOUND:
		mgls_wifi_failed(&s_ls, t, MGLS_WIFI_NOT_FOUND);
		break;
	case MG_WIFI_SETUP_WRONG_PASSWORD:
		mgls_wifi_failed(&s_ls, t, MGLS_WIFI_WRONG_PASSWORD);
		break;
	case MG_WIFI_SETUP_NO_IP:
		mgls_wifi_failed(&s_ls, t, MGLS_WIFI_NO_IP);
		break;
	case MG_WIFI_SETUP_TIMEOUT:
		mgls_wifi_failed(&s_ls, t, MGLS_WIFI_TIMEOUT);
		break;
	case MG_WIFI_SETUP_UNSUPPORTED_SECURITY:
		mgls_wifi_failed(&s_ls, t, MGLS_WIFI_UNSUPPORTED_SECURITY);
		break;
	default:
		mgls_wifi_failed(&s_ls, t, MGLS_WIFI_REASON_NONE);
		break;
	}
	mg_unlock();
	mg_ble_kick();
}

static void scan_flush(void)
{
	mgls_wifi_ap_t aps[sizeof(s_scan_aps) / sizeof(s_scan_aps[0])];
	if (!s_scan_pending) {
		return;
	}
	for (int i = 0; i < s_scan_n; i++) {
		aps[i] = (mgls_wifi_ap_t){
			.ssid = s_scan_aps[i].ssid,
			.ssid_len = (uint8_t)strlen(s_scan_aps[i].ssid),
			.rssi = s_scan_aps[i].rssi,
			.secure = s_scan_aps[i].secure,
		};
	}
	if (mgls_wifi_scan_result(&s_ls, s_scan_core, aps, (size_t)s_scan_n) != MGLS_AGAIN) {
		s_scan_pending = false;
	}
}

/* A Link setup scan's list, strongest first (the Wi-Fi task): the core writes the networks array that fits, now
 * or from the next polls while a notification is still going out. */
void mg_bk_setup_wifi_scan_result(uint8_t token, const mgw_ap_t *aps, int n)
{
	mg_lock();
	if (token == s_scan_tok) {
		s_scan_n = aps && n > 0 ? n : 0;
		if (s_scan_n > (int)(sizeof(s_scan_aps) / sizeof(s_scan_aps[0]))) {
			s_scan_n = (int)(sizeof(s_scan_aps) / sizeof(s_scan_aps[0]));
		}
		if (s_scan_n) {
			memcpy(s_scan_aps, aps, (size_t)s_scan_n * sizeof(s_scan_aps[0]));
		}
		s_scan_pending = true;
		scan_flush();
	}
	mg_unlock();
	mg_ble_kick();
}

/* The prompt is up (MGLS_EV_CONFIRM_ARMED) or over; the eyes follow. Under mg_lock. */
static void prompt_set(bool on)
{
	s_prompt = on;
	mg_bk_ui_prompt(on);
}

/* A new re-setup prompt at most every MGLS_RESETUP_PROMPT_MS after one was dismissed on this connection. */
static bool ls_may_prompt(void *ctx, uint32_t since_ms)
{
	(void)ctx;
	return since_ms >= MGLS_RESETUP_PROMPT_MS;
}

/* A commit's journal left open ends before the set goes: there'll be no set for its copies of the Wi-Fi record to agree
 * with, and a boot would put them back over the record in use (the S1 reset's and the app's clear's forgotten
 * networks, an unpair's kept ones). Its header read back gone, then the copies. 0, or < 0: it stays, and so must the
 * set. */
static int journal_close(void)
{
	jhead_t h;
	if (s_journal_open || journal_head(&h) != 0) {
		if (journal_end() != 0) {
			return -1;
		}
		s_journal_open = false;
	}
	return 0;
}

/* Every saved network goes (the S1 reset, the app's clear); a record that didn't load is erased in place. 0, or < 0. */
static int forget_networks(void)
{
	if (mg_bk_wifi_record()) {
		return mg_wifi_forget() ? -1 : 0;
	}
	return mg_bk_flash_erase(mg_bk_store_setup_slot(MG_BK_WIFI_SECTOR), 2 * J_SECTOR) ? -1 : 0;
}

/* Before a reset or an unpair erases the set: the journal closed; with forget_wifi (the S1 reset and the app's clear,
 * as the ESP32's reset and token proof clear; an unpair keeps the networks) the reset recorded as the card's and the
 * settings' owner, then every saved network gone. The owner's files and settings follow once the set has gone
 * (owner_sync). With forget_wifi, settings a copy of which can't be read refuse it first, before anything changes.
 * Under mg_lock. 0, or -2 with the set as it was. */
static int before_erase(bool forget_wifi)
{
	owner_t settings;
	mg_bk_store_owner(&settings);
	if (forget_wifi && settings.kind == MG_OWNER_UNREADABLE) {
		/* the reset's mark can't be recorded over settings a copy of which couldn't be read (the other may be older):
		 * refused before anything changes, the journal included; owner_sync reads them again every second */
		BK_LOGE(TAG, "the setup stays: a settings copy can't be read, so the reset can't be recorded (tried again "
			     "every second)\r\n");
		return -2;
	}
	if (journal_close() != 0) {
		BK_LOGE(TAG, "the setup stays: an earlier commit's journal didn't close\r\n");
		return -2;
	}
	if (!forget_wifi) {
		return 0;
	}
	orec_t was;
	bool had;
	owner_t settings_was;
	if (owner_reset_mark(&was, &had, &settings_was) != 0) {
		BK_LOGE(TAG, "the setup stays: the reset of the card and the settings wasn't recorded\r\n");
		return -2;
	}
	if (forget_networks() != 0) {
		/* refused: both owners as they were. A record whose rollback doesn't read back keeps the reset recorded, so
		 * its data goes later (fail-closed); the settings' RAM owner is restored all the same, so this owner's next
		 * write stores them as theirs. */
		card_put_back(&was, had);
		settings_put_back(&settings_was);
		BK_LOGE(TAG, "the setup stays: the saved networks weren't wiped\r\n");
		return -2;
	}
	return 0;
}

/* Programs a store slot to zeros, which needs no erase: what was a set there is none, at this boot or any later one
 * (a boot's load erases what's left). */
static void slot_zero(int i)
{
	static const uint8_t z[256];
	uint32_t a = s_flash.slot_addr[i];
	for (uint32_t off = 0; off < s_flash.slot_size; off += sizeof(z)) {
		(void)mg_bk_flash_write(a + off, z, sizeof(z));
	}
}

/* The set goes (an unpair, a Forget): 0 once no set is left, < 0 one still stands or can't be read. When an erase
 * failed, both slots are programmed to zeros instead (an older set a failed commit left in the other slot would come
 * forward otherwise; zeros over an erased slot change nothing); a set still standing after that proves nothing until
 * an erase or a new commit gets through, and its Wi-Fi record keeps the setup's node id, so a refused refresh unpairs
 * it again once it proves (after a restart). */
static int store_erase(void)
{
	owner_changed();
	int rc = mglss_erase(&s_store);
	if (rc != 0 && mglss_set_up(&s_store)) {
		slot_zero(0);
		slot_zero(1);
		(void)mglss_load(&s_store, &s_flash);
	}
	if (!mglss_set_up(&s_store)) {
		s_quarantine = false;
		return 0;
	}
	quarantine();
	return rc ? rc : -1;
}

/* The set goes (store_erase), and the owner's files and settings with it (owner_sync). */
static int erase_set(void)
{
	int rc = store_erase();
	owner_sync(true);
	return rc;
}

/* Link setup's unpair (the app's, on a confirmed session): the networks stay. */
static int ls_erase(void *ctx)
{
	(void)ctx;
	return before_erase(false) ? -2 : erase_set();
}

static const char *ls_sdk_token(void *ctx, size_t *len)
{
	(void)ctx;
	return mg_bk_store_sdk_token(len);
}

static bool ls_set_up(void *ctx)
{
	(void)ctx;
	return mglss_set_up(&s_store);
}

static void ls_event(void *ctx, enum mgls_event ev)
{
	(void)ctx;
	switch (ev) {
	case MGLS_EV_SESSION_STARTED:
		s_confirmed = false;
		BK_LOGI(TAG, "pairing: a phone started setup\r\n");
		break;
	case MGLS_EV_CONFIRM_ARMED:
		prompt_set(true);
		BK_LOGI(TAG, "pairing: press a button to pair\r\n");
		BK_LOGI(TAG, "@pair.pending\r\n");
		break;
	case MGLS_EV_CONFIRMED:
		s_confirmed = true;
		prompt_set(false);
		BK_LOGI(TAG, "pairing: confirmed\r\n");
		break;
	case MGLS_EV_NO_SDK_TOKEN:
		BK_LOGW(TAG, "pairing: this gadget holds no SDK token (sdktoken <token> on the console)\r\n");
		break;
	case MGLS_EV_CONFIRM_TIMEOUT:
		prompt_set(false);
		break;
	case MGLS_EV_SESSION_ENDED:
		prompt_set(false);
		s_scan_pending = false;
		if (mg_wifi_started()) {
			mg_wifi_setup_end(false);   /* a network on trial goes back to the saved ones */
		}
		break;
	case MGLS_EV_PROVISIONED:
		BK_LOGI(TAG, "setup done: set up\r\n");
		mg_proto_proof_reset(mg_proto_get());
		mg_bk_ble_adv_refresh();
		break;
	case MGLS_EV_STORAGE_FAILED:
		BK_LOGE(TAG, "setup: storing the set failed (old set kept)\r\n");
		break;
	case MGLS_EV_UNPAIRED:
		BK_LOGI(TAG, "setup: unpaired, not set up\r\n");
		mg_wifi_forget_endpoints();
		mg_proto_proof_reset(mg_proto_get());
		mg_bk_ble_adv_refresh();
		break;
	}
	mg_bk_ui_setup_event((int)ev);
	mg_bk_ui_link_changed();
}

static void ls_log(void *ctx, const char *fmt, long a, long b)
{
	(void)ctx;
	char line[160];
	snprintf(line, sizeof(line), fmt, a, b);
	BK_LOGI(TAG, "%s\r\n", line);
}

void mg_bk_setup_init(const uint8_t bd_addr_msb[6])
{
	memcpy(s_bd, bd_addr_msb, 6);
	s_flash = (mglss_flash_t){
		.slot_addr = {mg_bk_store_setup_slot(0), mg_bk_store_setup_slot(1)},
		.slot_size = 4096,
		.erase = fl_erase,
		.write = fl_write,
		.read = fl_read,
	};
	int rc = mglss_load(&s_store, &s_flash);
	journal_recover();
	if (!s_journal_open) {
		mg_bk_wifi_load();   /* SAFE mode too: a commit and a clear keep the Wi-Fi record with the set */
	}
	owner_sync(false);   /* the settings and the card follow the set that stands (a change a restart cut short too) */
	s_cfg = (mgls_config_t){
		.bd_addr = s_bd,
		.firmware_version = MG_BK_FW_VERSION,
		.mgcommands = 1,
		.borrow = ls_borrow,
		.release = ls_release,
		.notify = ls_notify,
		.disconnect = ls_disconnect,
		.random = ls_random,
		.commit = ls_commit,
		.erase = ls_erase,
		.sdk_token = ls_sdk_token,
		.event = ls_event,
		.log = ls_log,
		.set_up = ls_set_up,
		.may_prompt = ls_may_prompt,
		/* no radio then, or no record to keep a network in */
		.wifi = mg_bk_safe_mode() || s_journal_open || !mg_bk_wifi_record() ? MGLS_WIFI_NONE : MGLS_WIFI_OPTIONAL,
		/* what the CP's supplicant joins (CONFIG_WPA3: SAE; no OWE) */
		.wifi_auth = MGLS_WIFI_AUTH_BIT(MGLS_WIFI_AUTH_OPEN) | MGLS_WIFI_AUTH_BIT(MGLS_WIFI_AUTH_PSK) |
			     MGLS_WIFI_AUTH_BIT(MGLS_WIFI_AUTH_SAE),
		.wifi_join = ls_wifi_join,
		.wifi_scan = ls_wifi_scan,
	};
	int irc = mgls_init(&s_ls, &s_cfg);
	BK_LOGI(TAG, "Link setup: %s%s%s, Wi-Fi %s\r\n", mglss_set_up(&s_store) ? "set up" : "not set up",
		rc ? " (store read error)" : "", irc ? " (config refused)" : "",
		s_cfg.wifi == MGLS_WIFI_OPTIONAL ? "optional" : "none");
}

void mg_bk_setup_connected(uint32_t now_ms)
{
	mgls_connected(&s_ls, now_ms);
}

void mg_bk_setup_disconnected(void)
{
	mgls_disconnected(&s_ls);
	prompt_set(false);
}

void mg_bk_setup_mtu(uint16_t mtu)
{
	mgls_mtu_changed(&s_ls, mtu);
}

void mg_bk_setup_rx(const uint8_t *data, size_t len)
{
	mgls_rx(&s_ls, data, len);
}

void mg_bk_setup_poll(uint32_t now_ms)
{
	mgls_poll(&s_ls, now_ms);
	scan_flush();
	if (s_owner_pending && (int32_t)(now_ms - s_owner_retry_ms) >= 0) {
		bool was_set_up = mglss_set_up(&s_store);
		if (s_store.cur == -2) {
			/* a store latched unreadable (a load, the boot's or one inside a commit or an erase, couldn't read a slot)
			 * stays so until loaded again: the slots read as a boot reads them; the journal and the quarantine stay
			 * as they are. A loaded set whose K read failed is left as it is: owner_sync reads it again. */
			(void)mglss_load(&s_store, &s_flash);
		}
		owner_sync(false);
		if (mglss_set_up(&s_store) != was_set_up) {
			mg_bk_ble_adv_refresh();   /* the load found no set: the advert and the eyes say so */
			mg_bk_ui_link_changed();
		}
		s_owner_retry_ms = mg_now_ms() + OWNER_RETRY_MS;   /* from the attempt's end: slow failing reads leave gaps */
	}
}

bool mg_bk_setup_idle(void)
{
	return mgls_idle(&s_ls);
}

size_t mg_bk_setup_read_status(char *out, size_t cap)
{
	return mgls_read_status(&s_ls, out, cap);
}

size_t mg_bk_setup_adv(uint8_t *out, size_t cap)
{
	return mgls_adv_build(out, cap, mglss_set_up(&s_store));
}

bool mg_bk_set_up(void)
{
	return mglss_set_up(&s_store);
}

/* The node id the stored set names (its flags, mgls_stored_node_id: "gadget-" and the last three address bytes for
 * the sets this core commits), the one its tokens were issued for and K was derived with. Its length; -2 for a set
 * that was read, stands and names none (from a version before the flags); -1 for no set, one that couldn't be read
 * (its flags aren't known) or proves nothing, or a buffer the id doesn't fit. Nothing registers, hands over
 * credentials or refreshes under a guessed id. */
int mg_bk_setup_stored_node_id(char *out, size_t cap)
{
	char id[MGLS_ID_MAX + 1];
	int n = -1;
	mg_lock();
	if (s_cfg.bd_addr && mglss_set_up(&s_store) && s_store.cur >= 0 && !s_quarantine) {
		n = mgls_stored_node_id(&s_cfg, mglss_flags(&s_store), id);
		if (n < 0) {
			n = -2;   /* a set that stands and names none */
		}
	}
	mg_unlock();
	if (n < 0 || (size_t)n >= cap) {
		if (cap) {
			out[0] = 0;
		}
		return n < 0 ? n : -1;
	}
	memcpy(out, id, (size_t)n + 1);
	return n;
}

/* The stored device access token, NUL-terminated (the Wi-Fi Muse client, mg_bk_wifi.c): its length, or < 0. */
/* The stored set names a node id (mgls_stored_node_id): only then is its pair used over Wi-Fi (fetch_vms, the
 * refresh, a revocation), whatever id a Wi-Fi record kept from an earlier image. Under mg_lock. */
static bool names_node_locked(void)
{
	char id[MGLS_ID_MAX + 1];
	return s_cfg.bd_addr && mgls_stored_node_id(&s_cfg, mglss_flags(&s_store), id) > 0;
}

int mg_bk_setup_access_token(char *out, size_t cap)
{
	size_t len = 0;
	if (cap < 2) {
		return -1;
	}
	mg_lock();
	int rc = s_quarantine || !names_node_locked() ? -1 : mglss_read_token(&s_store, false, out, cap - 1, &len);
	mg_unlock();
	if (rc != 0 || len >= cap) {
		out[0] = 0;
		return -1;
	}
	out[len] = 0;
	return (int)len;
}

bool mg_bk_setup_proof_key(uint8_t k[32])
{
	return !s_quarantine && mglss_get_k(&s_store, k) == 0;
}

int mg_bk_setup_read_token(bool refresh, char *out, size_t cap, size_t *len)
{
	return s_quarantine ? -1 : mglss_read_token(&s_store, refresh, out, cap, len);
}

uint32_t mg_bk_setup_seq(void)
{
	return s_store.seq;
}

uint32_t mg_bk_setup_owner_gen(void)
{
	return __atomic_load_n(&s_owner_gen, __ATOMIC_ACQUIRE);
}

/* Every owner change runs under mg_lock (owner_changed's callers). */
void mg_bk_setup_owner_lock(void)
{
	mg_lock();
}

void mg_bk_setup_owner_unlock(void)
{
	mg_unlock();
}

/* Both tokens, NUL-terminated, under the lock (the Wi-Fi token refresh). 0, or < 0. */
int mg_bk_setup_read_pair(char *access, size_t acap, char *refresh, size_t rcap)
{
	size_t al = 0, rl = 0;
	if (acap < 2 || rcap < 2) {
		return -1;
	}
	mg_lock();
	int rc = s_quarantine || !names_node_locked() ? -1 : mglss_read_token(&s_store, false, access, acap - 1, &al);
	if (rc == 0) {
		rc = mglss_read_token(&s_store, true, refresh, rcap - 1, &rl);
	}
	mg_unlock();
	if (rc != 0 || al >= acap || rl >= rcap) {
		memset(access, 0, acap);
		memset(refresh, 0, rcap);
		return -1;
	}
	access[al] = 0;
	refresh[rl] = 0;
	return 0;
}

/* A refreshed pair in one commit, K and the flags kept, only into the set whose sequence is still expect_seq: 0
 * stored, 1 the set changed since (forgotten, set up again or refreshed: nothing stored), < 0 failed. The check and
 * the commit run under mg_lock, which a Forget and a new setup's commit hold too. */
int mg_bk_setup_store_pair(const char *access, const char *refresh, uint32_t expect_seq)
{
	uint8_t k[32];
	mgls_credentials_t c;
	memset(&c, 0, sizeof(c));
	c.access_token = access;
	c.access_len = strlen(access);
	c.refresh_token = refresh;
	c.refresh_len = strlen(refresh);
	if (c.access_len > MGLS_ACCESS_TOKEN_MAX || c.refresh_len > MGLS_REFRESH_TOKEN_MAX) {
		return -2;
	}
	mg_lock();
	int rc;
	if (!mglss_set_up(&s_store) || s_store.seq != expect_seq) {
		rc = 1;
	} else if (s_quarantine || mglss_get_k(&s_store, k) != 0) {
		rc = -1;
	} else {
		c.k = k;
		c.flags = s_store.flags;
		rc = mglss_commit(&s_store, &c);
	}
	mg_unlock();
	memset(k, 0, sizeof(k));
	return rc;
}

/* The set goes, and the owner's data with it. */
static int clear_set(void)
{
	mgls_abort(&s_ls);   /* an active session ends with MGLS_EV_SESSION_ENDED: the prompt, a Wi-Fi trial */
	prompt_set(false);
	int rc = erase_set();
	if (!rc) {
		/* the endpoints and the node id (the networks went before, or stay). A set that still stands keeps them with
		 * it. */
		mg_wifi_forget_endpoints();
	}
	if (rc) {
		BK_LOGE(TAG, "setup NOT cleared: an erase failed, the set still stands (it proves nothing meanwhile)\r\n");
	} else {
		BK_LOGI(TAG, "setup cleared: not set up\r\n");
	}
	mg_bk_ble_adv_refresh();
	mg_bk_ui_link_changed();
	return rc;
}

int mg_bk_setup_clear(bool forget_wifi)
{
	if (!s_store.f) {
		return -1;   /* Link setup never started this boot (the BLE glue failed first) */
	}
	return before_erase(forget_wifi) ? -2 : clear_set();
}

/* A Forget on the gadget itself: the set, and the connected central's token proof and device session with it, at once
 * even when the erase fails, as an unpair's do (the core's own clear ends them itself); the owner's files and settings
 * follow the set (owner_sync). A journal that didn't close, or networks that didn't go, stop it with the set as it
 * was. Under mg_lock. 0 once no set is left. */
static int forget(bool forget_wifi)
{
	if (!s_store.f) {
		return -1;
	}
	if (before_erase(forget_wifi) != 0) {
		return -2;
	}
	int rc = clear_set();
	mg_proto_proof_reset(mg_proto_get());
	return rc;
}

/* Muse's unpair, a revoked refresh token, mg.clear: the networks stay. */
int mg_bk_setup_forget(void)
{
	return forget(false);
}

/* A confirmed session, until it commits, ends or times out (mg_bk_priv.h): a re-setup's app revokes the old pair once it
 * has the new one, and an unpair would end the session the phone's next try needs. Only once a press on the gadget
 * confirmed it: a nearby phone's unconfirmed hello holds nothing up. Under mg_lock. */
static bool open_locked(void)
{
	return s_confirmed && mgls_session_active(&s_ls);
}

bool mg_bk_setup_open(void)
{
	mg_lock();
	bool open = open_locked();
	mg_unlock();
	return open;
}

/* The stored refresh token, for the compare (under mg_lock, wiped after it). */
static char s_cur[MGLS_REFRESH_TOKEN_MAX + 1] __attribute__((section(".psram.bss")));

int mg_bk_setup_revoke(const char *refresh)
{
	size_t n = 0;
	int rc = 1;
	mg_lock();
	if (mglss_set_up(&s_store)) {
		rc = mg_bk_setup_read_token(true, s_cur, sizeof(s_cur) - 1, &n) == 0 ? 0 : -1;
		if (rc == 0) {
			s_cur[n] = 0;
			rc = strcmp(s_cur, refresh) || !names_node_locked() ? 1 : open_locked() ? 2 : mg_bk_setup_forget() ? -2 : 0;
		}
		mglsc_wipe(s_cur, sizeof(s_cur));
	}
	mg_unlock();
	return rc;
}

int mg_bk_setup_unpaired(uint32_t gen)
{
	int rc = 1;
	mg_lock();
	if (gen == mg_bk_setup_owner_gen() && mglss_set_up(&s_store)) {
		rc = open_locked() ? 2 : mg_bk_setup_forget();
	}
	mg_unlock();
	return rc;
}

/* The S1 hold's reset, as the ESP32's button reset: every saved network too. */
int mg_bk_setup_reset(void)
{
	return forget(true);
}

/* A key's press on a prompt counts only once the prompt is on the lit eyes, and only a press that went down after it
 * got there. Hidden after it showed, or on a re-setup from a key the prompt doesn't name (S1; the talk key's the
 * core's), the press dismisses it; before it shows, or begun before that, it's swallowed. */
bool mg_bk_setup_press(int key, uint32_t down_ms)
{
	enum mgls_key k = key == MG_BK_KEY_TALK ? MGLS_KEY_TALK : MGLS_KEY_OTHER;
	enum mgls_press r;
	uint32_t since = 0;
	mg_lock();
	int shown = mgls_confirm_armed(&s_ls) ? mg_bk_ui_prompt_shown(&since) : 2;
	if (shown == 2) {
		r = mgls_press_key(&s_ls, k);   /* no prompt: nothing, or one whose confirm_required is still going out */
	} else if (shown < 0 || (shown > 0 && key == MG_BK_KEY_OTHER && mglss_set_up(&s_store))) {
		r = mgls_dismiss(&s_ls) ? MGLS_PRESS_DISMISSED : MGLS_PRESS_IGNORED;
	} else if (shown == 0 || (int32_t)(down_ms - since) < 0) {
		r = MGLS_PRESS_IGNORED;
	} else {
		r = mgls_press_key(&s_ls, k);
	}
	mg_unlock();
	if (r != MGLS_PRESS_NONE) {
		BK_LOGI(TAG, "press: %s\r\n", r == MGLS_PRESS_CONFIRMING ? "confirms the pairing"
					      : r == MGLS_PRESS_DISMISSED ? "dismissed the prompt"
									  : "ignored (press again once the prompt shows)");
		mg_ble_kick();
	}
	return r != MGLS_PRESS_NONE;
}

bool mg_bk_setup_prompt(void)
{
	return s_prompt;
}

#if CONFIG_MG_AUTOMATION
/* The console's pair.confirm (bench builds only): a press of a key that isn't the talk key. */
bool mg_bk_setup_simulated_press(void)
{
	mg_lock();
	bool armed = mgls_confirm_armed(&s_ls);
	enum mgls_press r = armed ? mgls_simulated_press(&s_ls) : MGLS_PRESS_NONE;
	mg_unlock();
	mg_ble_kick();
	return r == MGLS_PRESS_CONFIRMING;
}
#endif
