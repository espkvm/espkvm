/*
 * SPDX-FileCopyrightText: 2026 Evgenij Spitsyn and ESP-KVM contributors
 * SPDX-License-Identifier: Apache-2.0
 *
 * Checking a release before the device installs it from the release list.
 *
 * Every release since 0.88.0 carries sha256sums.txt and a minisign signature of
 * it, sha256sums.txt.minisig. The device checks that signature against the
 * project's key built into the firmware, checks that the signature is for the
 * release asked for, and takes the image's SHA-256 from the list. The download
 * is then compared with it before the image is armed.
 *
 * Plain C over libsodium, so it runs on a host.
 */
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/* minisign.pub at the top of the repository. A test checks the two match. */
#define FW_SIG_PUBKEY "RWT4vgu3y5NjVA5BZXZvWztNO983re08arr7Q+YZKb7G+xeXpm3m1fcg"

/* The first release with a signed sha256sums.txt. */
#define FW_SIG_FIRST "v.0.88.0"

/* Upper bounds for what is downloaded: the list is ~14 KB for 130 files. */
#define FW_SIG_SUMS_MAX (64 * 1024)
#define FW_SIG_MINISIG_MAX 1024

typedef enum {
    FW_SIG_OK = 0,
    FW_SIG_BAD_FORMAT,    /* the signature or the key cannot be read */
    FW_SIG_WRONG_KEY,     /* signed, but not with this key */
    FW_SIG_BAD_SIGNATURE, /* the list or its comment was changed after signing */
    FW_SIG_WRONG_RELEASE, /* a good signature, for another release */
    FW_SIG_NO_FILE,       /* the list has no line for this image */
} fw_sig_result_t;

/**
 * Check a signed checksum list and find one file's SHA-256 in it.
 *
 * @param pubkey   the minisign public key, base64 (FW_SIG_PUBKEY)
 * @param sums     sha256sums.txt, not NUL-terminated
 * @param minisig  sha256sums.txt.minisig, NUL-terminated
 * @param release  the tag asked for: the trusted comment must be "ESP-KVM <tag>"
 * @param file     the image's name in the list
 * @param sha256   the file's SHA-256, when the result is FW_SIG_OK
 */
fw_sig_result_t fw_sig_check(const char *pubkey, const char *sums, size_t sums_len,
                             const char *minisig, const char *release, const char *file,
                             uint8_t sha256[32]);

/** Why, in a few words for the update panel. */
const char *fw_sig_why(fw_sig_result_t r);

/** Whether this release was published with a signature (FW_SIG_FIRST or newer). */
bool fw_sig_expected(const char *release);
