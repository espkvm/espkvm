/*
 * SPDX-FileCopyrightText: 2026 Evgenij Spitsyn and ESP-KVM contributors
 * SPDX-License-Identifier: Apache-2.0
 *
 * The USB network hold across a rollback, on the real settings store over a
 * fake NVS: a save that lands while the old values are being written back must
 * still find the network on.
 */
#include <stdio.h>
#include <string.h>

#include "nvs.h"
#include "kvm_settings.h"
#include "net_snap.h"

static int fails;
#define CHECK(c)                                                    \
    do {                                                            \
        if (!(c)) {                                                 \
            printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #c);     \
            fails++;                                                \
        }                                                           \
    } while (0)

/* The board's pins and capabilities, which these settings do not touch. */
const char *kvm_cap_key(kvm_cap_t cap)
{
    (void)cap;
    return "cap";
}

const char *kvm_board_reserved_by(int gpio)
{
    (void)gpio;
    return NULL;
}

static const char *legacy_on = "{\"usb_legacy\":true}";

/* A save of the old BIOS keyboard while the first old value is written back. */
static esp_err_t saved_mid_put_back = ESP_FAIL;
static bool armed;
static void save_legacy(const char *key, void *user)
{
    (void)key;
    (void)user;
    if (!armed) {
        return;
    }
    armed = false;
    char err[KVM_SETTINGS_ERR_LEN];
    saved_mid_put_back = kvm_settings_apply_json(legacy_on, err, sizeof(err));
}

int main(void)
{
    fake_nvs_clear();
    CHECK(kvm_settings_init() == ESP_OK);
    CHECK(kvm_settings_subscribe(save_legacy, NULL) == ESP_OK);
    kvm_settings_usb_net_trial(net_snap_holds_usb_net);
    char err[KVM_SETTINGS_ERR_LEN];

    /* The change on trial turned the network off; the way back has it on. */
    CHECK(kvm_settings_apply_json("{\"usb_net\":false}", err, sizeof(err)) == ESP_OK);
    const char *snap = "{\"net_hostname\":\"before\",\"usb_net\":\"1\"}";
    net_snap_hold(snap);
    CHECK(net_snap_holds_usb_net());
    CHECK(kvm_settings_apply_json(legacy_on, err, sizeof(err)) != ESP_OK);

    /* Rolled back: the save in between is refused, and what is left fits. */
    armed = true;
    CHECK(net_snap_put_back(snap) == 2);
    CHECK(!armed); /* the save did land in between */
    CHECK(saved_mid_put_back != ESP_OK);
    CHECK(kvm_setting_bool("usb_net"));
    CHECK(!kvm_setting_bool("usb_legacy"));
    CHECK(strcmp(kvm_setting_str("net_hostname"), "before") == 0);
    CHECK(!net_snap_holds_usb_net());

    /* A way back with the network off holds nothing. */
    net_snap_hold("{\"usb_net\":\"0\"}");
    CHECK(!net_snap_holds_usb_net());
    net_snap_hold("{\"usb_net\":\"1\"}");
    net_snap_release();
    CHECK(!net_snap_holds_usb_net());

    puts(fails ? "net_snap: FAILED" : "net_snap: ok");
    return fails != 0;
}
