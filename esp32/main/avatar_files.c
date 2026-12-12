/* Copyright (c) Meta Platforms, Inc. and affiliates.
 * Licensed under the Apache License, Version 2.0 (the "License");
 * you may not use this file except in compliance with the License.
 * You may obtain a copy of the License at http://www.apache.org/licenses/LICENSE-2.0
 * Unless required by applicable law or agreed to in writing, software
 * distributed under the License is distributed on an "AS IS" BASIS,
 * WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
 * See the License for the specific language governing permissions and
 * limitations under the License.
 */
#include "muse_avatar.h"
#include "owner_data.h"
#include "esp_littlefs.h"
#include "esp_partition.h"
#include "esp_err.h"   /* ian: mount diagnostics below */
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include <stdatomic.h>
#include <stdint.h>
#include <string.h>

static atomic_flag s_mount = ATOMIC_FLAG_INIT;
static bool s_mount_fail_logged;   /* ian: log a mount failure once, not per retry */
static bool s_foreign_logged;
/* Shared mount owner for avatar + Apps builds. Do not format existing data
 * after a failed mount. A blank partition is checked in full before format. */
bool muse_avatar_files_mount(void) {
    while (atomic_flag_test_and_set(&s_mount)) vTaskDelay(1);
#if !CONFIG_MUSE_WASM_APPS
    /* The last owner's files, until they're erased: no reader, no mount. Under the lock, so a forget that asks
     * muse_avatar_files_mounted() next sees any mount that got in first. */
    if (owner_data_files_busy()) {
        if (!s_mount_fail_logged) { s_mount_fail_logged = true;
            ESP_LOGW("link.avatar", "files mount refused: previous owner data not erased"); }
        atomic_flag_clear(&s_mount);
        return false;
    }
#endif
    bool ok = esp_littlefs_mounted("files");
    if (!ok) {
        const esp_partition_t *p = esp_partition_find_first(ESP_PARTITION_TYPE_DATA,
                                      ESP_PARTITION_SUBTYPE_DATA_LITTLEFS, "files");
        if (!p && !s_mount_fail_logged) { s_mount_fail_logged = true;
            ESP_LOGW("link.avatar", "files mount failed: no littlefs partition labelled files"); }
        if (p) {
            const esp_vfs_littlefs_conf_t conf = {.base_path = "/files", .partition_label = "files",
                                               .format_if_mount_failed = false};
            esp_err_t err = esp_vfs_littlefs_register(&conf);
            ok = err == ESP_OK;
            if (!ok && !s_mount_fail_logged) { s_mount_fail_logged = true;
                ESP_LOGW("link.avatar", "files mount failed: %s (checking for a blank partition)",
                         esp_err_to_name(err)); }
            if (!ok) {
                uint32_t block[128];
                bool blank = true;
                for (size_t off = 0; blank && off < p->size; off += sizeof(block)) {
                    size_t n = p->size - off; if (n > sizeof(block)) n = sizeof(block);
                    if (esp_partition_read(p, off, block, n) != ESP_OK) { blank = false; break; }
                    for (size_t i = 0; i < n / sizeof(uint32_t); i++) if (block[i] != UINT32_MAX) { blank = false; break; }
                    taskYIELD();
                }
                /* ian: a partition with foreign data (this board ran other
                 * firmware before) is never formatted here, so the avatar
                 * cache silently never saves. >avatar.format is the
                 * explicit one-time way out. */
                if (!blank && !s_foreign_logged) { s_foreign_logged = true; ESP_LOGW("link.avatar",
                    "files partition is not blank and not littlefs: not formatting it, "
                    "avatar cache cannot save (run >avatar.format once to fix)"); }
                if (blank) {
                    esp_err_t ferr = esp_littlefs_format("files");
                    if (ferr != ESP_OK) ESP_LOGW("link.avatar", "files format failed: %s",
                                                 esp_err_to_name(ferr));
                    else ok = esp_vfs_littlefs_register(&conf) == ESP_OK;
                }
            }
        }
    }
    if (ok) s_mount_fail_logged = false;
    atomic_flag_clear(&s_mount);
    return ok;
}

/* ian: explicit one-time format of the files partition, for boards whose
 * files area holds foreign data from previous firmware (mount fails, the
 * blank check refuses to format, avatar cache never saves). Erases
 * everything in files: avatar cache and any app files. Caller must make
 * sure no avatar worker is mid-write. */
bool muse_avatar_files_format(void) {
    while (atomic_flag_test_and_set(&s_mount)) vTaskDelay(1);
    if (esp_littlefs_mounted("files")) esp_vfs_littlefs_unregister("files");
    esp_err_t err = esp_littlefs_format("files");
    atomic_flag_clear(&s_mount);
    if (err != ESP_OK) {
        ESP_LOGW("link.avatar", "files format failed: %s", esp_err_to_name(err));
        return false;
    }
    ESP_LOGI("link.avatar", "files partition formatted");
    s_mount_fail_logged = s_foreign_logged = false;
    return muse_avatar_files_mount();
}

void muse_avatar_files_unmount(void) {
#if CONFIG_MUSE_WASM_APPS
    return;   /* Apps' store and reader keep "files" open: never pulled from under them */
#endif
    while (atomic_flag_test_and_set(&s_mount)) vTaskDelay(1);
    if (esp_littlefs_mounted("files")) esp_vfs_littlefs_unregister("files");
    atomic_flag_clear(&s_mount);
}

bool muse_avatar_files_mounted(void) {
    while (atomic_flag_test_and_set(&s_mount)) vTaskDelay(1);
    bool mounted = esp_littlefs_mounted("files");
    atomic_flag_clear(&s_mount);
    return mounted;
}

#if CONFIG_MUSE_AVATAR_ANIMATIONS || CONFIG_MUSE_PIXEL_AVATAR
bool muse_avatar_files_space(size_t needed) {
    size_t total=0,used=0;
    return muse_avatar_files_mount() && esp_littlefs_info("files",&total,&used)==ESP_OK &&
        used<=total && needed<=total-used;
}
#endif
