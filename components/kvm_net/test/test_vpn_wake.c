/*
 * SPDX-FileCopyrightText: 2026 Evgenij Spitsyn and ESP-KVM contributors
 * SPDX-License-Identifier: Apache-2.0
 *
 * The order the VPN workers are woken in, on a host.
 */
#include <stdio.h>
#include <string.h>

#include "kvm_vpn_wake.h"

static int failures;

#define CHECK(cond)                                                 \
    do {                                                            \
        if (!(cond)) {                                              \
            printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); \
            failures++;                                             \
        }                                                           \
    } while (0)

/* The workers kvm_vpn_wake calls, in order, as a string: "ts,wg", "wg", "". */
static char s_woken[16];

static void woke(const char *who)
{
    strcat(s_woken, s_woken[0] ? "," : "");
    strcat(s_woken, who);
}

static esp_err_t wake_wg(void)
{
    woke("wg");
    return ESP_OK;
}

static esp_err_t wake_ts(void)
{
    woke("ts");
    return ESP_OK;
}

static const char *wakes(const char *key, bool wg_on)
{
    s_woken[0] = '\0';
    kvm_vpn_wake(key, wg_on, wake_wg, wake_ts);
    return s_woken;
}

int main(void)
{
    /* A save that turns WireGuard on and Tailscale off: told after both are
     * written, each of its keys stops Tailscale before waking WireGuard. */
    CHECK(strcmp(wakes("wg_enable", true), "ts,wg") == 0);
    CHECK(strcmp(wakes("ts_enable", true), "ts") == 0);
    CHECK(strcmp(wakes("wg_peer_key", true), "ts,wg") == 0);
    /* And the other way round. */
    CHECK(strcmp(wakes("ts_enable", false), "wg,ts") == 0);
    CHECK(strcmp(wakes("wg_enable", false), "wg") == 0);
    CHECK(strcmp(wakes("ts_auth_key", false), "wg,ts") == 0);
    /* Everything at once. */
    CHECK(strcmp(wakes("*", true), "ts,wg") == 0);
    CHECK(strcmp(wakes("*", false), "wg,ts") == 0);
    /* Not a VPN key. */
    CHECK(strcmp(wakes("usb_net", true), "") == 0);
    CHECK(strcmp(wakes("wgx", false), "") == 0);
    CHECK(strcmp(wakes("tsx", true), "") == 0);

    if (failures) {
        printf("vpn_wake: %d failure(s)\n", failures);
        return 1;
    }
    printf("vpn_wake: all passed\n");
    return 0;
}
