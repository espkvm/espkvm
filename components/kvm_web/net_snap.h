/*
 * SPDX-FileCopyrightText: 2026 Evgenij Spitsyn and ESP-KVM contributors
 * SPDX-License-Identifier: Apache-2.0
 *
 * The way back from a network change on trial (net_guard.c): a JSON object of
 * the link settings as they were, each value a string, and whether undoing the
 * change would turn the USB network back on. While it would, the settings
 * count the network as on (kvm_settings_usb_net_trial), so nothing that leaves
 * it no room is saved meanwhile; that holds until the put-back is written.
 */
#pragma once

#include <stdbool.h>
#include <stddef.h>

#include "kvm_settings.h"

/** @p d's current value, as the snapshot stores it. */
void net_snap_value_str(const kvm_setting_t *d, char *out, size_t cap);

/** Hold the USB network on while @p snap is the way back, if it has it on. */
void net_snap_hold(const char *snap);

/** The change was kept or forgotten: nothing will turn the network back on. */
void net_snap_release(void);

/** Undoing the change on trial would turn the USB network back on. */
bool net_snap_holds_usb_net(void);

/**
 * Write @p snap's values back, then release the hold: until every value is
 * written, the settings still count the USB network as on.
 * @return how many values were put back
 */
int net_snap_put_back(const char *snap);
