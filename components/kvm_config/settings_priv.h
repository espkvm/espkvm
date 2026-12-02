/*
 * SPDX-FileCopyrightText: 2026 Evgenij Spitsyn and ESP-KVM contributors
 * SPDX-License-Identifier: Apache-2.0
 *
 * Between the settings store and the profiles that sit over it.
 */
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "cJSON.h"
#include "esp_err.h"

/* kvm_settings.c */

size_t settings_count(void);
/**
 * Put a profile's own values (a JSON object, NULL for none) over the stored
 * ones. Keys that are unknown, not KVM_SF_PROFILE or out of range are skipped.
 * @param changed  settings_count() entries: which values in effect moved
 * @return whether a moved value needs a restart
 */
bool settings_overlay_load(const cJSON *set, bool *changed);
/** Tell the subscribers about each moved value. Call with no lock held. */
void settings_overlay_notify(const bool *changed);
/**
 * Check a value for a profile and return it as it is stored: an index for an
 * enum named by its choice, 0/1 for a bool. NULL with @p err filled when it
 * does not fit.
 */
cJSON *settings_profile_value(const char *key, const cJSON *v, char *err, size_t err_len);
/** Default's own value of numeric @p key, whichever profile is active; 0 for an unknown key. */
int32_t settings_default_int(const char *key);
/** The refusal while turning the USB network off is not settled yet. */
#define KVM_USB_NET_HELD_MSG                                                                      \
    "The old BIOS keyboard and a pad-only gamepad need the USB network off for good. Turn it "   \
    "off on its own, and choose this once the device is back after the restart."
/** A network change on trial would turn the USB network back on if undone. */
bool settings_usb_net_on_trial(void);

/* kvm_profiles.c */

/** Read the profiles and put the active one over the values. Once, at init. */
void profiles_init(void);
bool profiles_custom_active(void);
/** Keep @p key's value in the active profile and save it. */
esp_err_t profiles_store(const char *key, const cJSON *value);
/** Forget every profile; Default becomes active. */
void profiles_reset(void);
/**
 * Find a profile whose old BIOS keyboard or gamepad choice leaves the USB
 * network no room on the port, over Default's @p legacy and @p pad, with
 * @p put (a settings request, or NULL) over the active profile's own values.
 * @param name  the first such profile's name
 * @return whether there is one
 */
bool profiles_usb_net_conflict(int32_t legacy, int32_t pad, const cJSON *put, char *name,
                               size_t cap);
