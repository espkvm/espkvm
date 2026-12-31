/*
 * SPDX-FileCopyrightText: 2026 Evgenij Spitsyn and ESP-KVM contributors
 * SPDX-License-Identifier: Apache-2.0
 *
 * A minisign signature over sha256sums.txt, checked the way `minisign -V` does:
 *
 *   untrusted comment: <anything, not checked>
 *   <base64: algorithm (2), key id (8), Ed25519 signature (64)>
 *   trusted comment: <text>
 *   <base64: Ed25519 signature of the signature above followed by the text>
 *
 * Algorithm "ED" signs the BLAKE2b-512 hash of the file, the legacy "Ed" the
 * file itself. The key is "Ed", key id (8), Ed25519 public key (32).
 */
#include "fw_sig.h"
#include "fw_version.h"

#include <stdio.h>
#include <string.h>

#include "sodium.h"

#define KEY_LEN (2 + 8 + crypto_sign_PUBLICKEYBYTES)
#define SIG_LEN (2 + 8 + crypto_sign_BYTES)
#define COMMENT_MAX 256
#define TRUSTED "trusted comment: "
#define RELEASE_PREFIX "ESP-KVM "

/* One line of @p text from @p at: its start and length without the line end.
 * Moves @p at past the line end. False when there is no line left. */
static bool next_line(const char **at, const char **line, size_t *len)
{
    const char *p = *at;
    if (!p || !*p) {
        return false;
    }
    const char *end = strchr(p, '\n');
    const size_t n = end ? (size_t)(end - p) : strlen(p);
    *line = p;
    *len = (n > 0 && p[n - 1] == '\r') ? n - 1 : n;
    *at = end ? end + 1 : p + n;
    return true;
}

static bool b64(const char *in, size_t in_len, uint8_t *out, size_t want)
{
    size_t got = 0;
    return sodium_base642bin(out, want, in, in_len, NULL, &got, NULL,
                             sodium_base64_VARIANT_ORIGINAL) == 0 &&
           got == want;
}

static int hexval(char c)
{
    if (c >= '0' && c <= '9') {
        return c - '0';
    }
    if (c >= 'a' && c <= 'f') {
        return c - 'a' + 10;
    }
    if (c >= 'A' && c <= 'F') {
        return c - 'A' + 10;
    }
    return -1;
}

/* "<64 hex>  <name>" or "<64 hex> *<name>", as sha256sum writes them. */
static bool find_sum(const char *sums, size_t sums_len, const char *file, uint8_t sha256[32])
{
    const size_t flen = strlen(file);
    size_t i = 0;
    while (i < sums_len) {
        size_t j = i;
        while (j < sums_len && sums[j] != '\n') {
            j++;
        }
        size_t n = j - i;
        const char *l = sums + i;
        if (n > 0 && l[n - 1] == '\r') {
            n--;
        }
        if (n == 64 + 2 + flen && l[64] == ' ' && (l[65] == ' ' || l[65] == '*') &&
            memcmp(l + 66, file, flen) == 0) {
            bool ok = true;
            for (int k = 0; k < 32 && ok; k++) {
                const int hi = hexval(l[2 * k]);
                const int lo = hexval(l[2 * k + 1]);
                ok = hi >= 0 && lo >= 0;
                sha256[k] = (uint8_t)(hi << 4 | lo);
            }
            if (ok) {
                return true;
            }
        }
        i = j + 1;
    }
    return false;
}

fw_sig_result_t fw_sig_check(const char *pubkey, const char *sums, size_t sums_len,
                             const char *minisig, const char *release, const char *file,
                             uint8_t sha256[32])
{
    if (!pubkey || !sums || !minisig || !release || !file || !sha256) {
        return FW_SIG_BAD_FORMAT;
    }
    uint8_t key[KEY_LEN];
    if (!b64(pubkey, strlen(pubkey), key, sizeof(key)) || key[0] != 'E' || key[1] != 'd') {
        return FW_SIG_BAD_FORMAT;
    }

    const char *at = minisig;
    const char *untrusted, *sig_b64, *trusted, *global_b64;
    size_t ul, sl, tl, gl;
    if (!next_line(&at, &untrusted, &ul) || !next_line(&at, &sig_b64, &sl) ||
        !next_line(&at, &trusted, &tl) || !next_line(&at, &global_b64, &gl)) {
        return FW_SIG_BAD_FORMAT;
    }
    (void)untrusted;
    (void)ul;
    const size_t prefix = strlen(TRUSTED);
    if (tl < prefix || memcmp(trusted, TRUSTED, prefix) != 0 || tl - prefix >= COMMENT_MAX) {
        return FW_SIG_BAD_FORMAT;
    }

    uint8_t sig[SIG_LEN];
    uint8_t global[crypto_sign_BYTES];
    if (!b64(sig_b64, sl, sig, sizeof(sig)) || !b64(global_b64, gl, global, sizeof(global))) {
        return FW_SIG_BAD_FORMAT;
    }
    const bool hashed = sig[0] == 'E' && sig[1] == 'D';
    if (!hashed && !(sig[0] == 'E' && sig[1] == 'd')) {
        return FW_SIG_BAD_FORMAT;
    }
    if (memcmp(sig + 2, key + 2, 8) != 0) {
        return FW_SIG_WRONG_KEY;
    }
    const uint8_t *pk = key + 10;

    if (hashed) {
        uint8_t h[crypto_generichash_BYTES_MAX];
        crypto_generichash(h, sizeof(h), (const uint8_t *)sums, sums_len, NULL, 0);
        if (crypto_sign_verify_detached(sig + 10, h, sizeof(h), pk) != 0) {
            return FW_SIG_BAD_SIGNATURE;
        }
    } else if (crypto_sign_verify_detached(sig + 10, (const uint8_t *)sums, sums_len, pk) != 0) {
        return FW_SIG_BAD_SIGNATURE;
    }

    /* The trusted comment is signed together with the signature, so it cannot
     * be swapped: it is what ties the list to one release. */
    uint8_t signed_comment[crypto_sign_BYTES + COMMENT_MAX];
    const size_t clen = tl - prefix;
    memcpy(signed_comment, sig + 10, crypto_sign_BYTES);
    memcpy(signed_comment + crypto_sign_BYTES, trusted + prefix, clen);
    if (crypto_sign_verify_detached(global, signed_comment, crypto_sign_BYTES + clen, pk) != 0) {
        return FW_SIG_BAD_SIGNATURE;
    }
    char want[COMMENT_MAX];
    const int wl = snprintf(want, sizeof(want), RELEASE_PREFIX "%s", release);
    if (wl < 0 || (size_t)wl != clen || memcmp(want, trusted + prefix, clen) != 0) {
        return FW_SIG_WRONG_RELEASE;
    }

    return find_sum(sums, sums_len, file, sha256) ? FW_SIG_OK : FW_SIG_NO_FILE;
}

const char *fw_sig_why(fw_sig_result_t r)
{
    switch (r) {
    case FW_SIG_OK:
        return "signature checked";
    case FW_SIG_BAD_FORMAT:
        return "the release signature cannot be read";
    case FW_SIG_WRONG_KEY:
        return "the release is signed with another key";
    case FW_SIG_BAD_SIGNATURE:
        return "the release signature does not match";
    case FW_SIG_WRONG_RELEASE:
        return "the signature is for another release";
    case FW_SIG_NO_FILE:
        return "the signed list has no image for this board";
    }
    return "the release signature cannot be checked";
}

bool fw_sig_expected(const char *release)
{
    /* A tag that cannot be compared, such as one with a suffix, is held to the
     * signature too: only a release known to be older goes without. */
    int cmp = 0;
    return !(fw_version_cmp(release, FW_SIG_FIRST, &cmp) && cmp < 0);
}
