/*
 * SPDX-FileCopyrightText: 2026 Evgenij Spitsyn and ESP-KVM contributors
 * SPDX-License-Identifier: Apache-2.0
 *
 * How the running firmware got onto the device.
 *
 * The device keeps the version it last booted and how that version arrived,
 * in its own NVS namespace, so a settings reset keeps them. An install from
 * the console leaves a mark with the version it wrote. At boot the version is
 * compared with the stored one:
 *
 *   same version          nothing new: the stored answer stands
 *   a mark for it         url (downloaded by the device), upload (a file sent
 *                         from the console) or slot (the console switched to
 *                         the image in the other slot)
 *   the previous image    rollback: the bootloader, the trial or the boot
 *   was thrown out        guard went back to the image before
 *   no record, no id      flash: the flash was erased, as the web flasher does
 *   no record, an id      "" : the version came from a build that kept no record
 *   anything else         usb: written over USB without erasing the settings
 *
 * The update check reports the answer with the rest (seen.ts), so the author
 * can tell updates from the console from ones done with a USB cable.
 */
#pragma once

#include <stdbool.h>

/** The longest answer, with its terminator. */
#define KVM_INSTALL_VIA_LEN 10

/**
 * The decision itself, pure so a host test can run it.
 *
 * @p prev_ver and @p prev_via are the stored record ("" when none),
 * @p cur_ver the running version, @p mark_how and @p mark_ver the console's
 * mark ("" when none), @p had_id whether the install id already existed,
 * @p invalid_ver the version of an image the bootloader marked bad ("" when
 * none), @p guard_swapped whether the boot guard handed over to this image.
 */
const char *kvm_install_via_decide(const char *prev_ver, const char *prev_via, const char *cur_ver,
                                   const char *mark_how, const char *mark_ver, bool had_id,
                                   const char *invalid_ver, bool guard_swapped);

/**
 * Once at boot, after NVS and the settings are up and before anything reads
 * the install id. Decides, stores the answer and clears the mark.
 */
void kvm_install_via_boot(bool guard_swapped);

/** The answer for the running firmware: flash, usb, url, upload, slot, rollback or "". */
const char *kvm_install_via(void);

/**
 * Before the boot partition is switched: the next boot runs @p version, put
 * there by @p how (url, upload or slot). A failed switch leaves a mark for a
 * version that never boots, and the next boot ignores it.
 */
void kvm_install_via_mark(const char *how, const char *version);
