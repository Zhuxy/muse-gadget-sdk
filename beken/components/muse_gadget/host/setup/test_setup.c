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
 * test_setup: mg_bk_setup.c's flash records on a host flash that fails on demand. A setup commit's Wi-Fi record and
 * token set agree after every failure, at once or from the next boot's journal, which nothing writes over before a
 * boot settles it; a set whose records may not agree proves nothing meanwhile, across a boot that can't settle it; a
 * Forget whose erase fails still forgets (zeros over both slots), or says so and leaves the set proving nothing with its
 * node id kept; the owner's settings and card follow the set that stands (an owner record compared at boot and after
 * every change of the set: a setup, the first one included, a re-setup, an unpair, a reset), whatever step a restart
 * cut; the S1 reset and the app's clear wipe the networks, an open journal's copies and a record that didn't load
 * included, so no boot puts them back. The file under test is included whole (its
 * records are static); the Link setup core and its store are the real ones. V=1 shows the log.
 */
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "../../mg_bk_setup.c"
#include "mgls_util.h"

static int fails, checks;
#define CHECK(c, what)                                                     \
	do {                                                               \
		checks++;                                                  \
		if (!(c)) {                                                \
			fails++;                                           \
			printf("FAIL %s:%d: %s\n", __func__, __LINE__, what); \
		}                                                          \
	} while (0)

void host_log(const char *fmt, ...)
{
	if (getenv("V")) {
		va_list ap;
		va_start(ap, fmt);
		vprintf(fmt, ap);
		va_end(ap);
	}
}

/* ---- usr_config on the host, NOR flash: 15 sectors, an erase of a sector fails after `skip` good ones, `n` times, as
 * do its reads (read_fault); its reads fail while its bit is in read_fail, its writes while it's in write_fail; a write
 * only clears bits ---- */
#define BASE 0x100000u
#define SECTOR 4096u
static uint8_t flash[15 * SECTOR];
static struct {
	int skip, n;
} erase_fault[15], read_fault[15];
static uint32_t read_fail, write_fail;
static uint32_t now_ms, failed_read_ms;   /* the clock (mg_now_ms), and what a failing read costs on it */
static int reads;                         /* reads made */

uint32_t mg_now_ms(void)
{
	return now_ms;
}

static int sector_of(uint32_t addr)
{
	return (int)((addr - BASE) / SECTOR);
}

uint32_t mg_bk_store_setup_slot(int i)
{
	return BASE + (uint32_t)i * SECTOR;
}

int mg_bk_flash_erase(uint32_t addr, uint32_t len)
{
	for (uint32_t a = addr; a < addr + len; a += SECTOR) {
		int s = sector_of(a);
		if (erase_fault[s].skip) {
			erase_fault[s].skip--;
		} else if (erase_fault[s].n) {
			erase_fault[s].n--;
			return -1;
		}
		memset(flash + (a - BASE), 0xFF, SECTOR);
	}
	return 0;
}

int mg_bk_flash_write(uint32_t addr, const void *data, uint32_t len)
{
	if (write_fail & (1u << sector_of(addr))) {
		return -1;
	}
	for (uint32_t i = 0; i < len; i++) {
		flash[addr - BASE + i] &= ((const uint8_t *)data)[i];
	}
	return 0;
}

int mg_bk_flash_read(uint32_t addr, void *data, uint32_t len)
{
	int s = sector_of(addr);
	reads++;
	if (read_fault[s].skip) {
		read_fault[s].skip--;
	} else if (read_fault[s].n) {
		read_fault[s].n--;
		now_ms += failed_read_ms;
		return -1;
	}
	if (read_fail & (1u << s)) {
		now_ms += failed_read_ms;
		return -1;
	}
	memcpy(data, flash + (addr - BASE), len);
	return 0;
}

uint32_t mg_bk_crc32(const void *data, size_t len)
{
	const uint8_t *p = data;
	uint32_t c = 0xFFFFFFFFu;
	while (len--) {
		c ^= *p++;
		for (int k = 0; k < 8; k++) {
			c = c >> 1 ^ (0xEDB88320u & -(c & 1));
		}
	}
	return ~c;
}

/* ---- the Wi-Fi record (components/mg_wifi): two copies in sectors 7-8, a record a sector filled with one byte (the
 * network's first letter); a save writes the other copy ---- */
enum { SAVE_OK, SAVE_TORN, SAVE_REFUSED };
static int wifi_cur, save_mode, undo_calls, endpoint_forgets, proof_resets;
static bool wifi_record;
static char saved_node[40];   /* the node id the last save stored with the record ("": none) */

static uint8_t at(int sector)
{
	return flash[(uint32_t)sector * SECTOR];
}

static void put(int sector, uint8_t v)
{
	memset(flash + (uint32_t)sector * SECTOR, v, SECTOR);
}

int mg_wifi_save(const mg_wifi_save_t *s)
{
	if (save_mode == SAVE_REFUSED) {
		return -3;   /* refused before anything was written */
	}
	snprintf(saved_node, sizeof(saved_node), "%s", s->node_id ? s->node_id : "");
	int t = MG_BK_WIFI_SECTOR + !wifi_cur;
	if (mg_bk_flash_erase(mg_bk_store_setup_slot(t), SECTOR)) {
		return -1;
	}
	put(t, (uint8_t)(s->ssid ? s->ssid[0] : '-'));
	if (save_mode == SAVE_TORN) {
		return -2;   /* written, but its read-back and the cleanup erase failed */
	}
	wifi_cur = !wifi_cur;
	return 0;
}

int mg_wifi_save_undo(void)
{
	undo_calls++;
	if (mg_bk_flash_erase(mg_bk_store_setup_slot(MG_BK_WIFI_SECTOR + wifi_cur), SECTOR)) {
		return -1;
	}
	wifi_cur = !wifi_cur;
	return 0;
}

bool mg_wifi_started(void)
{
	return true;
}

/* The record loads (mg_bk_wifi_load), unless load_fails says how many loads in a row don't (no memory, or neither copy
 * could be read). */
static int load_fails;

void mg_bk_wifi_load(void)
{
	wifi_record = !load_fails;
	if (load_fails) {
		load_fails--;
	}
}

bool mg_bk_wifi_record(void)
{
	return wifi_record;
}

void mg_wifi_setup_end(bool adopt)
{
}

int mg_wifi_setup_join(uint8_t token, const char *ssid, const char *pass, int auth)
{
	return 0;
}

int mg_wifi_scan(int token)
{
	return 0;
}

/* k_read_fails: the set's reads fail from the next owner change on (a commit that stood), until cleared. */
static bool k_read_fails;

void mg_wifi_owner_changed(void)
{
	if (k_read_fails) {
		read_fail |= 1u << 0 | 1u << 1;
	}
}

int mg_wifi_forget_endpoints(void)
{
	endpoint_forgets++;   /* the node id goes with them */
	return 0;
}

/* An owner change's wipes: every saved network (a record with none, written as a save writes; refused, as the real
 * one, when the record isn't loaded), the settings, and the card: the storage component's check (storage()), run at
 * once when told unless card_fail (the storage didn't start this boot) or card_later (it runs later); each notes
 * whether the set still stood when it ran. */
static int network_forgets, card_wipes, settings_forgets, live_forgets, network_fail, card_fail, card_later;
static bool settings_fail_on_rollback;   /* with network_fail: the settings' writes fail from the networks' step on */
static int storage_asks;   /* the storage told to check the card (it holds it meanwhile) */
static bool held;          /* the storage holds the card: told, and not settled by its own check since */
static int settings_fail;   /* the settings store's writes don't take */

/* The settings record (mg_bk_store.c's): in RAM and on flash, each a level and its owner, written together. */
static struct {
	mg_owner_t owner;
	int volume;
} set_ram, set_flash;

static bool settings_unreadable;   /* a settings copy's read fails, at a boot's load and a reload */
static int settings_reloads;

static int settings_store(void)
{
	if (settings_fail || set_ram.owner.kind == MG_OWNER_UNREADABLE) {
		return -1;   /* not stored: never over a copy that may be the newest */
	}
	set_flash = set_ram;
	return 0;
}

/* The store's load: the record on flash, or, while a copy can't be read, the defaults owned by nobody known. */
static void settings_load(void)
{
	if (settings_unreadable) {
		memset(&set_ram, 0, sizeof(set_ram));
		set_ram.owner.kind = MG_OWNER_UNREADABLE;
		set_ram.volume = 60;
	} else {
		set_ram = set_flash;
	}
}

/* As the store's: a retry that still can't read leaves the RAM as it is; one that reads loads the record. */
int mg_bk_store_reload(void)
{
	if (set_ram.owner.kind != MG_OWNER_UNREADABLE) {
		return 0;
	}
	settings_reloads++;
	if (settings_unreadable) {
		return -1;
	}
	settings_load();
	return 0;
}

/* The new owner's phone sets the level (mg_bk_set_speaker_volume, saved). */
static void phone_sets_volume(int v)
{
	set_ram.volume = v;
	(void)settings_store();
}
static bool set_up_at_network_forget, set_up_at_card_wipe;

int mg_wifi_forget(void)
{
	set_up_at_network_forget = mglss_set_up(&s_store);
	if (network_fail && settings_fail_on_rollback) {
		settings_fail = 1;
	}
	if (network_fail || !wifi_record) {
		return -1;
	}
	int t = MG_BK_WIFI_SECTOR + !wifi_cur;
	if (mg_bk_flash_erase(mg_bk_store_setup_slot(t), SECTOR)) {
		return -1;
	}
	put(t, '-');
	wifi_cur = !wifi_cur;
	network_forgets++;
	return 0;
}

void mg_bk_store_owner(mg_owner_t *out)
{
	*out = set_ram.owner;
}

int mg_bk_store_forget_owner(const mg_owner_t *owner)
{
	if (set_ram.owner.kind == MG_OWNER_UNREADABLE) {
		return -1;
	}
	settings_forgets++;
	set_ram.owner = *owner;
	set_ram.volume = 60;
	return settings_store();
}

int mg_bk_store_mark_owner(const mg_owner_t *owner)
{
	if (set_ram.owner.kind == MG_OWNER_UNREADABLE) {
		return -1;
	}
	set_ram.owner = *owner;
	return settings_store();
}

void mg_bk_ble_forget_owner(void)
{
	live_forgets++;
}

/* The storage component's check (ait_sd.c's forget_card), its start's too: a card of another owner is formatted and its
 * owner recorded. 1 formatted and recorded, 0 nothing due, < 0 not known, or formatted but not recorded. */
static int storage(void)
{
	int due = mg_bk_setup_card_due();
	if (due <= 0) {
		held = held && due < 0;
		return due;
	}
	set_up_at_card_wipe = mglss_set_up(&s_store);
	card_wipes++;
	int rc = mg_bk_setup_card_formatted() == 0 ? 1 : -2;
	held = held && rc != 1;
	return rc;
}

int aitoy_storage_forget_owner(void)
{
	if (card_fail) {
		return -1;
	}
	storage_asks++;
	held = true;
	if (!card_later) {
		(void)storage();
	}
	return 0;
}

/* ---- the rest of the board ---- */
static const uint8_t bd[6] = {0xC1, 0x02, 0x03, 0x04, 0x05, 0x06};

const uint8_t *mg_bk_bd_addr(void)
{
	return bd;
}

static int ble_notify(const uint8_t *data, size_t len);   /* the phone's side, below */
static int disconnects;   /* the core asked for the link to drop */

int mg_bk_ble_setup_notify(const uint8_t *data, size_t len)
{
	return ble_notify(data, len);
}

void mg_bk_ble_disconnect(void)
{
	disconnects++;
}

static int adv_refreshes, link_changes;

void mg_bk_ble_adv_refresh(void)
{
	adv_refreshes++;
}

bool mg_bk_random(uint8_t *out, size_t n)
{
	while (n--) {
		*out++ = (uint8_t)rand();
	}
	return true;
}

bool mg_bk_safe_mode(void)
{
	return false;
}

const char *mg_bk_store_sdk_token(size_t *len)
{
	*len = 4;
	return "none";
}

void mg_bk_ui_prompt(bool on)
{
}

int mg_bk_ui_prompt_shown(uint32_t *since_ms)
{
	*since_ms = 0;
	return 0;
}

void mg_bk_ui_setup_event(int ev)
{
}

void mg_bk_ui_link_changed(void)
{
	link_changes++;
}

void mg_lock(void)
{
}

void mg_unlock(void)
{
}

void mg_ble_kick(void)
{
}

mg_proto_t *mg_proto_get(void)
{
	return NULL;
}

void mg_proto_proof_reset(mg_proto_t *p)
{
	proof_resets++;
}

/* ---- the sets the tests commit ---- */
static const uint8_t K_OLD[32] = {0x11, 0x11, 0x11, 0x11}, K_NEW[32] = {0x22, 0x22, 0x22, 0x22};

static mgls_credentials_t cred(const uint8_t *k, const char *ssid)
{
	mgls_credentials_t c;
	memset(&c, 0, sizeof(c));
	c.access_token = "access";
	c.access_len = 6;
	c.refresh_token = "refresh";
	c.refresh_len = 7;
	c.k = k;
	c.flags = MGLS_CRED_SETUP_COMPLETE;
	c.ssid = ssid;
	c.password = "password";
	c.auth = MGLS_WIFI_AUTH_PSK;
	return c;
}

/* A set as this core commits it: it names the derived node id. */
static mgls_credentials_t cred_named(const uint8_t *k, const char *ssid)
{
	mgls_credentials_t c = cred(k, ssid);
	c.flags |= MGLS_CRED_GADGET_NODE;
	return c;
}

static bool holds(const uint8_t *k)
{
	uint8_t got[32];
	return mglss_get_k(&s_store, got) == 0 && !memcmp(got, k, 32);
}

/* ---- a phone on Link setup v5, run against the real core (as xplat/mg_link_setup/tests/phone.py does): the hello,
 * the press, provision_v2 with a network, the Wi-Fi step's outcome from the board. The keys come from pairing_ready's
 * transcript hash and session id; the core's own suites check those. ---- */
#define RECORD_LABEL "hatch-link ble setup v1"   /* the protocol's record label */
#define PH_MTU 247

static struct {
	uint8_t part[4096];   /* a chunked notification [0xFE, index, count, ...] being put together */
	size_t part_len;
	char msgs[8][2048];   /* whole messages not yet read */
	unsigned head, tail;
	uint8_t nonce[16], tx[32], rx[32];
	char sid[40];
	uint32_t tx_ctr, rx_ctr;
} ph;

static int ble_notify(const uint8_t *data, size_t len)
{
	bool chunk = len >= 3 && data[0] == 0xFE;
	size_t n = chunk ? len - 3 : len;
	if (!chunk || data[1] == 0) {
		ph.part_len = 0;
	}
	if (ph.part_len + n < sizeof(ph.part)) {
		memcpy(ph.part + ph.part_len, chunk ? data + 3 : data, n);
		ph.part_len += n;
	}
	if (!chunk || data[1] + 1 >= data[2]) {
		char *m = ph.msgs[ph.tail++ % 8];
		size_t k = ph.part_len < sizeof(ph.msgs[0]) - 1 ? ph.part_len : sizeof(ph.msgs[0]) - 1;
		memcpy(m, ph.part, k);
		m[k] = 0;
		ph.part_len = 0;
	}
	return MGLS_OK;
}

static void ph_poll(void)
{
	now_ms += 10;
	mg_bk_setup_poll(now_ms);
}

/* A message to the gadget, in chunks of an MTU's writes, then a poll. */
static void ph_send(const char *msg)
{
	size_t len = strlen(msg), room = PH_MTU - 6, parts = (len + room - 1) / room;
	for (size_t i = 0; i < parts; i++) {
		uint8_t c[PH_MTU];
		size_t n = len - i * room < room ? len - i * room : room;
		c[0] = 0xFE;
		c[1] = (uint8_t)i;
		c[2] = (uint8_t)parts;
		memcpy(c + 3, msg + i * room, n);
		mg_bk_setup_rx(c, n + 3);
	}
	ph_poll();
}

static const char *ph_recv(void)
{
	return ph.head == ph.tail ? NULL : ph.msgs[ph.head++ % 8];
}

/* A string member of a message (none of the ones read here holds an escape). */
static bool field(const char *msg, const char *key, char *out, size_t cap)
{
	char pat[48];
	snprintf(pat, sizeof(pat), "\"%s\":\"", key);
	const char *p = msg ? strstr(msg, pat) : NULL;
	const char *e = p ? strchr(p + strlen(pat), '"') : NULL;
	out[0] = 0;
	if (!e || (size_t)(e - p) - strlen(pat) >= cap) {
		return false;
	}
	p += strlen(pat);
	memcpy(out, p, (size_t)(e - p));
	out[e - p] = 0;
	return true;
}

static size_t unb64(const char *s, uint8_t *out, size_t cap)
{
	size_t n = 0;
	return mgls_b64_decode(s, strlen(s), out, cap, &n) == 0 ? n : 0;
}

/* A record's nonce and AAD: direction 0 the phone's, 1 the gadget's. */
static size_t record_ad(uint8_t nonce[12], char *aad, size_t cap, int dir, uint32_t ctr)
{
	memset(nonce, 0, 12);
	nonce[0] = (uint8_t)dir;
	for (int i = 0; i < 4; i++) {
		nonce[11 - i] = (uint8_t)(ctr >> (8 * i));
	}
	return (size_t)snprintf(aad, cap, RECORD_LABEL "|%s|%s|%u", ph.sid, dir ? "d2m" : "m2d", (unsigned)ctr);
}

static void ph_seal(const char *pt)
{
	static uint8_t buf[1024 + 16];
	static char msg[2048], ct[1400];
	char aad[96], tag[32];
	uint8_t nonce[12];
	size_t len = strlen(pt), al = record_ad(nonce, aad, sizeof(aad), 0, ph.tx_ctr);
	memcpy(buf, pt, len);
	CHECK(mglsc_gcm_seal(ph.tx, nonce, (const uint8_t *)aad, al, buf, len) == 0 &&
		      mgls_b64_encode(buf, len, ct, sizeof(ct)) > 0 && mgls_b64_encode(buf + len, 16, tag, sizeof(tag)) > 0,
	      "the phone sealed its record");
	snprintf(msg, sizeof(msg),
		 "{\"action\":\"pairing_encrypted\",\"session_id\":\"%s\",\"counter\":\"%u\",\"ciphertext\":\"%s\",\"tag\":\"%s\"}",
		 ph.sid, (unsigned)ph.tx_ctr++, ct, tag);
	ph_send(msg);
}

/* The next message opened: its plaintext, "" when none came or it doesn't open. */
static const char *ph_status(void)
{
	static char pt[1024], ct[1400];
	static uint8_t buf[1024 + 16];
	char tag[32], ctr[16], aad[96];
	uint8_t nonce[12];
	const char *m = ph_recv();
	pt[0] = 0;
	if (!field(m, "ciphertext", ct, sizeof(ct)) || !field(m, "tag", tag, sizeof(tag)) ||
	    !field(m, "counter", ctr, sizeof(ctr)) || strtoul(ctr, NULL, 10) != ph.rx_ctr) {
		return pt;
	}
	size_t len = unb64(ct, buf, sizeof(buf) - 16), al = record_ad(nonce, aad, sizeof(aad), 1, ph.rx_ctr);
	if (len && len < sizeof(pt) && unb64(tag, buf + len, 16) == 16 &&
	    mglsc_gcm_open(ph.rx, nonce, (const uint8_t *)aad, al, buf, len) == 0) {
		ph.rx_ctr++;
		memcpy(pt, buf, len);
		pt[len] = 0;
	}
	return pt;
}

/* Statuses until one names what, polling a few times. */
static bool ph_until(const char *what)
{
	for (int i = 0; i < 5; i++) {
		ph_poll();
		for (const char *st = ph_status(); st[0]; st = ph_status()) {
			if (strstr(st, what)) {
				return true;
			}
		}
	}
	return false;
}

/* A phone connects, says hello, finishes the handshake, and (press) the press of a key that isn't the talk key
 * confirms (a first setup or a re-setup); without it the prompt stays up. */
static bool ph_hello(bool press)
{
	uint8_t priv[32], pub[65], peer[65], dn[16], th[32], ss[32], salt[32], secret[32];
	char pub64[100], nonce64[32], dpub[100], dnonce[32], th64[64], hello[400];
	mglsc_p256_t key;
	memset(&ph, 0, sizeof(ph));
	memset(priv, 0x11, sizeof(priv));
	memset(ph.nonce, 0x22, sizeof(ph.nonce));
	if (mglsc_p256_import(&key, priv, pub) != 0 || mgls_b64_encode(pub, sizeof(pub), pub64, sizeof(pub64)) < 0 ||
	    mgls_b64_encode(ph.nonce, sizeof(ph.nonce), nonce64, sizeof(nonce64)) < 0) {
		return false;
	}
	now_ms += 10;
	mg_bk_setup_connected(now_ms);
	mg_bk_setup_mtu(PH_MTU);
	snprintf(hello, sizeof(hello),
		 "{\"action\":\"pairing_client_hello\",\"version\":5,\"pairing_auth\":\"none\",\"pairing_policy\":"
		 "\"confirm_press\",\"mobile_pub\":\"%s\",\"mobile_nonce\":\"%s\"}",
		 pub64, nonce64);
	ph_send(hello);
	const char *ready = ph_recv();
	bool ok = field(ready, "device_pub", dpub, sizeof(dpub)) && field(ready, "device_nonce", dnonce, sizeof(dnonce)) &&
		  field(ready, "transcript_hash", th64, sizeof(th64)) && field(ready, "session_id", ph.sid, sizeof(ph.sid)) &&
		  unb64(dpub, peer, sizeof(peer)) == sizeof(peer) && unb64(dnonce, dn, sizeof(dn)) == sizeof(dn) &&
		  unb64(th64, th, sizeof(th)) == sizeof(th) && mglsc_p256_ecdh(&key, peer, ss) == 0;
	mglsc_p256_free(&key);
	if (!ok) {
		return false;
	}
	mglsc_sha256_ctx_t h;
	mglsc_sha256_init(&h);
	mglsc_sha256_update(&h, ph.nonce, sizeof(ph.nonce));
	mglsc_sha256_update(&h, dn, sizeof(dn));
	mglsc_sha256_update(&h, th, sizeof(th));
	mglsc_sha256_final(&h, salt);
	mglsc_hkdf32(salt, sizeof(salt), ss, sizeof(ss), (const uint8_t *)RECORD_LABEL, strlen(RECORD_LABEL), secret);
	mglsc_hkdf_expand32(secret, (const uint8_t *)"mobile->device", 14, ph.tx);
	mglsc_hkdf_expand32(secret, (const uint8_t *)"device->mobile", 14, ph.rx);
	ph_seal("{\"action\":\"pairing_client_finished\"}");
	if (!strstr(ph_status(), "confirm_required")) {
		return false;
	}
	ph_poll();   /* the prompt is up from the next poll */
	if (!press) {
		return mgls_confirm_armed(&s_ls);
	}
	enum mgls_press r = mgls_press_key(&s_ls, MGLS_KEY_OTHER);
	ph_poll();
	return r == MGLS_PRESS_CONFIRMING && strstr(ph_status(), "pairing_confirmed");
}

static bool ph_pair(void)
{
	return ph_hello(true);
}

/* provision_v2 with the tokens access and "r-" access and the network "home net" with this password: the first status
 * it answers (wifi_connecting: the step's join runs). */
static const char *ph_provision(const char *access, const char *pass)
{
	char pt[400];
	snprintf(pt, sizeof(pt),
		 "{\"action\":\"provision_v2\",\"access_token\":\"%s\",\"refresh_token\":\"r-%s\",\"token_type\":\"device\","
		 "\"ssid\":\"home net\",\"password\":\"%s\",\"auth\":\"psk\"}",
		 access, access, pass);
	ph_seal(pt);
	return ph_status();
}

/* The board's report of the step's join: wifi_failed (wrong_password) or the commit's auth_ok. */
static bool ph_joined(int result)
{
	mg_bk_setup_wifi_result(s_join_tok, result);
	return ph_until(result == MG_WIFI_SETUP_JOINED ? "auth_ok" : "wrong_password");
}

/* The stored access token is this one. */
static bool stored_access(const char *want)
{
	char a[64];
	size_t n = 0;
	return mg_bk_setup_read_token(false, a, sizeof(a) - 1, &n) == 0 && n == strlen(want) && !memcmp(a, want, n);
}

/* What a boot starts from: these records, nothing in RAM. */
static void boot(void)
{
	s_journal_open = false;
	s_quarantine = false;
	s_owner_pending = false;
	s_owner_retry_ms = 0;
	s_ws_lent = false;
	s_confirmed = false;
	settings_load();   /* mg_bk_store_init */
	wifi_record = false;
	mg_bk_setup_init(bd);
}

/* A board with the saved network 'A' (sector 7) and an older copy 'B' (sector 8), no set, after its first boot (the
 * card and the settings no one's). */
static void fresh(void)
{
	memset(flash, 0xFF, sizeof(flash));
	memset(erase_fault, 0, sizeof(erase_fault));
	memset(read_fault, 0, sizeof(read_fault));
	read_fail = write_fail = 0;
	put(MG_BK_WIFI_SECTOR, 'A');
	put(MG_BK_WIFI_SECTOR + 1, 'B');
	wifi_cur = 0;
	save_mode = SAVE_OK;
	card_fail = card_later = network_fail = settings_fail = 0;
	settings_unreadable = settings_fail_on_rollback = false;
	memset(&set_flash, 0, sizeof(set_flash));   /* a record from before owners were kept: no one's known */
	set_flash.volume = 50;
	k_read_fails = false;
	held = false;
	now_ms = failed_read_ms = 0;
	boot();
	undo_calls = endpoint_forgets = proof_resets = load_fails = 0;
	network_forgets = card_wipes = settings_forgets = live_forgets = storage_asks = 0;
}

/* The set proves nothing: no K for the token proof, no tokens for the Wi-Fi session or its refresh. */
static bool proves_nothing(void)
{
	uint8_t k[32];
	char a[16], r[16];
	size_t n;
	return !mg_bk_setup_proof_key(k) && mg_bk_setup_access_token(a, sizeof(a)) < 0 &&
	       mg_bk_setup_read_pair(a, sizeof(a), r, sizeof(r)) < 0 && mg_bk_setup_read_token(true, r, sizeof(r), &n) < 0 &&
	       mg_bk_setup_store_pair("access2", "refresh2", mg_bk_setup_seq()) < 0;
}

static int journal(void)
{
	jhead_t h;
	return journal_head(&h);
}

/* A token commit that fails and a journal whose header won't erase: the copies stay, and the next boot puts the
 * saved network back from them. */
static void header_that_stays(void)
{
	fresh();
	mgls_credentials_t c = cred(K_NEW, "new");
	erase_fault[0].n = 1;    /* the new set's slot */
	erase_fault[13].skip = 1;   /* the journal's header, at its end */
	erase_fault[13].n = 1;
	CHECK(ls_commit(NULL, &c) != 0, "the commit failed");
	CHECK(undo_calls == 1, "the Wi-Fi save was taken back");
	CHECK(journal() == 1, "the header stayed");
	CHECK(at(J_COPY) == 'A' && at(J_COPY + 1) == 'B', "its copies stayed");
	boot();
	CHECK(at(MG_BK_WIFI_SECTOR) == 'A' && at(MG_BK_WIFI_SECTOR + 1) == 'B', "the saved network is back");
	CHECK(journal() == 0 && !mg_bk_setup_journal_open(), "the boot closed the journal");
	CHECK(!mg_bk_set_up(), "no set");
}

/* A Wi-Fi save that wrote and then failed keeps the journal (the next boot puts the copies back); one refused before
 * writing closes it. */
static void failed_save(void)
{
	fresh();
	mgls_credentials_t c = cred(K_NEW, "new");
	save_mode = SAVE_TORN;
	CHECK(ls_commit(NULL, &c) != 0, "the commit failed");
	CHECK(at(MG_BK_WIFI_SECTOR + 1) == 'n' && journal() == 1, "the torn save kept the journal");
	boot();
	CHECK(at(MG_BK_WIFI_SECTOR) == 'A' && at(MG_BK_WIFI_SECTOR + 1) == 'B', "the boot put the record back");
	CHECK(journal() == 0, "and closed the journal");

	fresh();
	save_mode = SAVE_REFUSED;
	CHECK(ls_commit(NULL, &c) != 0, "the commit failed");
	CHECK(journal() == 0 && at(J_COPY) == 0xFF && at(J_COPY + 1) == 0xFF, "a refused save closed the journal");
	CHECK(at(MG_BK_WIFI_SECTOR) == 'A', "the record is as it was");
}

/* The new set written, the old slot's erase and the store's take-back both failing: the store holds the new set, so
 * the commit stands with its own Wi-Fi record and the owner changes. */
static void take_back_failed(void)
{
	fresh();
	mgls_credentials_t o = cred(K_OLD, "old"), c = cred(K_NEW, "new");
	CHECK(ls_commit(NULL, &o) == 0 && holds(K_OLD), "the first setup");
	uint32_t gen = mg_bk_setup_owner_gen();
	erase_fault[0].n = 1;     /* the old set's slot */
	erase_fault[1].skip = 1;  /* the new set's slot, at the take-back */
	erase_fault[1].n = 1;
	CHECK(ls_commit(NULL, &c) == 0, "the commit stands");
	CHECK(holds(K_NEW), "the store holds the new set");
	CHECK(undo_calls == 0 && at(MG_BK_WIFI_SECTOR + wifi_cur) == 'n', "its Wi-Fi record stays");
	CHECK(mg_bk_setup_owner_gen() != gen && journal() == 0, "the owner changed, the journal closed");
	boot();
	CHECK(holds(K_NEW) && at(MG_BK_WIFI_SECTOR + wifi_cur) == 'n', "and so they boot");
}

/* The new set written whole, its read-back failing once and the cleanup erase too: the store's commit fails with the old
 * set still in RAM, but the flash holds the new one, newer, which every boot would choose. It stands, with its own
 * Wi-Fi record, at once and after a boot. */
static void read_back_failed(void)
{
	fresh();
	mgls_credentials_t o = cred(K_OLD, "old"), c = cred(K_NEW, "new");
	CHECK(ls_commit(NULL, &o) == 0 && holds(K_OLD), "the first setup");
	uint32_t gen = mg_bk_setup_owner_gen();
	read_fault[1].n = 1;      /* the new set's slot, at its read-back */
	erase_fault[1].skip = 1;  /* and at the cleanup erase after it */
	erase_fault[1].n = 1;
	CHECK(ls_commit(NULL, &c) == 0, "the commit stands");
	CHECK(holds(K_NEW) && undo_calls == 0 && at(MG_BK_WIFI_SECTOR + wifi_cur) == 'n', "the new set and its record");
	CHECK(mg_bk_setup_owner_gen() != gen && journal() == 0, "the owner changed, the journal closed");
	boot();
	CHECK(holds(K_NEW) && at(MG_BK_WIFI_SECTOR + wifi_cur) == 'n', "and so they boot");
}

/* A failed commit whose Wi-Fi undo fails too leaves the old set beside the new record: the set proves nothing, and a
 * retry in that boot is refused with the journal's header and copies as they were; the next boot puts the old record
 * back, and the old set proves again. */
static void undo_failed(void)
{
	fresh();
	mgls_credentials_t o = cred(K_OLD, "old"), c = cred(K_NEW, "new"), d = cred(K_NEW, "dup");
	CHECK(ls_commit(NULL, &o) == 0 && wifi_cur == 1, "the first setup");
	erase_fault[1].n = 1;     /* the new set's slot */
	erase_fault[MG_BK_WIFI_SECTOR].skip = 1;   /* the record's other copy, at the undo */
	erase_fault[MG_BK_WIFI_SECTOR].n = 1;
	int resets = proof_resets;
	uint32_t gen = mg_bk_setup_owner_gen();
	CHECK(ls_commit(NULL, &c) != 0 && undo_calls == 1, "the commit failed, its undo too");
	CHECK(holds(K_OLD) && at(MG_BK_WIFI_SECTOR) == 'n', "the old set, the new record");
	CHECK(proves_nothing() && proof_resets > resets && mg_bk_setup_owner_gen() != gen, "the set proves nothing");
	CHECK(mg_bk_setup_journal_open() && journal() == 1, "the journal stays open");
	CHECK(ls_commit(NULL, &d) != 0 && journal() == 1 && at(J_COPY) == 'A' && at(J_COPY + 1) == 'o',
	      "a retry is refused, the copies kept");
	CHECK(at(MG_BK_WIFI_SECTOR) == 'n', "and touches nothing");
	boot();
	CHECK(holds(K_OLD) && at(MG_BK_WIFI_SECTOR) == 'A' && at(MG_BK_WIFI_SECTOR + 1) == 'o' && journal() == 0,
	      "the boot put the old record back");
	uint8_t k[32];
	CHECK(mg_bk_setup_proof_key(k), "the old set proves again");
}

/* A store that can't be read when a commit fails: whose set stands isn't known, so nothing is undone, the owner
 * changes, the connected central's proof ends, and the journal waits; a boot that still can't read it keeps Wi-Fi off,
 * offers no Wi-Fi step and refuses a setup, the first that can settles it. */
static void unreadable(void)
{
	fresh();
	mgls_credentials_t o = cred(K_OLD, "old"), c = cred(K_NEW, "new");
	CHECK(ls_commit(NULL, &o) == 0, "the first setup");
	read_fail = 1u << 0 | 1u << 1;   /* both slots of the store */
	boot();
	CHECK(mg_bk_set_up() && !mg_bk_setup_journal_open(), "unreadable: set up, no journal");
	uint32_t gen = mg_bk_setup_owner_gen();
	int resets = proof_resets;
	CHECK(ls_commit(NULL, &c) != 0, "the commit failed");
	CHECK(undo_calls == 0 && journal() == 1, "nothing undone, the journal kept");
	CHECK(mg_bk_setup_owner_gen() != gen && proof_resets > resets, "the owner changed, the proof ended");
	boot();
	CHECK(mg_bk_setup_journal_open() && s_cfg.wifi == MGLS_WIFI_NONE, "still unreadable: Wi-Fi stays off");
	CHECK(ls_commit(NULL, &c) != 0 && journal() == 1 && at(J_COPY) == 'A' && at(J_COPY + 1) == 'o',
	      "a setup in that boot is refused, the journal kept");
	read_fail = 0;
	boot();
	CHECK(!mg_bk_setup_journal_open() && journal() == 0, "readable: the journal settled");
	CHECK(holds(K_OLD) && at(MG_BK_WIFI_SECTOR) == 'A' && at(MG_BK_WIFI_SECTOR + 1) == 'o',
	      "the old set with its own record");
}

/* A boot that can't settle an open journal beside a readable set (the journal's header can't be read, or the saved Wi-Fi
 * record won't go back): the set proves nothing, as the failed commit left it, until a boot settles the journal. */
static void boot_unsettled(void)
{
	fresh();
	mgls_credentials_t o = cred(K_OLD, "old"), c = cred(K_NEW, "new");
	uint8_t k[32];
	CHECK(ls_commit(NULL, &o) == 0, "the first setup");
	erase_fault[1].n = 1;     /* the new set's slot */
	erase_fault[MG_BK_WIFI_SECTOR].skip = 1;   /* the record's other copy, at the undo */
	erase_fault[MG_BK_WIFI_SECTOR].n = 1;
	CHECK(ls_commit(NULL, &c) != 0 && mg_bk_setup_journal_open(), "a failed commit left its journal open");
	read_fail = 1u << J_HEAD;
	boot();
	CHECK(mg_bk_setup_journal_open() && holds(K_OLD) && proves_nothing(),
	      "a boot that can't read the journal's header: the set proves nothing");
	read_fail = 0;
	erase_fault[MG_BK_WIFI_SECTOR].n = 1;   /* the copy back over the record */
	boot();
	CHECK(mg_bk_setup_journal_open() && holds(K_OLD) && proves_nothing(), "one whose copy back fails: the same");
	boot();
	CHECK(!mg_bk_setup_journal_open() && at(MG_BK_WIFI_SECTOR) == 'A' && mg_bk_setup_proof_key(k),
	      "the boot that settles it: the old set with its own record proves again");
}

/* Two sets on flash (a commit whose old slot's erase and take-back both failed, the old slot's erase failing at every
 * load since) and a Forget whose erases fail: its zeros go into both slots, so the older set doesn't come forward, now
 * or after a restart. */
static void forget_two_sets(void)
{
	fresh();
	mgls_credentials_t o = cred(K_OLD, "old"), c = cred(K_NEW, "new");
	CHECK(ls_commit(NULL, &o) == 0, "the first setup");
	erase_fault[0].n = 100;   /* the old set's slot, from now on */
	erase_fault[1].skip = 1;  /* the new set's slot: its erase works, the take-back's doesn't */
	erase_fault[1].n = 1;
	CHECK(ls_commit(NULL, &c) == 0 && holds(K_NEW), "the new set stands, the old one beside it");
	erase_fault[1].n = 100;
	int forgets = endpoint_forgets;
	CHECK(mg_bk_setup_forget() == 0 && !mg_bk_set_up() && endpoint_forgets == forgets + 1,
	      "a Forget whose erases fail: zeros in both slots, no set");
	boot();
	CHECK(!mg_bk_set_up(), "and none comes forward after a restart");
	memset(erase_fault, 0, sizeof(erase_fault));
}

/* A Wi-Fi record that didn't load at boot isn't an empty one: Link setup offers no Wi-Fi step, and a commit loads it
 * again and is refused without it, storing no set (a first setup's would have no node id saved, a re-setup's would
 * keep the old record), until a load gets it. */
static void record_unloaded(void)
{
	fresh();
	mgls_credentials_t o = cred(K_OLD, "old"), c = cred(K_NEW, NULL);
	c.flags |= MGLS_CRED_WIFI_SKIPPED;
	load_fails = 2;
	boot();
	CHECK(!wifi_record && s_cfg.wifi == MGLS_WIFI_NONE, "the record didn't load: no Wi-Fi step");
	CHECK(ls_commit(NULL, &c) != 0 && load_fails == 0 && !mg_bk_set_up() && journal() == 0 && at(MG_BK_WIFI_SECTOR) == 'A',
	      "a first setup's commit loads it again, fails, and is refused: no set, the record as it was");
	CHECK(ls_commit(NULL, &c) == 0 && holds(K_NEW) && at(MG_BK_WIFI_SECTOR + wifi_cur) == '-',
	      "the next commit loads it: the set with its record");

	fresh();
	CHECK(ls_commit(NULL, &o) == 0, "the first setup");
	load_fails = 2;
	boot();
	CHECK(ls_commit(NULL, &c) != 0 && holds(K_OLD) && at(MG_BK_WIFI_SECTOR + wifi_cur) == 'o' && journal() == 0,
	      "a re-setup's commit without the record: refused, the old set with its own record");
}

/* A Forget whose erase fails programs the set's slot to zeros: no set, now or after a boot. One that can't write
 * either says so: the set stands proving nothing and keeps its node id (a refused refresh unpairs it once it proves
 * again, after a restart), until an erase or a new setup gets through. */
static void forget_failed(void)
{
	fresh();
	mgls_credentials_t o = cred(K_OLD, "old");
	uint8_t k[32];
	CHECK(ls_commit(NULL, &o) == 0, "the first setup");
	erase_fault[0].n = 1;   /* the set's slot, once (the load after the zeros erases it) */
	CHECK(mg_bk_setup_forget() == 0 && !mg_bk_set_up() && endpoint_forgets == 1, "the zeros forgot it");
	boot();
	CHECK(!mg_bk_set_up(), "and so it boots");

	CHECK(ls_commit(NULL, &o) == 0, "set up again");
	erase_fault[0].n = 1;
	write_fail = 1u << 0;
	int forgets = endpoint_forgets;
	CHECK(mg_bk_setup_forget() < 0, "the Forget failed");
	CHECK(mg_bk_set_up() && holds(K_OLD) && proves_nothing(), "the set stands and proves nothing");
	CHECK(endpoint_forgets == forgets, "its node id stays");
	write_fail = 0;
	boot();
	CHECK(holds(K_OLD) && mg_bk_setup_proof_key(k), "after a restart it proves again, its node id kept");
	CHECK(mg_bk_setup_forget() == 0 && !mg_bk_set_up() && endpoint_forgets == forgets + 1, "the next Forget erased it");
	CHECK(ls_commit(NULL, &o) == 0 && mg_bk_setup_proof_key(k), "a new setup proves again");
}

/* The record in use holds no network ('-') and nothing would put one back: the journal closed, its copies gone. */
static bool no_network(void)
{
	uint8_t cur = at(MG_BK_WIFI_SECTOR + wifi_cur);
	return (cur == '-' || cur == 0xFF) && journal() == 0 && at(J_COPY) == 0xFF && at(J_COPY + 1) == 0xFF;
}

static const uint8_t K_3[32] = {0x33, 0x33, 0x33, 0x33};

/* The card's record (sector 14) names no one when blank (an image that never ran) or holding anything but a whole
 * record: the card goes, once, and the record names the set that stands; a settings record from before owners were
 * kept is no one's known either: the settings go once. One that can't be read decides nothing for the card and is never
 * written: the storage holds the card, and it's tried again until it reads. */
static void owner_record(void)
{
	memset(flash, 0xFF, sizeof(flash));
	memset(&set_flash, 0, sizeof(set_flash));
	set_flash.volume = 50;
	settings_forgets = card_wipes = 0;
	boot();
	CHECK(settings_forgets == 1 && card_wipes == 1 && mg_bk_setup_card_due() == 0 && set_ram.volume == 60 &&
		      set_flash.owner.kind == MG_OWNER_NONE,
	      "a blank card record and an older settings record: the card and the settings go once, no one's now");
	boot();
	CHECK(settings_forgets == 1 && card_wipes == 1, "and only once");
	put(O_SECTOR, 0x5A);
	boot();
	CHECK(settings_forgets == 1 && card_wipes == 2 && mg_bk_setup_card_due() == 0,
	      "a card record that isn't whole names no one either: the card goes, the settings are their own record's");
	uint8_t rec[sizeof(orec_t)];
	memcpy(rec, flash + O_SECTOR * SECTOR, sizeof(rec));
	read_fail = 1u << O_SECTOR;
	int asks = storage_asks;
	boot();
	CHECK(settings_forgets == 1 && card_wipes == 2 && mg_bk_setup_card_due() == -1 && storage_asks == asks + 1 &&
		      !memcmp(rec, flash + O_SECTOR * SECTOR, sizeof(rec)),
	      "one that can't be read: nothing reset or written, the storage holds the card");
	mg_bk_setup_poll(1000);
	CHECK(settings_forgets == 1 && card_wipes == 2, "tried again while it still can't be read: the same");
	read_fail = 0;
	mg_bk_setup_poll(3000);
	CHECK(settings_forgets == 1 && card_wipes == 2 && mg_bk_setup_card_due() == 0,
	      "it reads again: still this owner's, nothing reset");
}

/* A commit that stood whose owner read afterward fails once: its settings go at the commit (its owner known from it),
 * the storage holds the card at once (nobody uses the former owner's files), and it's tried again until the set
 * reads: then the card goes. */
static void late_read_failure(void)
{
	fresh();
	mgls_credentials_t o = cred(K_OLD, "old"), c = cred(K_NEW, "new");
	CHECK(ls_commit(NULL, &o) == 0, "the first setup");
	int asks = storage_asks, wipes = card_wipes, settings = settings_forgets;
	k_read_fails = true;
	CHECK(ls_commit(NULL, &c) == 0, "a re-setup that stood, its owner read failing after it");
	k_read_fails = false;
	CHECK(storage_asks == asks + 1 && mg_bk_setup_card_due() == -1 && card_wipes == wipes &&
		      settings_forgets == settings + 1,
	      "the settings go with the commit's own owner; the card undecided, held at once, not formatted on a guess");
	uint32_t seq = mg_bk_setup_seq();
	now_ms = 1000;
	failed_read_ms = 3000;   /* a read that fails by timeout */
	mg_bk_setup_poll(now_ms);
	int r = reads;
	mg_bk_setup_poll(now_ms + 500);
	CHECK(reads == r, "the next retry counted from the end of a slow failing one, not its start");
	failed_read_ms = 0;
	read_fail = 0;
	CHECK(seq && mg_bk_setup_seq() == seq && mg_bk_setup_store_pair("access2", "refresh2", seq) == 0,
	      "a retry leaves a loaded set as it is: a token refresh read before it is still saved");
	mg_bk_setup_poll(now_ms + 1000);
	CHECK(holds(K_NEW) && card_wipes == wipes + 1 && settings_forgets == settings + 1 && mg_bk_setup_card_due() == 0,
	      "tried again once it reads: the former owner's card and settings go");

	/* a spell already pending (the record unreadable once), the storage's own check settles it as A's card, then B
	 * commits and its owner read fails: the commit holds the card again */
	fresh();
	CHECK(ls_commit(NULL, &o) == 0, "the first setup");
	read_fault[O_SECTOR].n = 1;
	boot();
	CHECK(s_owner_pending && !held && mg_bk_setup_card_due() == 0,
	      "a retry pending, the storage's own check found A's card: released");
	k_read_fails = true;
	CHECK(ls_commit(NULL, &c) == 0, "B's re-setup, its owner read failing");
	k_read_fails = false;
	CHECK(held && mg_bk_setup_card_due() == -1, "the card held again, though a retry was already pending");
	read_fail = 0;
	mg_bk_setup_poll(9000);
	CHECK(!held && mg_bk_setup_card_due() == 0 && holds(K_NEW), "decided: B's card");
}

/* #674's timing: a re-setup's settings go back to their defaults before ls_commit returns (the core then sends
 * auth_ok), and what the new owner's phone writes right after stays, through the reconcile and a restart: the commit
 * knows its new owner, and a settings write is stored with its owner. So whatever the owner reads afterward do (fail
 * once, the card record unreadable), and when the defaults' own write didn't take. */
static void early_writes(void)
{
	mgls_credentials_t o = cred(K_OLD, "old"), c = cred(K_NEW, "new");
	for (int v = 0; v < 4; v++) {
		fresh();
		CHECK(ls_commit(NULL, &o) == 0, "the first setup");
		phone_sets_volume(30);   /* the former owner's level */
		int settings = settings_forgets;
		k_read_fails = v == 1;   /* the owner read after the commit fails */
		read_fail = v == 2 ? 1u << O_SECTOR : 0;   /* the card's record can't be read */
		settings_fail = v == 3;   /* the defaults' write doesn't take */
		CHECK(ls_commit(NULL, &c) == 0, "a re-setup: auth_ok goes out");
		k_read_fails = false;
		settings_fail = 0;
		CHECK(settings_forgets == settings + 1 && set_ram.volume == 60, "the former owner's level gone before it");
		phone_sets_volume(45);   /* the new owner's phone, right after auth_ok */
		read_fail = 0;
		now_ms += 5000;
		mg_bk_setup_poll(now_ms);   /* the reconcile (a retry when it couldn't decide) */
		(void)storage();
		CHECK(holds(K_NEW) && set_ram.volume == 45 && settings_forgets == settings + 1 && !s_owner_pending,
		      v == 0 ? "the reconcile keeps the new owner's write"
		      : v == 1 ? "a failed owner read's retry keeps it"
		      : v == 2 ? "an unreadable card record's retry keeps it"
			       : "defaults that didn't take: the new owner's write stores the settings as theirs");
		boot();
		CHECK(set_ram.volume == 45 && settings_forgets == settings + 1 && mg_bk_setup_card_due() == 0,
		      "and a restart keeps it");
	}
}

/* A settings copy that can't be read is unknown, as the owner record is: nothing is decided, reset or written while it
 * lasts, and the retry reads both copies again. The case: a re-setup whose defaults' write doesn't take, the new
 * owner's first write that does, then a boot that can't read that copy. */
static void settings_unreadable_load(void)
{
	fresh();
	mgls_credentials_t o = cred(K_OLD, "old"), c = cred(K_NEW, "new");
	CHECK(ls_commit(NULL, &o) == 0, "the first setup");
	phone_sets_volume(30);
	settings_fail = 1;
	CHECK(ls_commit(NULL, &c) == 0 && set_ram.volume == 60, "B's re-setup, its defaults' write not taking");
	settings_fail = 0;
	phone_sets_volume(45);   /* B's first write: stored */
	int settings = settings_forgets, reloads = settings_reloads;
	settings_unreadable = true;
	boot();
	CHECK(set_ram.owner.kind == MG_OWNER_UNREADABLE && set_flash.volume == 45 && settings_forgets == settings &&
		      settings_reloads == reloads + 1 && s_owner_pending && mg_bk_setup_card_due() == 0,
	      "a copy that can't be read: unknown, read again once, nothing reset or written, held (the card is its own)");
	phone_sets_volume(50);
	CHECK(set_flash.volume == 45 && set_ram.volume == 50,
	      "a write meanwhile is applied, not stored over a copy that may be the newest");
	CHECK(mg_bk_setup_reset() == -2 && holds(K_NEW), "nor is a reset recorded: refused");
	now_ms += 2000;
	mg_bk_setup_poll(now_ms);
	CHECK(settings_reloads == reloads + 2 && settings_forgets == settings && set_flash.volume == 45 &&
		      set_ram.volume == 50,
	      "tried again while it still can't be read: the same, the level set meanwhile kept");
	settings_unreadable = false;
	now_ms += 2000;
	mg_bk_setup_poll(now_ms);
	CHECK(set_ram.volume == 45 && settings_forgets == settings && !s_owner_pending,
	      "both read: B's own level, nothing reset");

	/* unknown again, a re-setup's journal left open: the S1 reset and the app's clear are refused before anything
	 * changes, the journal included */
	settings_unreadable = true;
	boot();
	erase_fault[J_HEAD].skip = 1;   /* the re-setup's journal end's erase fails once */
	erase_fault[J_HEAD].n = 1;
	mgls_credentials_t t = cred(K_3, "third");
	CHECK(ls_commit(NULL, &t) == 0 && journal() == 1 && mg_bk_setup_journal_open(), "a re-setup, its journal open");
	CHECK(mg_bk_setup_reset() == -2 && mg_bk_setup_clear(true) == -2 && holds(K_3) && journal() == 1 &&
		      mg_bk_setup_journal_open() && network_forgets == 0,
	      "the S1 reset and the app's clear refused before anything changes: the journal still open");
	settings_unreadable = false;
}

/* A set the boot couldn't load (a slot's read failed) stays unreadable until loaded again: a retry loads it as a boot
 * does, so once reads recover the owner is found, the card and the settings as they were. */
static void boot_unreadable_set(void)
{
	fresh();
	mgls_credentials_t o = cred(K_OLD, "old");
	CHECK(ls_commit(NULL, &o) == 0, "the first setup");
	int wipes = card_wipes, settings = settings_forgets;
	char id[40];
	read_fault[0].n = 1;   /* the boot's load of slot 0 */
	boot();
	CHECK(!holds(K_OLD) && mg_bk_setup_card_due() == -1 && held, "the boot couldn't load the set: the card held");
	CHECK(mg_bk_setup_stored_node_id(id, sizeof(id)) == -1, "its flags unknown: no id, not one that names none (-1)");
	mg_bk_setup_poll(1000);
	CHECK(holds(K_OLD) && mg_bk_setup_card_due() == 0 && !s_owner_pending && card_wipes == wipes &&
		      settings_forgets == settings,
	      "a retry loads it: the same owner, nothing reset");
	CHECK(mg_bk_setup_stored_node_id(id, sizeof(id)) == -2, "read: a set that names none (-2)");

	/* not set up, the boot's load failing once: it counts as set up meanwhile; the retry's load finds no set, and the
	 * eyes and the advert are told */
	fresh();
	read_fault[0].n = 1;
	boot();
	CHECK(mg_bk_set_up() && s_owner_pending, "a store the boot couldn't read counts as set up");
	CHECK(mg_bk_setup_stored_node_id(id, sizeof(id)) == -1, "but names no id it could know (-1)");
	int links = link_changes, advs = adv_refreshes;
	mg_bk_setup_poll(1000);
	CHECK(!mg_bk_set_up() && link_changes == links + 1 && adv_refreshes == advs + 1,
	      "the retry's load finds no set: the eyes and the advert say not set up");
	CHECK(mg_bk_setup_stored_node_id(id, sizeof(id)) == -1, "no set: -1");
}

/* The S1 hold's reset: every saved network, then the set and its endpoints, as the ESP32's reset; the owner's settings
 * and card follow the set that stands (none). Networks that don't go, or a journal that won't close, stop it with the
 * set as it was. A restart before the card is formatted, or a storage that didn't start, leaves the card another
 * owner's, formatted when the storage starts. A set that can't be read decides nothing. */
static void reset(void)
{
	fresh();
	mgls_credentials_t o = cred(K_OLD, "old"), c = cred(K_NEW, "new");
	CHECK(ls_commit(NULL, &o) == 0, "the first setup");
	uint32_t gen = mg_bk_setup_owner_gen();
	int networks = network_forgets, wipes = card_wipes, settings = settings_forgets, live = live_forgets;
	CHECK(mg_bk_setup_reset() == 0 && !mg_bk_set_up(), "the reset forgot the set");
	CHECK(network_forgets == networks + 1 && card_wipes == wipes + 1 && settings_forgets == settings + 1 &&
		      live_forgets == live + 1 && endpoint_forgets == 1,
	      "the networks, the card's files, the settings, the endpoints");
	CHECK(set_up_at_network_forget && !set_up_at_card_wipe && mg_bk_setup_card_due() == 0,
	      "the networks while the set stood, the card once it had gone");
	CHECK(mg_bk_setup_owner_gen() != gen && no_network(), "the owner changed, no network left");

	CHECK(ls_commit(NULL, &o) == 0, "set up again");
	card_later = 1;
	wipes = card_wipes;
	CHECK(mg_bk_setup_reset() == 0 && card_wipes == wipes && mg_bk_setup_card_due() == 1,
	      "a reset whose card isn't formatted yet");
	boot();
	CHECK(mg_bk_setup_card_due() == 1, "a restart: still another owner's card");
	CHECK(storage() == 1 && mg_bk_setup_card_due() == 0, "formatted when the storage starts");
	card_later = 0;

	CHECK(ls_commit(NULL, &o) == 0, "set up again");
	phone_sets_volume(33);   /* the owner's own level */
	mg_owner_t mine = set_ram.owner;
	network_fail = 1;
	wipes = card_wipes, settings = settings_forgets;
	CHECK(mg_bk_setup_reset() == -2 && holds(K_OLD) && card_wipes == wipes && settings_forgets == settings &&
		      mg_bk_setup_card_due() == 0,
	      "networks that don't go: the set, the card and the settings stay");
	network_fail = 0;
	CHECK(!memcmp(&set_flash.owner, &mine, sizeof(mine)) && set_flash.volume == 33,
	      "the settings' owner rolled back with the card's");
	boot();
	CHECK(set_ram.volume == 33 && settings_forgets == settings && mg_bk_setup_card_due() == 0,
	      "a restart keeps the owner's settings and card");
	network_fail = 1;
	settings_fail_on_rollback = true;
	CHECK(mg_bk_setup_reset() == -2 && holds(K_OLD) && set_ram.volume == 33 &&
		      !memcmp(&set_ram.owner, &mine, sizeof(mine)),
	      "a settings rollback that doesn't take: the RAM owner restored");
	network_fail = settings_fail = 0;
	settings_fail_on_rollback = false;
	boot();
	CHECK(set_flash.owner.kind == MG_OWNER_SET && set_ram.volume == 60 && settings_forgets == settings + 1,
	      "fail-closed: the reset stayed recorded, so the next boot resets the settings");
	settings = settings_forgets;

	erase_fault[J_HEAD].skip = 1;   /* the re-setup's header erase at its start; its end's and the reset's fail */
	erase_fault[J_HEAD].n = 2;
	CHECK(ls_commit(NULL, &c) == 0 && journal() == 1, "a re-setup that stood, its journal left open");
	wipes = card_wipes;
	CHECK(mg_bk_setup_reset() == -2 && holds(K_NEW) && card_wipes == wipes,
	      "a journal that won't close: the reset stops, the set stays");
	CHECK(mg_bk_setup_reset() == 0 && !mg_bk_set_up() && journal() == 0 && card_wipes == wipes + 1,
	      "it closes: the reset goes, the card with it");

	CHECK(ls_commit(NULL, &o) == 0, "set up again");
	write_fail = 1u << O_SECTOR;
	networks = network_forgets, wipes = card_wipes;
	CHECK(mg_bk_setup_reset() == -2 && holds(K_OLD) && network_forgets == networks && card_wipes == wipes,
	      "the reset can't be recorded: refused, the set and the networks stay");
	write_fail = 0;

	/* (that refusal left the card record erased, fail-closed and logged: the card is formatted for the owner) */
	CHECK(storage() == 1 && mg_bk_setup_card_due() == 0, "the card formatted, its owner recorded");

	/* the card's mark taking but its read-back failing (a valid reset on flash): the card record goes back once, so
	 * the owner's card isn't formatted after "Reset not done" */
	phone_sets_volume(36);
	mg_owner_t mine2 = set_ram.owner;
	read_fault[O_SECTOR].skip = 1;   /* owner_reset_mark's read of the record, then the mark's read-back fails */
	read_fault[O_SECTOR].n = 1;
	wipes = card_wipes;
	CHECK(mg_bk_setup_reset() == -2 && holds(K_OLD) && mg_bk_setup_card_due() == 0 && card_wipes == wipes &&
		      !memcmp(&set_flash.owner, &mine2, sizeof(mine2)),
	      "a card mark whose read-back fails: the card record and the settings' owner go back");
	boot();
	CHECK(mg_bk_setup_card_due() == 0 && card_wipes == wipes && set_ram.volume == 36,
	      "a restart: the owner's card and settings stay");

	/* not set up, the card and the settings no one's: the reset still clears what was put there meanwhile */
	CHECK(mg_bk_setup_reset() == 0 && !mg_bk_set_up(), "reset");
	settings = settings_forgets, wipes = card_wipes;
	CHECK(mg_bk_setup_card_due() == 0, "the card no one's");
	CHECK(mg_bk_setup_reset() == 0 && settings_forgets == settings + 1 && card_wipes == wipes + 1 &&
		      mg_bk_setup_card_due() == 0,
	      "a reset with no set: the settings and the card go all the same");
	card_later = 1;
	wipes = card_wipes;
	CHECK(mg_bk_setup_reset() == 0 && card_wipes == wipes && mg_bk_setup_card_due() == 1, "one not formatted yet");
	boot();
	CHECK(mg_bk_setup_card_due() == 1 && storage() == 1, "a restart: still due, formatted when the storage starts");
	card_later = 0;

	CHECK(ls_commit(NULL, &o) == 0, "set up again");
	read_fail = 1u << 0 | 1u << 1;
	settings = settings_forgets, wipes = card_wipes;
	boot();
	CHECK(mg_bk_setup_card_due() == -1 && settings_forgets == settings && card_wipes == wipes,
	      "a set that can't be read: whose card it is isn't known, nothing is reset");
	read_fail = 0;
	CHECK(mg_bk_setup_reset() == 0 && !mg_bk_set_up() && card_wipes == wipes + 1 && settings_forgets == settings + 1,
	      "a reset once it reads: the card and the settings go");
}

/* A journal a successful commit couldn't close (its header's erase failed) holds the networks from before it: the S1
 * reset and the app's clear end it with the networks, so no boot puts them back. A record that didn't load at boot is
 * erased in place: the reset and the clear still go. */
static void reset_leaves_no_network(void)
{
	for (int clear = 0; clear < 2; clear++) {
		fresh();
		mgls_credentials_t o = cred(K_OLD, "old");
		CHECK(ls_commit(NULL, &o) == 0, "the first setup");
		erase_fault[J_HEAD].skip = 1;   /* the header's erase at the journal's end, once */
		erase_fault[J_HEAD].n = 1;
		mgls_credentials_t c = cred(K_NEW, "new");
		CHECK(ls_commit(NULL, &c) == 0 && mg_bk_setup_journal_open() && journal() == 1,
		      "a re-setup that stood, its journal left open");
		CHECK((clear ? mg_bk_setup_clear(true) : mg_bk_setup_reset()) == 0 && !mg_bk_set_up(),
		      clear ? "the app's clear" : "the S1 reset");
		CHECK(no_network() && !mg_bk_setup_journal_open(), "no network, and the journal's copies gone");
		boot();
		CHECK(no_network() && !mg_bk_set_up(), "none comes back at the next boot");
	}
	for (int clear = 0; clear < 2; clear++) {
		fresh();
		mgls_credentials_t o = cred(K_OLD, "old");
		CHECK(ls_commit(NULL, &o) == 0, "the first setup");
		load_fails = 2;
		boot();
		CHECK(!wifi_record && mg_bk_set_up(), "the record didn't load");
		CHECK((clear ? mg_bk_setup_clear(true) : mg_bk_setup_reset()) == 0 && !mg_bk_set_up(),
		      clear ? "the app's clear still goes" : "the S1 reset still goes");
		CHECK(at(MG_BK_WIFI_SECTOR) == 0xFF && at(MG_BK_WIFI_SECTOR + 1) == 0xFF, "the record erased in place");
	}
}

/* Every unpair wipes the card's files and the settings as the reset does, as the ESP32's owner-data wipe: a Forget
 * (Muse's unpair, a revoked refresh, mg.clear) and Link setup's unpair keep the networks; the app's clear forgets them
 * too. The owner's data follows the set, so it goes once the set has. A journal left open closes first, so no boot
 * puts its old networks back or mistakes the unpair for an undone commit; one that won't close stops the unpair with
 * the set as it was. With no set there's no owner's data to wipe. */
static void unpairs(void)
{
	uint8_t k[32];
	fresh();
	mgls_credentials_t o = cred(K_OLD, "old"), c = cred(K_NEW, "new"), t = cred(K_3, "third");
	CHECK(ls_commit(NULL, &o) == 0, "the first setup");
	int resets = proof_resets, forgets = endpoint_forgets, wipes = card_wipes, settings = settings_forgets;
	CHECK(mg_bk_setup_forget() == 0 && !mg_bk_set_up() && proof_resets > resets && endpoint_forgets == forgets + 1,
	      "a Forget unpaired it");
	CHECK(card_wipes == wipes + 1 && settings_forgets == settings + 1 && !set_up_at_card_wipe && network_forgets == 0,
	      "the card and the settings go once the set has; the networks stay");

	CHECK(ls_commit(NULL, &o) == 0, "set up again");
	wipes = card_wipes;
	CHECK(ls_erase(NULL) == 0 && !mg_bk_set_up() && card_wipes == wipes + 1 && network_forgets == 0,
	      "Link setup's unpair: the same");

	CHECK(ls_commit(NULL, &o) == 0, "set up again");
	wipes = card_wipes;
	CHECK(mg_bk_setup_clear(true) == 0 && !mg_bk_set_up() && network_forgets == 1 && set_up_at_network_forget &&
		      card_wipes == wipes + 1,
	      "the app's clear: the networks, the set, then the card");

	wipes = card_wipes, settings = settings_forgets;
	CHECK(mg_bk_setup_forget() == 0 && card_wipes == wipes && settings_forgets == settings,
	      "an unpair with no set has no owner's data to wipe");

	CHECK(ls_commit(NULL, &o) == 0, "set up again");
	erase_fault[J_HEAD].skip = 1;
	erase_fault[J_HEAD].n = 3;
	CHECK(ls_commit(NULL, &c) == 0 && journal() == 1, "a re-setup that stood, its journal left open");
	CHECK(mg_bk_setup_forget() == -2 && holds(K_NEW) && mg_bk_setup_proof_key(k),
	      "a journal that won't close: the Forget changes nothing, the set still proves");
	CHECK(ls_erase(NULL) != 0 && holds(K_NEW), "nor does Link setup's unpair");
	CHECK(mg_bk_setup_forget() == 0 && journal() == 0 && !mg_bk_set_up(), "it closes: the unpair goes");

	/* the re-setup's card wipe not done yet, an unpair, a restart before the storage formats: the journal is gone, so
	 * no boot takes the unpair for an undone re-setup; the card stays another owner's whoever sets it up next */
	CHECK(ls_commit(NULL, &o) == 0, "set up again");
	erase_fault[J_HEAD].skip = 1;
	erase_fault[J_HEAD].n = 1;
	card_later = 1;
	CHECK(ls_commit(NULL, &c) == 0 && journal() == 1 && mg_bk_setup_card_due() == 1,
	      "a re-setup that stood, its journal left open, its card not formatted yet");
	CHECK(mg_bk_setup_forget() == 0 && !mg_bk_set_up() && journal() == 0 && !mg_bk_setup_journal_open() &&
		      at(J_COPY) == 0xFF,
	      "an unpair closes the journal first");
	boot();
	CHECK(at(MG_BK_WIFI_SECTOR + wifi_cur) == 'n' && mg_bk_setup_card_due() == 1,
	      "a restart: the networks it kept stay, the card still another owner's");
	CHECK(ls_commit(NULL, &t) == 0 && mg_bk_setup_card_due() == 1, "set up by someone else");
	CHECK(storage() == 1 && mg_bk_setup_card_due() == 0, "the card formatted for them when the storage starts");
	card_later = 0;
}

/* A first setup clears what was put on the card or set before it, as the ESP32's first setup does: the settings at once
 * and the card once the storage has formatted it, both following the set that stands. A restart before the format
 * leaves the card due; a record that won't take resets the settings again at every boot and leaves the card due; a
 * first setup that fails changes nothing. */
static void first_setup(void)
{
	fresh();
	mgls_credentials_t o = cred(K_OLD, "old");
	CHECK(!mg_bk_set_up() && mg_bk_setup_card_due() == 0, "not set up: the card no one's, as recorded");
	CHECK(ls_commit(NULL, &o) == 0 && holds(K_OLD), "the first setup");
	CHECK(card_wipes == 1 && settings_forgets == 1 && live_forgets == 1 && set_up_at_card_wipe &&
		      mg_bk_setup_card_due() == 0,
	      "the card's files and the settings go once the set stands");

	fresh();
	card_later = 1;
	CHECK(ls_commit(NULL, &o) == 0 && card_wipes == 0 && mg_bk_setup_card_due() == 1, "its card not formatted yet");
	boot();
	CHECK(mg_bk_setup_card_due() == 1 && settings_forgets == 1, "a restart: still due, the settings not reset again");
	CHECK(storage() == 1 && mg_bk_setup_card_due() == 0, "formatted when the storage starts");
	card_later = 0;

	fresh();
	write_fail = 1u << O_SECTOR;
	CHECK(ls_commit(NULL, &o) == 0 && holds(K_OLD) && settings_forgets == 1 && card_wipes == 1 &&
		      mg_bk_setup_card_due() == 1,
	      "a card record that won't take: the set stands, the settings reset, the card formatted but still due");
	boot();
	CHECK(settings_forgets == 1 && card_wipes == 2, "the next boot formats the card again, the settings stay");
	write_fail = 0;
	boot();
	CHECK(settings_forgets == 1 && card_wipes == 3 && mg_bk_setup_card_due() == 0, "until the record takes");
	boot();
	CHECK(settings_forgets == 1 && card_wipes == 3, "and then no more");

	fresh();
	settings_fail = 1;
	CHECK(ls_commit(NULL, &o) == 0 && settings_forgets == 1 && mg_bk_setup_card_due() == 0,
	      "settings whose defaults don't take: the card goes all the same");
	boot();
	CHECK(settings_forgets == 2, "the record doesn't name the set for them: the next boot resets them again");
	settings_fail = 0;
	boot();
	boot();
	CHECK(settings_forgets == 3, "until they take, then no more");

	fresh();
	erase_fault[0].n = erase_fault[1].n = 1;   /* the set's slots won't erase: the commit fails */
	CHECK(ls_commit(NULL, &o) != 0 && !mg_bk_set_up(), "a first setup that fails");
	memset(erase_fault, 0, sizeof(erase_fault));
	CHECK(card_wipes == 0 && settings_forgets == 0 && mg_bk_setup_card_due() == 0, "keeps the card and the settings");
}

/* A committed re-setup is an owner change too, as on the ESP32: the former owner's settings and card go once the new
 * set stands. One the old set survives changes nothing, wherever it stopped, the header's write included; a restart
 * after the new set stood does the card at the storage's start and the settings only if the record didn't name the new
 * set; one whose outcome can't be read decides nothing until a boot can. A reset after a boot that couldn't tell wipes
 * all the same. */
static void resetup(void)
{
	fresh();
	mgls_credentials_t o = cred(K_OLD, "old"), c = cred(K_NEW, "new");
	CHECK(ls_commit(NULL, &o) == 0, "the first setup");
	int wipes = card_wipes, settings = settings_forgets, live = live_forgets;
	CHECK(ls_commit(NULL, &c) == 0 && holds(K_NEW), "a re-setup");
	CHECK(card_wipes == wipes + 1 && settings_forgets == settings + 1 && live_forgets == live + 1 &&
		      set_up_at_card_wipe && mg_bk_setup_card_due() == 0,
	      "the former owner's card and settings go");

	wipes = card_wipes, settings = settings_forgets;
	erase_fault[0].n = erase_fault[1].n = 1;   /* the new set's slot won't erase: the commit fails, the old set stays */
	CHECK(ls_commit(NULL, &o) != 0 && holds(K_NEW), "a re-setup the old set survives");
	memset(erase_fault, 0, sizeof(erase_fault));
	write_fail = 1u << J_HEAD;   /* its journal's header can't be written: nothing else is */
	CHECK(ls_commit(NULL, &o) != 0 && holds(K_NEW), "one whose journal header didn't take");
	write_fail = 0;
	boot();
	CHECK(card_wipes == wipes && settings_forgets == settings && mg_bk_setup_card_due() == 0,
	      "the owner keeps the card and the settings, at a boot too");

	/* a power cut after the new set stood, before its journal closed and the card was formatted */
	erase_fault[J_HEAD].skip = 1;
	erase_fault[J_HEAD].n = 1;
	card_later = 1;
	CHECK(ls_commit(NULL, &o) == 0 && journal() == 1 && settings_forgets == settings + 1 &&
		      mg_bk_setup_card_due() == 1,
	      "a re-setup that stood, its journal left open, the settings reset, the card not formatted yet");
	boot();
	CHECK(holds(K_OLD) && journal() == 0 && settings_forgets == settings + 1 && mg_bk_setup_card_due() == 1,
	      "the boot: the new set stood, the settings not reset again, the card still due");
	CHECK(storage() == 1 && mg_bk_setup_card_due() == 0, "formatted when the storage starts");
	card_later = 0;

	/* a power cut before the record named the new set (it couldn't be written) */
	write_fail = 1u << O_SECTOR;
	settings = settings_forgets, wipes = card_wipes;
	CHECK(ls_commit(NULL, &c) == 0 && holds(K_NEW) && mg_bk_setup_card_due() == 1,
	      "a re-setup, its record not written");
	write_fail = 0;
	boot();
	CHECK(settings_forgets == settings + 1 && card_wipes == wipes + 2 && mg_bk_setup_card_due() == 0,
	      "the boot formats the card again, then records the set; the settings went once, with the commit");

	/* a re-setup whose outcome can't be read: nothing decided until a boot can tell; the old set back changes
	 * nothing */
	read_fail = 1u << 0 | 1u << 1;
	boot();
	settings = settings_forgets, wipes = card_wipes;
	CHECK(ls_commit(NULL, &o) != 0 && journal() == 1, "a re-setup whose store can't be read keeps its journal");
	CHECK(mg_bk_setup_card_due() == -1 && settings_forgets == settings && card_wipes == wipes, "nothing is decided");
	boot();
	CHECK(mg_bk_setup_card_due() == -1 && settings_forgets == settings, "a boot that still can't read it: the same");
	read_fail = 0;
	boot();
	CHECK(holds(K_NEW) && journal() == 0 && mg_bk_setup_card_due() == 0 && settings_forgets == settings &&
		      card_wipes == wipes,
	      "the old set back: its owner keeps the card and the settings");

	/* a boot that can't read the set, then a reset once it can: the card goes all the same */
	read_fail = 1u << 0 | 1u << 1;
	boot();
	read_fail = 0;
	CHECK(mg_bk_setup_reset() == 0 && !mg_bk_set_up() && card_wipes == wipes + 1 && mg_bk_setup_card_due() == 0,
	      "a reset after a boot that couldn't tell: the card goes");
}

/* A re-setup whose Wi-Fi step failed (wrong_password) keeps its session open for the phone's next try, and the app has
 * revoked the old pair by then: the old pair's refused refresh and Muse's unpair are held (nothing erased, no card
 * formatted, the session open); the try with the right password commits the new pair, and the old pair's refusal
 * and unpair change nothing after it. */
static void resetup_holds_old_pair(void)
{
	fresh();
	mgls_credentials_t o = cred_named(K_OLD, "old");
	CHECK(ls_commit(NULL, &o) == 0 && stored_access("access"), "the first setup");
	uint32_t gen = mg_bk_setup_owner_gen();
	int wipes = card_wipes, settings = settings_forgets, forgets = endpoint_forgets, drops = disconnects;
	CHECK(ph_pair(), "a re-setup: hello, the press, pairing_confirmed");
	CHECK(strstr(ph_provision("access-new", "wrong-pass"), "wifi_connecting") != NULL, "provision_v2 runs the step");
	CHECK(ph_joined(MG_WIFI_SETUP_WRONG_PASSWORD) && mg_bk_setup_open(), "wifi_failed (wrong_password): still open");
	CHECK(mg_bk_setup_revoke("refresh") == 2 && mg_bk_setup_unpaired(gen) == 2, "the refusal and the unpair are held");
	CHECK(holds(K_OLD) && stored_access("access") && card_wipes == wipes && settings_forgets == settings &&
		      endpoint_forgets == forgets && disconnects == drops && mg_bk_setup_open(),
	      "nothing erased or formatted, the session still open");
	CHECK(strstr(ph_provision("access-new", "right-pass"), "wifi_connecting") != NULL, "the next try on that session");
	CHECK(ph_joined(MG_WIFI_SETUP_JOINED), "joined: committed, auth_ok");
	CHECK(!mg_bk_setup_open() && stored_access("access-new") && !holds(K_OLD) && card_wipes == wipes + 1,
	      "the new pair stored, the card the new owner's");
	CHECK(mg_bk_setup_revoke("refresh") == 1 && mg_bk_setup_unpaired(gen) == 1 && stored_access("access-new"),
	      "the old pair's refusal and Muse's unpair change nothing after the commit");
	mg_bk_setup_disconnected();
}

/* The same session ending without a commit (the phone gone, or no next try in time): the stored pair goes back to the
 * usual rules, so the next refused refresh unpairs (the card's files go), and so does Muse's unpair. */
static void resetup_ends_uncommitted(void)
{
	for (int v = 0; v < 3; v++) {
		fresh();
		mgls_credentials_t o = cred_named(K_OLD, "old");
		CHECK(ls_commit(NULL, &o) == 0, "the first setup");
		uint32_t gen = mg_bk_setup_owner_gen();
		CHECK(ph_pair() && strstr(ph_provision("access-new", "wrong-pass"), "wifi_connecting") &&
			      ph_joined(MG_WIFI_SETUP_WRONG_PASSWORD),
		      "a re-setup's failed try");
		CHECK(mg_bk_setup_revoke("refresh") == 2 && mg_bk_setup_unpaired(gen) == 2 && holds(K_OLD), "held");
		if (v == 2) {
			for (int i = 0; i < 2 && mg_bk_setup_open(); i++) {
				now_ms += MGLS_PROVISIONING_MS;   /* no provision_v2 within the window after wifi_failed */
				ph_poll();
			}
		} else {
			mg_bk_setup_disconnected();
		}
		CHECK(!mg_bk_setup_open() && holds(K_OLD), v == 2 ? "no next try in time: ended" : "the phone left: ended");
		int wipes = card_wipes;
		CHECK((v == 1 ? mg_bk_setup_unpaired(gen) : mg_bk_setup_revoke("refresh")) == 0 && !mg_bk_set_up() &&
			      card_wipes == wipes + 1,
		      v == 1 ? "Muse's unpair goes now" : "the next refused refresh unpairs");
		mg_bk_setup_disconnected();
	}
}

/* A session nobody confirmed (a phone in range said hello; the prompt is up, no press) holds nothing up: the refused
 * refresh unpairs at once, as outside a session, and the session ends with the set. */
static void unconfirmed_holds_nothing(void)
{
	fresh();
	mgls_credentials_t o = cred_named(K_OLD, "old");
	CHECK(ls_commit(NULL, &o) == 0, "the first setup");
	CHECK(ph_hello(false) && mgls_session_active(&s_ls) && !mg_bk_setup_open(), "a hello, the prompt up: not held");
	int wipes = card_wipes;
	CHECK(mg_bk_setup_revoke("refresh") == 0 && !mg_bk_set_up() && card_wipes == wipes + 1 && !mgls_session_active(&s_ls),
	      "the refused refresh unpairs, and the session ends");
	mg_bk_setup_disconnected();
}

/* The node id the gadget goes by is the one its stored set names (mgls_stored_node_id with the set's flags), never
 * one derived from the address for a set that names none: link.register, the device session's credentials and the
 * token refresh name the gadget by it, and a commit saves it with its Wi-Fi record. */
static void stored_node_id(void)
{
	char id[40];
	fresh();
	CHECK(mg_bk_setup_stored_node_id(id, sizeof(id)) == -1 && !id[0], "not set up: no id (-1)");
	CHECK(ph_pair() && strstr(ph_provision("access-new", "pass"), "wifi_connecting") && ph_joined(MG_WIFI_SETUP_JOINED),
	      "set up by the core (its set names the derived id)");
	CHECK(mg_bk_setup_stored_node_id(id, sizeof(id)) == 13 && !strcmp(id, "gadget-040506") &&
		      !strcmp(saved_node, "gadget-040506"),
	      "the set's id, saved with its record");
	CHECK(mg_bk_setup_stored_node_id(id, 13) < 0, "a buffer it doesn't fit: none, never a cut one");
	mg_bk_setup_disconnected();

	mgls_credentials_t o = cred(K_OLD, "old");   /* a set from before the flags: it names no id */
	CHECK(ls_commit(NULL, &o) == 0 && mg_bk_setup_stored_node_id(id, sizeof(id)) == -2 && !saved_node[0],
	      "a set that names no id: none (-2), never the address's (nothing saved with the record either)");
	o.flags |= MGLS_CRED_OWN_NODE;   /* the board's own id, which this board doesn't configure */
	CHECK(ls_commit(NULL, &o) == 0 && mg_bk_setup_stored_node_id(id, sizeof(id)) < 0, "an own id the board has none of");
	o.flags = MGLS_CRED_SETUP_COMPLETE | MGLS_CRED_GADGET_NODE;
	CHECK(ls_commit(NULL, &o) == 0 && mg_bk_setup_stored_node_id(id, sizeof(id)) == 13, "the derived id's flag");
	erase_fault[0].n = erase_fault[1].n = 1;
	write_fail = 1u << 0 | 1u << 1;
	CHECK(mg_bk_setup_forget() < 0 && mg_bk_set_up() && mg_bk_setup_stored_node_id(id, sizeof(id)) == -1,
	      "a set that proves nothing (its erase failed): no id (-1)");
	write_fail = 0;
	memset(erase_fault, 0, sizeof(erase_fault));
}

/* A set from before the flags beside a Wi-Fi record an earlier image saved with the address's id: its pair is used
 * neither by fetch_vms nor by the refresh, and a refusal of it never unpairs, whatever the record says; the same set
 * with the id flag is used and unpaired as before. */
static void legacy_set_names_no_id(void)
{
	char access[64], refresh[64];
	fresh();
	mgls_credentials_t o = cred(K_OLD, "old");   /* no id flag: a version 1 store's set */
	CHECK(ls_commit(NULL, &o) == 0, "the legacy set");
	snprintf(saved_node, sizeof(saved_node), "gadget-040506");   /* the record kept the id an earlier image offered */
	int wipes = card_wipes;
	CHECK(mg_bk_setup_access_token(access, sizeof(access)) < 0 &&
		      mg_bk_setup_read_pair(access, sizeof(access), refresh, sizeof(refresh)) < 0,
	      "its pair isn't handed to fetch_vms or the refresh");
	CHECK(mg_bk_setup_revoke("refresh") == 1 && mg_bk_set_up() && card_wipes == wipes,
	      "a refusal of it unpairs nothing, checked where the unpair is decided");
	o.flags |= MGLS_CRED_GADGET_NODE;
	CHECK(ls_commit(NULL, &o) == 0 && mg_bk_setup_access_token(access, sizeof(access)) > 0 &&
		      mg_bk_setup_read_pair(access, sizeof(access), refresh, sizeof(refresh)) == 0,
	      "with the id flag: used");
	CHECK(mg_bk_setup_revoke("refresh") == 0 && !mg_bk_set_up(), "and unpaired by its refusal");
}

int main(void)
{
	header_that_stays();
	failed_save();
	take_back_failed();
	read_back_failed();
	undo_failed();
	unreadable();
	boot_unsettled();
	record_unloaded();
	forget_failed();
	forget_two_sets();
	owner_record();
	late_read_failure();
	early_writes();
	settings_unreadable_load();
	boot_unreadable_set();
	reset();
	reset_leaves_no_network();
	unpairs();
	first_setup();
	resetup();
	resetup_holds_old_pair();
	resetup_ends_uncommitted();
	unconfirmed_holds_nothing();
	stored_node_id();
	legacy_set_names_no_id();
	printf("%s setup records: %d checks, %d failed\n", fails ? "FAIL" : "PASS", checks, fails);
	return fails ? 1 : 0;
}
