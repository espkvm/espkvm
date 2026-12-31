/*
 * SPDX-FileCopyrightText: 2026 Evgenij Spitsyn and ESP-KVM contributors
 * SPDX-License-Identifier: Apache-2.0
 */
#include "kvm_install_via.h"

#include "esp_app_desc.h"
#include "esp_log.h"
#include "esp_ota_ops.h"
#include "nvs.h"

#include <stdio.h>
#include <string.h>

static const char *TAG = "install_via";

/* Its own namespace: a settings reset erases "kvm" and must not make every
 * reset device look freshly flashed. */
#define NS "kvm_boot"
#define KEY_VER "ver"
#define KEY_VIA "via"
#define KEY_MARK_HOW "mark_how"
#define KEY_MARK_VER "mark_ver"

static char s_via[KVM_INSTALL_VIA_LEN] = "";

static void get_str(nvs_handle_t h, const char *key, char *out, size_t size)
{
    size_t len = size;
    if (nvs_get_str(h, key, out, &len) != ESP_OK) {
        out[0] = '\0';
    }
}

/* The settings store keeps the install id under "kvm"/"install_id" (kvm_settings.c). */
static bool install_id_exists(void)
{
    nvs_handle_t h;
    if (nvs_open("kvm", NVS_READONLY, &h) != ESP_OK) {
        return false;
    }
    size_t len = 0;
    const bool found = nvs_get_str(h, "install_id", NULL, &len) == ESP_OK;
    nvs_close(h);
    return found;
}

static void invalid_version(char *out, size_t size)
{
    out[0] = '\0';
    const esp_partition_t *bad = esp_ota_get_last_invalid_partition();
    esp_app_desc_t d;
    if (bad && esp_ota_get_partition_description(bad, &d) == ESP_OK) {
        snprintf(out, size, "%s", d.version);
    }
}

void kvm_install_via_boot(bool guard_swapped)
{
    const char *cur = esp_app_get_description()->version;
    char prev_ver[32], prev_via[KVM_INSTALL_VIA_LEN], mark_how[KVM_INSTALL_VIA_LEN], mark_ver[32], bad[32];
    const bool had_id = install_id_exists();

    nvs_handle_t h;
    if (nvs_open(NS, NVS_READWRITE, &h) != ESP_OK) {
        ESP_LOGW(TAG, "no NVS: cannot tell how this firmware got here");
        return;
    }
    get_str(h, KEY_VER, prev_ver, sizeof(prev_ver));
    get_str(h, KEY_VIA, prev_via, sizeof(prev_via));
    get_str(h, KEY_MARK_HOW, mark_how, sizeof(mark_how));
    get_str(h, KEY_MARK_VER, mark_ver, sizeof(mark_ver));
    invalid_version(bad, sizeof(bad));

    snprintf(s_via, sizeof(s_via), "%s",
             kvm_install_via_decide(prev_ver, prev_via, cur, mark_how, mark_ver, had_id, bad, guard_swapped));

    const bool changed = strcmp(prev_ver, cur) != 0 || strcmp(prev_via, s_via) != 0;
    if (changed) {
        nvs_set_str(h, KEY_VER, cur);
        nvs_set_str(h, KEY_VIA, s_via);
    }
    if (mark_how[0]) {
        nvs_erase_key(h, KEY_MARK_HOW);
        nvs_erase_key(h, KEY_MARK_VER);
    }
    if (changed || mark_how[0]) {
        nvs_commit(h);
    }
    nvs_close(h);
    if (strcmp(prev_ver, cur) != 0) {
        ESP_LOGI(TAG, "%s -> %s by %s", prev_ver[0] ? prev_ver : "?", cur, s_via[0] ? s_via : "?");
    }
}

const char *kvm_install_via(void)
{
    return s_via;
}

void kvm_install_via_mark(const char *how, const char *version)
{
    nvs_handle_t h;
    if (nvs_open(NS, NVS_READWRITE, &h) != ESP_OK) {
        return;
    }
    if (nvs_set_str(h, KEY_MARK_HOW, how) == ESP_OK && nvs_set_str(h, KEY_MARK_VER, version) == ESP_OK) {
        nvs_commit(h);
    }
    nvs_close(h);
}
