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
 * Host checks for components/mg_wifi/core: the two-copy record store under power cuts at every write and unreadable
 * copies, its undo, older record versions, the backoff, the network name, password and kind checks, and the saved
 * networks.
 */
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "mg_wifi_core.h"

#define SECTOR 4096
static uint8_t flash[2][SECTOR];
static long budget = -1;   /* bytes the next writes may program before the "power cut" (-1: no limit) */
static int fail_erase;
static int fail_read;      /* a bit per copy whose reads fail */
static int fail_nth;       /* the read (1-based, counted in reads) that fails; 0: none */
static int reads;

static int slot(uint32_t addr)
{
	return addr == 0x1000 ? 0 : 1;
}

static int f_erase(void *ctx, uint32_t addr)
{
	(void)ctx;
	if (fail_erase) {
		return -1;
	}
	if (budget == 0) {
		return -1;
	}
	memset(flash[slot(addr)], 0xFF, SECTOR);
	return 0;
}

static int f_write(void *ctx, uint32_t addr, const void *data, uint32_t len)
{
	(void)ctx;
	const uint8_t *d = data;
	for (uint32_t i = 0; i < len; i++) {
		if (budget == 0) {
			return -1;
		}
		flash[slot(addr)][i] &= d[i];   /* NOR: bits only go to 0 */
		if (budget > 0) {
			budget--;
		}
	}
	return 0;
}

static int f_read(void *ctx, uint32_t addr, void *data, uint32_t len)
{
	(void)ctx;
	if ((fail_read & (1 << slot(addr))) || (fail_nth && ++reads == fail_nth)) {
		return -1;
	}
	memcpy(data, flash[slot(addr)], len);
	return 0;
}

static const mgw_flash_ops_t ops = {.addr = {0x1000, 0x2000}, .erase = f_erase, .write = f_write, .read = f_read};

static mgw_rec_t rec(const char *ssid, const char *host)
{
	mgw_rec_t r;
	memset(&r, 0, sizeof(r));
	if (ssid) {
		r.flags = MGW_F_NETWORK;
		snprintf(r.ssid, sizeof(r.ssid), "%s", ssid);
		snprintf(r.pass, sizeof(r.pass), "pass-of-%s", ssid);
	}
	snprintf(r.noise_host, sizeof(r.noise_host), "%s", host);
	return r;
}

static int failures;
#define CHECK(c)                                                                                                   \
	do {                                                                                                       \
		if (!(c)) {                                                                                        \
			fprintf(stderr, "FAIL %s:%d %s\n", __FILE__, __LINE__, #c);                                \
			failures++;                                                                                \
		}                                                                                                  \
	} while (0)

static void erased(void)
{
	memset(flash, 0xFF, sizeof(flash));
}

static void test_store(void)
{
	mgw_store_t st;
	mgw_rec_t out, a = rec("home", "a.example"), b = rec("office", "b.example");

	erased();
	CHECK(mgw_store_load(&st, &ops, &out) == 1 && out.flags == 0 && st.cur == -1);
	CHECK(mgw_store_save(&st, &a) == 0);
	CHECK(mgw_store_load(&st, &ops, &out) == 0 && !strcmp(out.ssid, "home"));
	CHECK(mgw_store_save(&st, &b) == 0);
	CHECK(mgw_store_load(&st, &ops, &out) == 0 && !strcmp(out.ssid, "office") && !strcmp(out.noise_host, "b.example"));
	/* undo right after a save: the copy before it is back, on a reload too */
	CHECK(mgw_store_save(&st, &a) == 0 && mgw_store_undo(&st) == 0);
	CHECK(mgw_store_load(&st, &ops, &out) == 0 && !strcmp(out.ssid, "office"));
	/* undo of the very first save: nothing stored */
	erased();
	(void)mgw_store_load(&st, &ops, &out);
	CHECK(mgw_store_save(&st, &a) == 0 && mgw_store_undo(&st) == 0);
	CHECK(mgw_store_load(&st, &ops, &out) == 1);
	/* erase both */
	CHECK(mgw_store_save(&st, &a) == 0 && mgw_store_save(&st, &b) == 0 && mgw_store_erase(&st) == 0);
	CHECK(mgw_store_load(&st, &ops, &out) == 1);
	/* a failed erase reports and keeps the old record */
	CHECK(mgw_store_save(&st, &a) == 0);
	fail_erase = 1;
	CHECK(mgw_store_save(&st, &b) != 0);
	fail_erase = 0;
	CHECK(mgw_store_load(&st, &ops, &out) == 0 && !strcmp(out.ssid, "home"));
}

/* A copy that can't be read isn't an empty one: a load that found no valid copy and couldn't read one is an error (the
 * board then doesn't take the record as loaded), never "none". One unreadable beside a valid copy loads that copy but
 * marks the load partial (the board doesn't take it either: the unreadable copy may be newer); the core's save then
 * goes over the unreadable one with the next number, so it wins once both read again. */
static void test_unreadable(void)
{
	mgw_store_t st;
	mgw_rec_t out, a = rec("home", "a.example"), b = rec("office", "b.example"), c = rec("new", "c.example");

	erased();
	(void)mgw_store_load(&st, &ops, &out);
	CHECK(mgw_store_save(&st, &a) == 0 && mgw_store_save(&st, &b) == 0);   /* a: copy 0, b: copy 1 (newer) */
	fail_read = 3;
	CHECK(mgw_store_load(&st, &ops, &out) < 0 && st.cur == -1 && out.flags == 0);
	fail_read = 2;
	CHECK(mgw_store_load(&st, &ops, &out) == 0 && !strcmp(out.ssid, "home") && st.partial);   /* the newer copy unknown */
	fail_read = 0;
	CHECK(mgw_store_save(&st, &c) == 0 && mgw_store_load(&st, &ops, &out) == 0 && !strcmp(out.ssid, "new"));
	/* the record's only copy unreadable, the other empty: an error, not "none" */
	erased();
	(void)mgw_store_load(&st, &ops, &out);
	CHECK(mgw_store_save(&st, &a) == 0);
	fail_read = 1;
	CHECK(mgw_store_load(&st, &ops, &out) < 0);
	fail_read = 0;
	CHECK(mgw_store_load(&st, &ops, &out) == 0 && !strcmp(out.ssid, "home"));
	/* both copies probe valid, then the chosen one doesn't read back: an error, not "none" */
	CHECK(mgw_store_save(&st, &b) == 0);
	reads = 0;
	fail_nth = 3;
	CHECK(mgw_store_load(&st, &ops, &out) < 0 && st.cur == -1 && out.flags == 0);
	fail_nth = 0;
	CHECK(mgw_store_load(&st, &ops, &out) == 0 && !strcmp(out.ssid, "office"));
}

/* A power cut at every byte of a save: the next boot finds the old record or the new one, nothing else. */
static void test_power_cuts(void)
{
	mgw_store_t st;
	mgw_rec_t out, a = rec("home", "a.example"), b = rec("office", "b.example");
	int olds = 0, news = 0;
	for (long cut = 0; cut <= (long)sizeof(mgw_flash_t) + 1; cut++) {
		erased();
		(void)mgw_store_load(&st, &ops, &out);
		(void)mgw_store_save(&st, &a);
		(void)mgw_store_save(&st, &a);   /* both copies used once: the cut lands on an older copy */
		budget = cut;
		(void)mgw_store_save(&st, &b);
		budget = -1;
		int rc = mgw_store_load(&st, &ops, &out);
		CHECK(rc == 0);
		if (!strcmp(out.ssid, "office")) {
			CHECK(!strcmp(out.noise_host, "b.example") && !strcmp(out.pass, "pass-of-office"));
			news++;
		} else {
			CHECK(!strcmp(out.ssid, "home") && !strcmp(out.pass, "pass-of-home"));
			olds++;
		}
	}
	CHECK(news >= 1 && olds >= (long)sizeof(mgw_flash_t) - 8);
	printf("power cuts: %d at every byte of a save: %d old, %d new, none torn\n", olds + news, olds, news);
}

/* Sequence numbers compare with serial arithmetic: 0 is newer than 0xFFFFFFFF. */
static void test_seq_wrap(void)
{
	mgw_store_t st;
	mgw_rec_t out, a = rec("old", "x"), b = rec("new", "y");
	erased();
	(void)mgw_store_load(&st, &ops, &out);
	st.seq = 0xFFFFFFFEu;
	CHECK(mgw_store_save(&st, &a) == 0);   /* seq 0xFFFFFFFF */
	CHECK(mgw_store_save(&st, &b) == 0);   /* seq 0 */
	CHECK(mgw_store_load(&st, &ops, &out) == 0 && !strcmp(out.ssid, "new") && st.seq == 0);
}

/* A version 1 copy (one network) still loads, and the next save writes version 6. */
typedef struct {
	uint8_t flags;
	char ssid[MGW_SSID_MAX + 1];
	char pass[MGW_PASS_MAX + 1];
	char username[MGW_USER_MAX + 1];
	char api_url[MGW_URL_MAX + 1];
	char api_url_v2[MGW_URL_MAX + 1];
	char noise_host[MGW_URL_MAX + 1];
	uint8_t bssid[6];
	uint8_t channel;
} v1_rec_t;
typedef struct {
	uint32_t magic, seq;
	uint16_t len, version;
	v1_rec_t rec;
	uint32_t crc;
} v1_flash_t;

static void test_v1(void)
{
	mgw_store_t st;
	mgw_rec_t out;
	v1_flash_t o;
	erased();
	memset(&o, 0, sizeof(o));
	o.magic = MGW_MAGIC;
	o.seq = 7;
	o.len = sizeof(o);
	o.version = 1;
	o.rec.flags = MGW_F_NETWORK;
	strcpy(o.rec.ssid, "home");
	strcpy(o.rec.pass, "pass-of-home");
	strcpy(o.rec.noise_host, "vm.example");
	o.rec.channel = 6;
	o.crc = mgw_crc32(&o, offsetof(v1_flash_t, crc));
	memcpy(flash[0], &o, sizeof(o));
	CHECK(mgw_store_load(&st, &ops, &out) == 0 && !strcmp(out.ssid, "home") && !strcmp(out.pass, "pass-of-home") &&
	      !strcmp(out.noise_host, "vm.example") && out.channel == 6 && out.others_n == 0 && out.hidden == 0 &&
	      mgw_known_count(&out) == 1);
	/* a torn version 1 copy doesn't load */
	flash[0][20] ^= 1;
	CHECK(mgw_store_load(&st, &ops, &out) == 1);
	flash[0][20] ^= 1;
	(void)mgw_store_load(&st, &ops, &out);
	CHECK(mgw_known_remember(&out, "office", "pass-of-office", 0, -1));
	CHECK(mgw_store_save(&st, &out) == 0 && mgw_store_load(&st, &ops, &out) == 0 && mgw_known_count(&out) == 2 &&
	      !strcmp(out.ssid, "office") && !strcmp(out.others[0].ssid, "home") && st.seq == 8);
	/* undo goes back to the version 1 copy */
	CHECK(mgw_store_undo(&st) == 0 && mgw_store_load(&st, &ops, &out) == 0 && mgw_known_count(&out) == 1 &&
	      !strcmp(out.ssid, "home"));
	printf("record version 1 (one network) loads, saves as version 6, undo back to it: ok\n");
}

/* A version 2 copy (eight networks, no kinds) loads with every kind unknown, and the next save writes version 6. */
typedef struct {
	v1_rec_t v1;
	uint8_t hidden, others_n;
	mgw_net_t others[MGW_KNOWN_MAX - 1];
} v2_rec_t;
typedef struct {
	uint32_t magic, seq;
	uint16_t len, version;
	v2_rec_t rec;
	uint32_t crc;
} v2_flash_t;

static void test_v2(void)
{
	mgw_store_t st;
	mgw_rec_t out;
	static v2_flash_t o;
	erased();
	memset(&o, 0, sizeof(o));
	o.magic = MGW_MAGIC;
	o.seq = 3;
	o.len = sizeof(o);
	o.version = 2;
	o.rec.v1.flags = MGW_F_NETWORK;
	strcpy(o.rec.v1.ssid, "home");
	strcpy(o.rec.v1.pass, "pass-of-home");
	o.rec.others_n = 1;
	strcpy(o.rec.others[0].ssid, "attic");
	o.rec.others[0].hidden = 1;
	o.crc = mgw_crc32(&o, offsetof(v2_flash_t, crc));
	memcpy(flash[1], &o, sizeof(o));
	CHECK(mgw_store_load(&st, &ops, &out) == 0 && mgw_known_count(&out) == 2 && !strcmp(out.others[0].ssid, "attic") &&
	      out.others[0].hidden == 1 && mgw_known_auth(&out, 0) == MGW_AUTH_UNKNOWN &&
	      mgw_known_auth(&out, 1) == MGW_AUTH_UNKNOWN && st.cur == 1);
	flash[1][30] ^= 1;   /* torn */
	CHECK(mgw_store_load(&st, &ops, &out) == 1);
	flash[1][30] ^= 1;
	(void)mgw_store_load(&st, &ops, &out);
	CHECK(mgw_known_remember(&out, "office", "pass-of-office", 0, MGW_AUTH_SAE));
	CHECK(mgw_store_save(&st, &out) == 0 && mgw_store_load(&st, &ops, &out) == 0 && mgw_known_count(&out) == 3 &&
	      mgw_known_auth(&out, 0) == MGW_AUTH_SAE && !strcmp(out.others[1].ssid, "attic") && st.seq == 4);
	printf("record version 2 (no kinds) loads, saves as version 6: ok\n");
}

/* A version 3 copy (kinds, no node id) loads with no node id recorded; the next save keeps one. */
typedef struct {
	v2_rec_t v2;
	uint8_t auth[MGW_KNOWN_MAX];
} v3_rec_t;
typedef struct {
	uint32_t magic, seq;
	uint16_t len, version;
	v3_rec_t rec;
	uint32_t crc;
} v3_flash_t;

static void test_v3(void)
{
	mgw_store_t st;
	mgw_rec_t out;
	static v3_flash_t o;
	erased();
	memset(&o, 0, sizeof(o));
	o.magic = MGW_MAGIC;
	o.seq = 9;
	o.len = sizeof(o);
	o.version = 3;
	o.rec.v2.v1.flags = MGW_F_NETWORK;
	strcpy(o.rec.v2.v1.ssid, "home");
	strcpy(o.rec.v2.v1.pass, "pass-of-home");
	strcpy(o.rec.v2.v1.api_url_v2, "https://api.muse.ai");
	o.rec.auth[0] = MGW_AUTH_PSK;
	o.crc = mgw_crc32(&o, offsetof(v3_flash_t, crc));
	memcpy(flash[0], &o, sizeof(o));
	memset(flash[0] + sizeof(o), 'x', 64);   /* whatever follows a shorter copy isn't read as its node id */
	CHECK(mgw_store_load(&st, &ops, &out) == 0 && mgw_known_auth(&out, 0) == MGW_AUTH_PSK && !out.node_id[0] &&
	      !strcmp(out.api_url_v2, "https://api.muse.ai"));
	o.rec.auth[1] = MGW_AUTH_UNSUPPORTED;   /* a kind no version saves */
	o.crc = mgw_crc32(&o, offsetof(v3_flash_t, crc));
	memcpy(flash[0], &o, sizeof(o));
	CHECK(mgw_store_load(&st, &ops, &out) == 1);
	o.rec.auth[1] = 0;
	o.crc = mgw_crc32(&o, offsetof(v3_flash_t, crc));
	memcpy(flash[0], &o, sizeof(o));
	(void)mgw_store_load(&st, &ops, &out);
	strcpy(out.node_id, "gadget-9f5383");
	CHECK(mgw_store_save(&st, &out) == 0 && mgw_store_load(&st, &ops, &out) == 0 && !strcmp(out.node_id, "gadget-9f5383") &&
	      mgw_known_auth(&out, 0) == MGW_AUTH_PSK && st.seq == 10);
	/* a version 6 copy whose node id isn't terminated doesn't load */
	mgw_flash_t v6;
	memcpy(&v6, flash[st.cur], sizeof(v6));
	memset(v6.rec.node_id, 'g', sizeof(v6.rec.node_id));
	v6.crc = mgw_crc32(&v6, offsetof(mgw_flash_t, crc));
	memcpy(flash[st.cur], &v6, sizeof(v6));
	CHECK(mgw_store_load(&st, &ops, &out) == 0 && st.seq == 9 && !out.node_id[0]);   /* the version 3 copy again */
	printf("record version 3 (no node id) loads, saves as version 6 with one: ok\n");
}

/* A version 4 copy (a node id, no preferred VM) loads with none preferred; the next save keeps one. */
typedef struct {
	v3_rec_t v3;
	char node_id[32];   /* versions 4 and 5: up to 31 bytes */
} v4_rec_t;
typedef struct {
	uint32_t magic, seq;
	uint16_t len, version;
	v4_rec_t rec;
	uint32_t crc;
} v4_flash_t;

static void test_v4(void)
{
	mgw_store_t st;
	mgw_rec_t out;
	static v4_flash_t o;
	erased();
	memset(&o, 0, sizeof(o));
	o.magic = MGW_MAGIC;
	o.seq = 21;
	o.len = sizeof(o);
	o.version = 4;
	o.rec.v3.v2.v1.flags = MGW_F_NETWORK;
	strcpy(o.rec.v3.v2.v1.ssid, "home");
	strcpy(o.rec.v3.v2.v1.pass, "pass-of-home");
	o.rec.v3.auth[0] = MGW_AUTH_PSK;
	strcpy(o.rec.node_id, "gadget-9f5383");
	o.crc = mgw_crc32(&o, offsetof(v4_flash_t, crc));
	memcpy(flash[1], &o, sizeof(o));
	memset(flash[1] + sizeof(o), 'x', 80);   /* whatever follows a shorter copy isn't read as its preferred VM */
	CHECK(mgw_store_load(&st, &ops, &out) == 0 && !strcmp(out.node_id, "gadget-9f5383") && !out.preferred_vm[0] &&
	      mgw_known_auth(&out, 0) == MGW_AUTH_PSK && st.cur == 1);
	memset(o.rec.node_id, 'g', sizeof(o.rec.node_id));   /* a node id that isn't terminated */
	o.crc = mgw_crc32(&o, offsetof(v4_flash_t, crc));
	memcpy(flash[1], &o, sizeof(o));
	CHECK(mgw_store_load(&st, &ops, &out) == 1);
	strcpy(o.rec.node_id, "gadget-9f5383");
	o.crc = mgw_crc32(&o, offsetof(v4_flash_t, crc));
	memcpy(flash[1], &o, sizeof(o));
	(void)mgw_store_load(&st, &ops, &out);
	strcpy(out.preferred_vm, "vm-abc_123");
	CHECK(mgw_store_save(&st, &out) == 0 && mgw_store_load(&st, &ops, &out) == 0 && !strcmp(out.preferred_vm, "vm-abc_123") &&
	      !strcmp(out.node_id, "gadget-9f5383") && st.seq == 22);
	/* a version 6 copy whose preferred VM isn't terminated doesn't load */
	mgw_flash_t v6;
	memcpy(&v6, flash[st.cur], sizeof(v6));
	memset(v6.rec.preferred_vm, 'v', sizeof(v6.rec.preferred_vm));
	v6.crc = mgw_crc32(&v6, offsetof(mgw_flash_t, crc));
	memcpy(flash[st.cur], &v6, sizeof(v6));
	CHECK(mgw_store_load(&st, &ops, &out) == 0 && st.seq == 21 && !out.preferred_vm[0]);   /* the version 4 copy again */
	printf("record version 4 (no preferred VM) loads, saves as version 6 with one: ok\n");
}

/* A version 5 copy (a node id of up to 31 bytes, then the preferred VM) loads with both; version 6 keeps a node id
 * of 32 bytes, the longest a set names. */
typedef struct {
	v4_rec_t v4;
	char preferred_vm[MGW_VM_ID_MAX + 1];
} v5_rec_t;
typedef struct {
	uint32_t magic, seq;
	uint16_t len, version;
	v5_rec_t rec;
	uint32_t crc;
} v5_flash_t;

static void test_v5(void)
{
	mgw_store_t st;
	mgw_rec_t out;
	static v5_flash_t o;
	erased();
	memset(&o, 0, sizeof(o));
	o.magic = MGW_MAGIC;
	o.seq = 31;
	o.len = sizeof(o);
	o.version = 5;
	o.rec.v4.v3.v2.v1.flags = MGW_F_NETWORK;
	strcpy(o.rec.v4.v3.v2.v1.ssid, "home");
	strcpy(o.rec.v4.v3.v2.v1.pass, "pass-of-home");
	o.rec.v4.v3.auth[0] = MGW_AUTH_PSK;
	memset(o.rec.v4.node_id, 'n', 31);   /* the longest version 5 kept */
	strcpy(o.rec.preferred_vm, "vm-abc_123");
	o.crc = mgw_crc32(&o, offsetof(v5_flash_t, crc));
	memcpy(flash[0], &o, sizeof(o));
	memset(flash[0] + sizeof(o), 'x', 80);   /* whatever follows a shorter copy isn't read */
	CHECK(mgw_store_load(&st, &ops, &out) == 0 && strlen(out.node_id) == 31 && out.node_id[0] == 'n' &&
	      !strcmp(out.preferred_vm, "vm-abc_123") && mgw_known_auth(&out, 0) == MGW_AUTH_PSK);
	memset(o.rec.preferred_vm, 'v', sizeof(o.rec.preferred_vm));   /* a preferred VM that isn't terminated */
	o.crc = mgw_crc32(&o, offsetof(v5_flash_t, crc));
	memcpy(flash[0], &o, sizeof(o));
	CHECK(mgw_store_load(&st, &ops, &out) == 1);
	strcpy(o.rec.preferred_vm, "vm-abc_123");
	o.crc = mgw_crc32(&o, offsetof(v5_flash_t, crc));
	memcpy(flash[0], &o, sizeof(o));
	(void)mgw_store_load(&st, &ops, &out);
	memset(out.node_id, 'm', MGW_NODE_MAX);   /* a 32-byte id: kept whole */
	out.node_id[MGW_NODE_MAX] = 0;
	CHECK(mgw_store_save(&st, &out) == 0 && mgw_store_load(&st, &ops, &out) == 0 && strlen(out.node_id) == 32 &&
	      !strcmp(out.preferred_vm, "vm-abc_123") && st.seq == 32);
	printf("record version 5 loads, saves as version 6 with a 32-byte node id: ok\n");
}

/* Each network's kind: saved with it, kept through reordering, checked against its password. */
static void test_auth(void)
{
	mgw_rec_t r = rec(NULL, "h");
	CHECK(mgw_auth_from_name("open") == MGW_AUTH_OPEN && mgw_auth_from_name("owe") == MGW_AUTH_OWE &&
	      mgw_auth_from_name("psk") == MGW_AUTH_PSK && mgw_auth_from_name("sae") == MGW_AUTH_SAE &&
	      mgw_auth_from_name(NULL) == MGW_AUTH_UNKNOWN && mgw_auth_from_name("wep") == MGW_AUTH_UNSUPPORTED);
	CHECK(mgw_auth_fits(MGW_AUTH_OPEN, "") && !mgw_auth_fits(MGW_AUTH_OPEN, "password1") &&
	      mgw_auth_fits(MGW_AUTH_OWE, NULL) && mgw_auth_fits(MGW_AUTH_PSK, "password1") && !mgw_auth_fits(MGW_AUTH_SAE, "") &&
	      mgw_auth_fits(MGW_AUTH_UNKNOWN, "") && mgw_auth_fits(MGW_AUTH_UNKNOWN, "password1") &&
	      !mgw_auth_fits(MGW_AUTH_UNSUPPORTED, ""));
	/* a missing password never makes a secured network open */
	CHECK(!mgw_known_remember(&r, "home", "", 0, MGW_AUTH_PSK) && mgw_known_count(&r) == 0);
	CHECK(!mgw_known_remember(&r, "cafe", "password1", 0, MGW_AUTH_OWE) && !mgw_known_remember(&r, "x", "", 0, MGW_AUTH_UNSUPPORTED));
	CHECK(mgw_known_remember(&r, "home", "pass-of-home", 0, MGW_AUTH_SAE) && mgw_known_remember(&r, "cafe", "", 0, MGW_AUTH_OWE) &&
	      mgw_known_remember(&r, "office", "pass-of-office", 0, -1));
	CHECK(mgw_known_auth(&r, 0) == MGW_AUTH_UNKNOWN && mgw_known_auth(&r, 1) == MGW_AUTH_OWE &&
	      mgw_known_auth(&r, 2) == MGW_AUTH_SAE && mgw_known_auth(&r, 3) == MGW_AUTH_UNKNOWN);
	/* moved up with -1: its kind kept; a new password must still fit it */
	CHECK(mgw_known_remember(&r, "home", "new-pass-1", 0, -1) && mgw_known_auth(&r, 0) == MGW_AUTH_SAE &&
	      mgw_known_auth(&r, 2) == MGW_AUTH_OWE);
	CHECK(!mgw_known_remember(&r, "home", "", 0, -1) && mgw_known_auth(&r, 0) == MGW_AUTH_SAE);
	CHECK(mgw_known_forget(&r, "office") && mgw_known_auth(&r, 0) == MGW_AUTH_SAE && mgw_known_auth(&r, 1) == MGW_AUTH_OWE &&
	      mgw_known_count(&r) == 2);
	printf("network kinds (names, the password fits, kept through moves and forgets): ok\n");
}

/* The saved networks: most recently joined first, eight at most, the best RSSI join's choice. */
static void test_known(void)
{
	mgw_rec_t r = rec(NULL, "h");
	mgw_net_t net;
	char name[16];
	CHECK(mgw_known_count(&r) == 0 && mgw_known_best(&r, NULL, 0, NULL) == -1);
	CHECK(mgw_known_remember(&r, "home", "pass-of-home", 0, -1) && mgw_known_count(&r) == 1 && !strcmp(r.ssid, "home"));
	r.channel = 6;
	r.bssid[0] = 0xAA;
	CHECK(mgw_known_remember(&r, "home", "new-pass-1", -1, -1) && mgw_known_count(&r) == 1 && !strcmp(r.pass, "new-pass-1") &&
	      r.channel == 6);   /* the same first: the hint stays */
	CHECK(mgw_known_remember(&r, "office", "pass-of-office", 1, -1) && mgw_known_count(&r) == 2 && !strcmp(r.ssid, "office") &&
	      r.hidden == 1 && r.channel == 0 && r.bssid[0] == 0 && !strcmp(r.others[0].ssid, "home") &&
	      !strcmp(r.others[0].pass, "new-pass-1"));
	CHECK(mgw_known_remember(&r, "home", "new-pass-1", -1, -1) && !strcmp(r.ssid, "home") && r.hidden == 0 &&
	      !strcmp(r.others[0].ssid, "office") && r.others[0].hidden == 1);   /* moved up, hidden kept */
	CHECK(!mgw_known_remember(&r, "", "x", 0, -1) && !mgw_known_remember(&r, "bad", "short", 0, -1) && mgw_known_count(&r) == 2);
	for (int i = 0; i < 9; i++) {
		snprintf(name, sizeof(name), "net%d", i);
		CHECK(mgw_known_remember(&r, name, "", 0, -1));
	}
	CHECK(mgw_known_count(&r) == MGW_KNOWN_MAX && !strcmp(r.ssid, "net8") && mgw_known_find(&r, "home") < 0 &&
	      mgw_known_find(&r, "net1") == 7 && mgw_known_find(&r, "net0") < 0);   /* the oldest dropped */
	CHECK(mgw_known_forget(&r, "net8") && !strcmp(r.ssid, "net7") && mgw_known_count(&r) == 7);
	CHECK(mgw_known_forget(&r, "net4") && mgw_known_count(&r) == 6 && mgw_known_find(&r, "net3") == 3);
	CHECK(!mgw_known_forget(&r, "nope"));
	CHECK(mgw_known_get(&r, 5, &net) && !strcmp(net.ssid, "net1") && !mgw_known_get(&r, 6, &net));
	/* the join's choice: the strongest saved network the scan shows, not yet tried */
	mgw_ap_t aps[4] = {{"stranger", -30, true}, {"net2", -70, true}, {"net6", -50, true}, {"net1", -60, true}};
	bool tried[MGW_KNOWN_MAX] = {0};
	int k = mgw_known_best(&r, aps, 4, tried);
	CHECK(k == mgw_known_find(&r, "net6"));
	tried[k] = true;
	k = mgw_known_best(&r, aps, 4, tried);
	CHECK(k == mgw_known_find(&r, "net1"));
	tried[k] = true;
	tried[mgw_known_find(&r, "net2")] = true;
	CHECK(mgw_known_best(&r, aps, 4, tried) == -1);
	/* hidden ones by name */
	CHECK(mgw_known_next_hidden(&r, tried) == -1);
	CHECK(mgw_known_remember(&r, "attic", "pass-of-attic", 1, -1) && mgw_known_remember(&r, "net7", "", -1, -1));
	memset(tried, 0, sizeof(tried));
	CHECK(mgw_known_next_hidden(&r, tried) == mgw_known_find(&r, "attic"));
	mgw_known_forget_all(&r);
	CHECK(mgw_known_count(&r) == 0 && !(r.flags & MGW_F_NETWORK) && !strcmp(r.noise_host, "h") && !r.ssid[0]);
	printf("saved networks (first = most recent, 8 at most, forget, the best RSSI choice, hidden by name): ok\n");
}

int main(void)
{
	test_store();
	test_unreadable();
	test_power_cuts();
	test_seq_wrap();
	test_v1();
	test_v2();
	test_v3();
	test_v4();
	test_v5();
	test_auth();
	test_known();
	if (failures) {
		fprintf(stderr, "%d checks failed\n", failures);
		return 1;
	}
	printf("record store, saved networks: ok\n");
	return 0;
}
