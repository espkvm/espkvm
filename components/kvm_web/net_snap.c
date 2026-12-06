/*
 * SPDX-FileCopyrightText: 2026 Evgenij Spitsyn and ESP-KVM contributors
 * SPDX-License-Identifier: Apache-2.0
 *
 * The snapshot a network change on trial is undone from (net_snap.h).
 */
#include "net_snap.h"

#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "cJSON.h"
#include "esp_log.h"

static const char *TAG = "net_guard";

/* Released only after the put-back's writes, and read with acquire: whoever
 * sees it released sees the values put back. */
static atomic_bool s_holds;

void net_snap_value_str(const kvm_setting_t *d, char *out, size_t cap)
{
    if (d->type == KVM_VT_STR) {
        snprintf(out, cap, "%s", kvm_setting_str(d->key));
    } else {
        snprintf(out, cap, "%ld", (long)kvm_setting_int(d->key));
    }
}

void net_snap_hold(const char *snap)
{
    cJSON *o = snap ? cJSON_Parse(snap) : NULL;
    const cJSON *v = cJSON_GetObjectItemCaseSensitive(o, "usb_net");
    atomic_store(&s_holds, cJSON_IsString(v) && strcmp(v->valuestring, "0") != 0);
    cJSON_Delete(o);
}

void net_snap_release(void)
{
    atomic_store(&s_holds, false);
}

bool net_snap_holds_usb_net(void)
{
    return atomic_load_explicit(&s_holds, memory_order_acquire);
}

int net_snap_put_back(const char *snap)
{
    cJSON *o = snap ? cJSON_Parse(snap) : NULL;
    int put_back = 0;
    for (const cJSON *it = o ? o->child : NULL; it; it = it->next) {
        const kvm_setting_t *d = it->string ? kvm_setting_find(it->string) : NULL;
        if (!d || !cJSON_IsString(it)) {
            continue;
        }
        char cur[160];
        net_snap_value_str(d, cur, sizeof(cur));
        if (strcmp(cur, it->valuestring) == 0) {
            continue;
        }
        const esp_err_t err = d->type == KVM_VT_STR ? kvm_setting_set_str(d->key, it->valuestring)
                                                    : kvm_setting_set_int(d->key, atoi(it->valuestring));
        if (err == ESP_OK) {
            put_back++;
        } else {
            ESP_LOGE(TAG, "could not put %s back: %s", d->key, esp_err_to_name(err));
        }
    }
    cJSON_Delete(o);
    /* Only now: a save in between must still find the network on. */
    atomic_store_explicit(&s_holds, false, memory_order_release);
    return put_back;
}
