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
 * The portable pieces of the gadget's Wi-Fi (no SDK headers; the host tests build them too): the record that holds
 * the saved networks and the Muse endpoints, its two-copy flash store, the saved networks (the ESP32 Home Link's
 * wifi_known.c: most recently joined first, best RSSI join), the reconnect backoff and the scan list.
 */
#ifndef MG_WIFI_CORE_H
#define MG_WIFI_CORE_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define MGW_SSID_MAX 32
#define MGW_PASS_MAX 64   /* a 63-char passphrase or a 64-hex-digit PSK */
#define MGW_USER_MAX 95
#define MGW_URL_MAX 255
#define MGW_NODE_MAX 32   /* MGLS_ID_MAX: the longest node id a set names */
#define MGW_VM_ID_MAX 64  /* provision_v2's preferred_vm_id: the shared Link setup core takes 1 to 64 bytes, and the
			   * ESP32 keeps its setup VM in setup_vm_id[65] */
#define MGW_VM_SESSION_ID_MAX 127   /* the id a VM session names: the ESP32 connects with vm_id[128] (app.c's
				     * connect_vm_target, vm_connect_params refusing a longer one, never cutting it) */

#define MGW_F_NETWORK 0x01u   /* ssid/pass hold a network to join */

/* The Muse endpoints when none is stored (the ESP32 SDK's defaults). */
#define MGW_DEFAULT_API_URL "https://api.muse.ai"
#define MGW_DEFAULT_NOISE_HOST "hatch.metaaivm.com"
#define MGW_KNOWN_MAX 8       /* saved networks (WIFI_KNOWN_MAX): the first (ssid/pass) and 7 others */

typedef struct {
	char ssid[MGW_SSID_MAX + 1];
	char pass[MGW_PASS_MAX + 1];
	uint8_t hidden;   /* joined by name; doesn't show in scans */
} mgw_net_t;

/* What a network asks of a join, saved with it (the ESP32's wifi_known_auth.h; provision_v2's "auth": "open",
 * "owe", "psk", "sae"). A network saved without one (UNKNOWN) takes it from its password: empty is open, else the
 * radio finds out. */
enum { MGW_AUTH_UNKNOWN = 0, MGW_AUTH_OPEN, MGW_AUTH_OWE, MGW_AUTH_PSK, MGW_AUTH_SAE, MGW_AUTH_UNSUPPORTED };
/* "open" ... "sae" -> MGW_AUTH_*; NULL is UNKNOWN, a name it doesn't know UNSUPPORTED. */
int mgw_auth_from_name(const char *name);
/* Whether a join of this kind can use this password: none for open or OWE, one for PSK or SAE, either for
 * UNKNOWN; UNSUPPORTED never. */
bool mgw_auth_fits(int auth, const char *pass);

/* What the gadget remembers. Strings are NUL-terminated; an empty one is absent. The first saved network is
 * ssid/pass (as in version 1, so code that knows one network still finds it); the rest, most recently joined
 * first, are others[]. */
typedef struct {
	uint8_t flags;
	char ssid[MGW_SSID_MAX + 1];
	char pass[MGW_PASS_MAX + 1];
	char username[MGW_USER_MAX + 1];
	char api_url[MGW_URL_MAX + 1];
	char api_url_v2[MGW_URL_MAX + 1];
	char noise_host[MGW_URL_MAX + 1];
	uint8_t bssid[6];   /* the access point last joined (a hint; zero: none) */
	uint8_t channel;
	/* version 2 */
	uint8_t hidden;     /* the first network's */
	uint8_t others_n;
	mgw_net_t others[MGW_KNOWN_MAX - 1];
	/* version 3 */
	uint8_t auth[MGW_KNOWN_MAX];   /* each saved network's MGW_AUTH_*: [0] the first's, [i] others[i - 1]'s */
	/* version 4 (version 6: one byte longer) */
	char node_id[MGW_NODE_MAX + 1];   /* the node id the setup's set names, its tokens' device_id ("": not recorded) */
	/* version 5 */
	char preferred_vm[MGW_VM_ID_MAX + 1];   /* the VM the phone was on at setup (preferred_vm_id; "": none) */
} mgw_rec_t;

/* The record in flash: newer valid copy wins (serial arithmetic on seq). Older copies still load: version 1's record
 * (one network) is this one's up to channel, version 2's up to auth, version 3's up to node_id, version 4's up to
 * preferred_vm with a node id one byte shorter, and version 5's is version 4's with preferred_vm after; the fields an
 * older copy lacks are zero, and the next save writes version 6. */
#define MGW_MAGIC 0x3157474Du   /* "MGW1" */
#define MGW_VERSION 6
typedef struct {
	uint32_t magic;
	uint32_t seq;
	uint16_t len;       /* sizeof(mgw_flash_t) */
	uint16_t version;
	mgw_rec_t rec;
	uint32_t crc;       /* CRC-32 (IEEE) of everything above */
} mgw_flash_t;

/* Flash access for the two copies, one 4 KiB sector each. */
typedef struct {
	void *ctx;
	uint32_t addr[2];
	int (*erase)(void *ctx, uint32_t addr);   /* the sector at addr */
	int (*write)(void *ctx, uint32_t addr, const void *data, uint32_t len);
	int (*read)(void *ctx, uint32_t addr, void *data, uint32_t len);
} mgw_flash_ops_t;

typedef struct {
	const mgw_flash_ops_t *f;
	int8_t cur;    /* the copy with the newest valid record, -1 none */
	int8_t prev;   /* the copy current before the last save (mgw_store_undo), -1 none */
	bool partial;  /* the last load found a copy but couldn't read the other, which may be newer */
	uint32_t seq;
} mgw_store_t;

uint32_t mgw_crc32(const void *data, size_t len);

/* Finds the newest valid copy and copies its record to out (zeroed when none). 0 found, 1 none, < 0 read
 * error (as none). st->partial: found, but the other copy couldn't be read. */
int mgw_store_load(mgw_store_t *st, const mgw_flash_ops_t *f, mgw_rec_t *out);
/* Writes r to the copy that isn't current and reads it back; the current one stays untouched, so a failed or torn
 * write leaves the old record. 0 once it reads back. */
int mgw_store_save(mgw_store_t *st, const mgw_rec_t *r);
/* Takes the last save back (a Link setup commit that failed after it): erases the copy it wrote, so the copy before
 * it is the newest again. 0, or < 0 if the erase failed (the saved record then stays). */
int mgw_store_undo(mgw_store_t *st);
/* Erases both copies. */
int mgw_store_erase(mgw_store_t *st);

/* A network name and passphrase the radio can take: 1-32 bytes; empty (open) or 8-63 chars or 64 hex digits. */
bool mgw_ssid_ok(const char *ssid);
bool mgw_pass_ok(const char *pass);

/* ---- the saved networks (wifi_known.c) ---- */
struct mgw_ap;
int mgw_known_count(const mgw_rec_t *r);
/* Network i (0: the first, most recently joined); false past the end. */
bool mgw_known_get(const mgw_rec_t *r, int i, mgw_net_t *out);
/* Network i's MGW_AUTH_* (UNKNOWN past the end). */
int mgw_known_auth(const mgw_rec_t *r, int i);
/* Its index, or -1. */
int mgw_known_find(const mgw_rec_t *r, const char *ssid);
/* Puts a network first, adding it or moving it up (with this password), and drops the oldest beyond
 * MGW_KNOWN_MAX. hidden: 1 or 0 sets the flag, -1 keeps the saved one (0 for a new network); auth: an MGW_AUTH_*
 * sets it, -1 keeps the saved one (UNKNOWN for a new network). The access point hint (bssid, channel) belonged to
 * the old first and is cleared whenever another network becomes first. false: the name, the password or the kind
 * isn't one the radio takes, or the password doesn't fit the kind (nothing changed). */
bool mgw_known_remember(mgw_rec_t *r, const char *ssid, const char *pass, int hidden, int auth);
/* Forgets one network; if it was first, the next takes its place. false: not saved. */
bool mgw_known_forget(mgw_rec_t *r, const char *ssid);
void mgw_known_forget_all(mgw_rec_t *r);
/* The join's choice (the ESP32 app.c join_saved_networks): among the access points of a tidied scan, the strongest that is a
 * saved network not yet tried (tried[k] by saved index; NULL: none tried). Its saved index, or -1. */
int mgw_known_best(const mgw_rec_t *r, const struct mgw_ap *aps, int n, const bool *tried);
/* The next one to try by name when no scan shows a saved network: the first hidden one not tried, else -1. */
int mgw_known_next_hidden(const mgw_rec_t *r, const bool *tried);

/* The wait before reconnect attempt n+1 after n failures in a row (n >= 1): 1, 2, 4 ... 32 s, then 60 s. */
uint32_t mgw_backoff_ms(uint32_t failures);

/* One access point from a scan. */
typedef struct mgw_ap {
	char ssid[MGW_SSID_MAX + 1];
	int8_t rssi;
	bool secure;
} mgw_ap_t;

/* A scan's list tidied in place: one entry per name (its strongest access point), hidden names dropped,
 * strongest first. Returns how many are left. */
int mgw_scan_tidy(mgw_ap_t *aps, int n);

#ifdef __cplusplus
}
#endif

#endif
