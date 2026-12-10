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

#include <string.h>
#include "aitoy_keys.h"

/* The hold marks, ms (aitoy_keys.h). */
static const uint16_t marks[] = { 250, 600, 3000, 10000 };
#define NMARKS (int)(sizeof(marks) / sizeof(marks[0]))

static struct {
	aitoy_key_cb cb;
	void *arg;
	uint8_t stable, cand;           /* bit per key */
	uint8_t rel, back;              /* bit per key: a release under way; within it, the key down again */
	uint32_t cand_at[AITOY_KEY_COUNT];
	uint32_t down_at[AITOY_KEY_COUNT];
	uint32_t up_at[AITOY_KEY_COUNT];    /* the release's first up sample */
	uint32_t run_at[AITOY_KEY_COUNT];   /* within a release, when the key's current level began */
	uint8_t marks_done[AITOY_KEY_COUNT];
	bool stuck[AITOY_KEY_COUNT];
} K;

const char *aitoy_key_name(aitoy_key_t k)
{
	static const char *const names[AITOY_KEY_COUNT] = { "S1", "S2", "S3" };
	return k < AITOY_KEY_COUNT ? names[k] : "?";
}

void ait_keys_core_init(aitoy_key_cb cb, void *arg)
{
	memset(&K, 0, sizeof(K));
	K.cb = cb;
	K.arg = arg;
}

static void emit(aitoy_key_t k, aitoy_key_event_t ev, uint32_t t, uint32_t held)
{
	aitoy_key_info_t info = { k, ev, t, held, K.stable };

	if (K.cb) {
		K.cb(&info, K.arg);
	}
}

/*
 * A press counts once the key has stayed down AITOY_KEY_DEBOUNCE_MS, dated at its first down sample. A release begins
 * at the first up sample: no hold mark or stuck report comes after it. It counts once the key has stayed up the
 * debounce, dated at that first up sample; down again for the debounce before then, the press goes on (a contact drop
 * shorter than that ends nothing and starts no new press) and any mark that came due meanwhile comes then.
 */
void ait_keys_core_sample(uint32_t now, uint8_t raw)
{
	for (int k = 0; k < AITOY_KEY_COUNT; k++) {
		uint8_t bit = (uint8_t)(1u << k);
		bool r = (raw & bit) != 0;

		if (!(K.stable & bit)) {
			if (!r) {
				/* a bounce that settled back */
				K.cand &= (uint8_t)~bit;
				K.cand_at[k] = 0;
				continue;
			}
			if (!(K.cand & bit) || K.cand_at[k] == 0) {
				/* a press: start timing it */
				K.cand |= bit;
				K.cand_at[k] = now ? now : 1;
			}
			if (now - K.cand_at[k] < AITOY_KEY_DEBOUNCE_MS) {
				continue;
			}
			uint32_t at = K.cand_at[k];
			K.cand_at[k] = 0;
			K.cand &= (uint8_t)~bit;
			K.stable |= bit;
			K.down_at[k] = at;
			K.marks_done[k] = 0;
			K.stuck[k] = false;
			emit((aitoy_key_t)k, AITOY_KEY_DOWN, at, 0);
		} else if (!r) {
			if (!(K.rel & bit)) {
				K.rel |= bit;   /* the release's first up sample: the marks stop */
				K.up_at[k] = now;
				K.run_at[k] = now;
			} else if (K.back & bit) {
				K.back &= (uint8_t)~bit;   /* up again within the release */
				K.run_at[k] = now;
			}
			if (now - K.run_at[k] >= AITOY_KEY_DEBOUNCE_MS) {
				K.stable &= (uint8_t)~bit;
				K.rel &= (uint8_t)~bit;
				emit((aitoy_key_t)k, AITOY_KEY_UP, K.up_at[k], K.up_at[k] - K.down_at[k]);
			}
			continue;
		} else if (K.rel & bit) {
			if (!(K.back & bit)) {
				K.back |= bit;   /* down again within the release */
				K.run_at[k] = now;
			}
			if (now - K.run_at[k] < AITOY_KEY_DEBOUNCE_MS) {
				continue;
			}
			K.rel &= (uint8_t)~bit;   /* only a contact drop: the press goes on */
			K.back &= (uint8_t)~bit;
		}
		uint32_t held = now - K.down_at[k];
		while (K.marks_done[k] < NMARKS && held >= marks[K.marks_done[k]]) {
			emit((aitoy_key_t)k, AITOY_KEY_HOLD, K.down_at[k] + marks[K.marks_done[k]], marks[K.marks_done[k]]);
			K.marks_done[k]++;
		}
		if (!K.stuck[k] && held >= AITOY_KEY_STUCK_MS) {
			K.stuck[k] = true;
			emit((aitoy_key_t)k, AITOY_KEY_STUCK, now, held);
		}
	}
}

bool ait_keys_core_idle(void)
{
	for (int k = 0; k < AITOY_KEY_COUNT; k++) {
		if (K.cand_at[k]) {
			return false;
		}
	}
	return K.stable == 0;
}

bool ait_keys_core_stuck(void)
{
	for (int k = 0; k < AITOY_KEY_COUNT; k++) {
		if (K.cand_at[k] || ((K.stable & (1u << k)) && !K.stuck[k])) {
			return false;
		}
	}
	return K.stable != 0 && !K.rel;
}
