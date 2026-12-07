/*
 * SPDX-FileCopyrightText: 2026 Evgenij Spitsyn and ESP-KVM contributors
 * SPDX-License-Identifier: Apache-2.0
 *
 * Which VPN workers a settings change wakes, and in what order. WireGuard and
 * Tailscale share one WireGuard stack, so the one that is off is woken first:
 * the backend giving the stack up is told before the one taking it, whatever
 * order a save names its keys in and whenever its subscribers hear of them.
 * Waking a backend that is off only stops it, so the extra wake is harmless.
 */
#pragma once

#include <stdbool.h>
#include <string.h>

#include "esp_err.h"

/* Wakes the workers a change to key ("*" for all) concerns, the one that is
 * off first: wake_wg for WireGuard, wake_ts for Tailscale. wg_on is the
 * stored wg_enable. */
static inline void kvm_vpn_wake(const char *key, bool wg_on, esp_err_t (*wake_wg)(void),
                                esp_err_t (*wake_ts)(void))
{
    const bool all = strcmp(key, "*") == 0;
    const bool wg_key = all || strncmp(key, "wg_", 3) == 0;
    const bool ts_key = all || strncmp(key, "ts_", 3) == 0;
    if (!wg_key && !ts_key) {
        return;
    }
    if (wg_on) {
        (void)wake_ts();
        if (wg_key) {
            (void)wake_wg();
        }
    } else {
        (void)wake_wg();
        if (ts_key) {
            (void)wake_ts();
        }
    }
}
