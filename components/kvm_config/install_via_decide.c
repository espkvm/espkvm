/*
 * SPDX-FileCopyrightText: 2026 Evgenij Spitsyn and ESP-KVM contributors
 * SPDX-License-Identifier: Apache-2.0
 */
#include "kvm_install_via.h"

#include <string.h>

const char *kvm_install_via_decide(const char *prev_ver, const char *prev_via, const char *cur_ver,
                                   const char *mark_how, const char *mark_ver, bool had_id,
                                   const char *invalid_ver, bool guard_swapped)
{
    if (!prev_ver[0]) {
        return had_id ? "" : "flash";
    }
    if (strcmp(prev_ver, cur_ver) == 0) {
        return prev_via;
    }
    if (mark_how[0] && strcmp(mark_ver, cur_ver) == 0) {
        return mark_how;
    }
    /* The image that booted last time was thrown out and this is the one before. */
    if (guard_swapped || (invalid_ver[0] && strcmp(invalid_ver, prev_ver) == 0)) {
        return "rollback";
    }
    return "usb";
}
