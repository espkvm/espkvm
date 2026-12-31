/*
 * SPDX-FileCopyrightText: 2026 Evgenij Spitsyn and ESP-KVM contributors
 * SPDX-License-Identifier: Apache-2.0
 *
 * The release signature check against the real 0.99.4 release (fw_sig/, as
 * published) and against lists signed here with a throwaway key.
 */
#include "fw_sig.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "sodium.h"

static int fails;

/* The few libsodium files built for this test reach for its random source,
 * which nothing here uses (the keys come from fixed seeds), and its misuse
 * handler, which lives with sodium_init. */
void randombytes_buf(void *const buf, const size_t size)
{
    (void)buf;
    (void)size;
    abort();
}

void sodium_misuse(void)
{
    abort();
}

#define CHECK(c)                                                   \
    do {                                                           \
        if (!(c)) {                                                \
            printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #c);    \
            fails++;                                               \
        }                                                          \
    } while (0)

static char *slurp(const char *dir, const char *name, size_t *len)
{
    char path[512];
    snprintf(path, sizeof(path), "%s/%s", dir, name);
    FILE *f = fopen(path, "rb");
    if (!f) {
        printf("FAIL cannot open %s\n", path);
        exit(1);
    }
    fseek(f, 0, SEEK_END);
    const long n = ftell(f);
    fseek(f, 0, SEEK_SET);
    char *buf = malloc((size_t)n + 1);
    if (fread(buf, 1, (size_t)n, f) != (size_t)n) {
        exit(1);
    }
    buf[n] = '\0';
    fclose(f);
    if (len) {
        *len = (size_t)n;
    }
    return buf;
}

/* A minisign key and signature made here, so the cases the real release cannot
 * show (another key, the legacy algorithm, a changed comment) are covered. */
typedef struct {
    uint8_t pk[crypto_sign_PUBLICKEYBYTES];
    uint8_t sk[crypto_sign_SECRETKEYBYTES];
    uint8_t id[8];
    char pub_b64[80];
} test_key_t;

static void make_key(test_key_t *k, uint8_t seed_byte, uint8_t id_byte)
{
    uint8_t seed[crypto_sign_SEEDBYTES];
    memset(seed, seed_byte, sizeof(seed));
    crypto_sign_seed_keypair(k->pk, k->sk, seed);
    memset(k->id, id_byte, sizeof(k->id));
    uint8_t raw[42] = {'E', 'd'};
    memcpy(raw + 2, k->id, 8);
    memcpy(raw + 10, k->pk, 32);
    sodium_bin2base64(k->pub_b64, sizeof(k->pub_b64), raw, sizeof(raw), sodium_base64_VARIANT_ORIGINAL);
}

/* @p alg "ED" (hashed) or "Ed"; @p comment the trusted comment; @p eol "\n" or "\r\n". */
static void sign(const test_key_t *k, const char *alg, const char *data, size_t len, const char *comment,
                 const char *eol, char *out, size_t out_len)
{
    uint8_t sig[74];
    sig[0] = (uint8_t)alg[0];
    sig[1] = (uint8_t)alg[1];
    memcpy(sig + 2, k->id, 8);
    if (alg[1] == 'D') {
        uint8_t h[crypto_generichash_BYTES_MAX];
        crypto_generichash(h, sizeof(h), (const uint8_t *)data, len, NULL, 0);
        crypto_sign_detached(sig + 10, NULL, h, sizeof(h), k->sk);
    } else {
        crypto_sign_detached(sig + 10, NULL, (const uint8_t *)data, len, k->sk);
    }
    uint8_t both[64 + 256];
    memcpy(both, sig + 10, 64);
    memcpy(both + 64, comment, strlen(comment));
    uint8_t global[64];
    crypto_sign_detached(global, NULL, both, 64 + strlen(comment), k->sk);
    char s1[128], s2[128];
    sodium_bin2base64(s1, sizeof(s1), sig, sizeof(sig), sodium_base64_VARIANT_ORIGINAL);
    sodium_bin2base64(s2, sizeof(s2), global, sizeof(global), sodium_base64_VARIANT_ORIGINAL);
    snprintf(out, out_len, "untrusted comment: test%s%s%strusted comment: %s%s%s%s", eol, s1, eol,
             comment, eol, s2, eol);
}

static const char LIST[] =
    "0000000000000000000000000000000000000000000000000000000000000001  espkvm-v.1.0.0-p4-eth-merged.bin\n"
    "abcdefABCDEF0123456789abcdefABCDEF0123456789abcdefABCDEF01234567  espkvm-v.1.0.0-p4-eth.bin\n"
    "1111111111111111111111111111111111111111111111111111111111111111 *espkvm-v.1.0.0-funcev.bin\n";

int main(int argc, char **argv)
{
    const char *dir = argc > 1 ? argv[1] : "fw_sig";
    const char *pubfile = argc > 2 ? argv[2] : "minisign.pub";
    uint8_t sha[32];

    /* The key built into the firmware is the one in the repository. */
    char *pub = slurp(".", pubfile, NULL);
    CHECK(strstr(pub, "\n" FW_SIG_PUBKEY "\n") != NULL);
    free(pub);

    /* The real 0.99.4 release, as published. */
    size_t sums_len;
    char *sums = slurp(dir, "sha256sums.txt", &sums_len);
    char *sig = slurp(dir, "sha256sums.txt.minisig", NULL);
    CHECK(fw_sig_check(FW_SIG_PUBKEY, sums, sums_len, sig, "v.0.99.4", "espkvm-v.0.99.4-p4-eth.bin", sha) ==
          FW_SIG_OK);
    CHECK(sha[0] == 0x4d && sha[1] == 0x86 && sha[31] == 0xe1);
    CHECK(fw_sig_check(FW_SIG_PUBKEY, sums, sums_len, sig, "v.0.99.4", "espkvm-v.0.99.4-funcev.bin", sha) ==
          FW_SIG_OK);
    /* Asked for another release: the signature is good, the release is not. */
    CHECK(fw_sig_check(FW_SIG_PUBKEY, sums, sums_len, sig, "v.0.99.3", "espkvm-v.0.99.4-p4-eth.bin", sha) ==
          FW_SIG_WRONG_RELEASE);
    CHECK(fw_sig_check(FW_SIG_PUBKEY, sums, sums_len, sig, "v.0.99.4", "espkvm-v.0.99.4-nothing.bin", sha) ==
          FW_SIG_NO_FILE);
    /* A part of a name is not the name. */
    CHECK(fw_sig_check(FW_SIG_PUBKEY, sums, sums_len, sig, "v.0.99.4", "p4-eth.bin", sha) == FW_SIG_NO_FILE);
    /* One changed byte in the list. */
    char *p = strstr(sums, "espkvm-v.0.99.4-p4-eth.bin") - 3;
    *p = *p == '0' ? '1' : '0';
    CHECK(fw_sig_check(FW_SIG_PUBKEY, sums, sums_len, sig, "v.0.99.4", "espkvm-v.0.99.4-p4-eth.bin", sha) ==
          FW_SIG_BAD_SIGNATURE);
    *p = *p == '0' ? '1' : '0';
    /* The comment changed to name another release. */
    char *c = strstr(sig, "v.0.99.4");
    c[7] = '5';
    CHECK(fw_sig_check(FW_SIG_PUBKEY, sums, sums_len, sig, "v.0.99.5", "espkvm-v.0.99.4-p4-eth.bin", sha) ==
          FW_SIG_BAD_SIGNATURE);
    c[7] = '4';
    /* Not a signature at all. */
    CHECK(fw_sig_check(FW_SIG_PUBKEY, sums, sums_len, "nonsense", "v.0.99.4", "espkvm-v.0.99.4-p4-eth.bin",
                       sha) == FW_SIG_BAD_FORMAT);
    CHECK(fw_sig_check(FW_SIG_PUBKEY, sums, sums_len, "", "v.0.99.4", "espkvm-v.0.99.4-p4-eth.bin", sha) ==
          FW_SIG_BAD_FORMAT);
    CHECK(fw_sig_check("RWQ=", sums, sums_len, sig, "v.0.99.4", "espkvm-v.0.99.4-p4-eth.bin", sha) ==
          FW_SIG_BAD_FORMAT);
    free(sums);
    free(sig);

    /* Lists signed here. */
    test_key_t a, b;
    make_key(&a, 1, 0xA1);
    make_key(&b, 2, 0xB2);
    char ms[512];
    const size_t ll = strlen(LIST);
    for (int legacy = 0; legacy < 2; legacy++) {
        sign(&a, legacy ? "Ed" : "ED", LIST, ll, "ESP-KVM v.1.0.0", "\n", ms, sizeof(ms));
        CHECK(fw_sig_check(a.pub_b64, LIST, ll, ms, "v.1.0.0", "espkvm-v.1.0.0-p4-eth.bin", sha) == FW_SIG_OK);
        CHECK(sha[0] == 0xab && sha[1] == 0xcd && sha[31] == 0x67);
        CHECK(fw_sig_check(a.pub_b64, LIST, ll, ms, "v.1.0.0", "espkvm-v.1.0.0-funcev.bin", sha) == FW_SIG_OK);
        CHECK(sha[0] == 0x11);
        /* The other key with the same id is still the wrong key. */
        uint8_t raw[42] = {'E', 'd'};
        memcpy(raw + 2, a.id, 8);
        memcpy(raw + 10, b.pk, 32);
        char other[80];
        sodium_bin2base64(other, sizeof(other), raw, sizeof(raw), sodium_base64_VARIANT_ORIGINAL);
        CHECK(fw_sig_check(other, LIST, ll, ms, "v.1.0.0", "espkvm-v.1.0.0-p4-eth.bin", sha) ==
              FW_SIG_BAD_SIGNATURE);
        CHECK(fw_sig_check(b.pub_b64, LIST, ll, ms, "v.1.0.0", "espkvm-v.1.0.0-p4-eth.bin", sha) ==
              FW_SIG_WRONG_KEY);
        /* A list cut short. */
        CHECK(fw_sig_check(a.pub_b64, LIST, ll - 10, ms, "v.1.0.0", "espkvm-v.1.0.0-p4-eth.bin", sha) ==
              FW_SIG_BAD_SIGNATURE);
    }
    /* Windows line ends in the signature file. */
    sign(&a, "ED", LIST, ll, "ESP-KVM v.1.0.0", "\r\n", ms, sizeof(ms));
    CHECK(fw_sig_check(a.pub_b64, LIST, ll, ms, "v.1.0.0", "espkvm-v.1.0.0-p4-eth.bin", sha) == FW_SIG_OK);
    /* A comment that only starts with the release. */
    sign(&a, "ED", LIST, ll, "ESP-KVM v.1.0.0-evil", "\n", ms, sizeof(ms));
    CHECK(fw_sig_check(a.pub_b64, LIST, ll, ms, "v.1.0.0", "espkvm-v.1.0.0-p4-eth.bin", sha) ==
          FW_SIG_WRONG_RELEASE);

    /* Which releases must be signed. */
    CHECK(!fw_sig_expected("v.0.87.0"));
    CHECK(!fw_sig_expected("v.0.50.1"));
    CHECK(fw_sig_expected("v.0.88.0"));
    CHECK(fw_sig_expected("v.0.99.4"));
    CHECK(fw_sig_expected("v.1.0.0"));
    CHECK(fw_sig_expected("v.1.0.0-rc1"));
    CHECK(fw_sig_expected("nonsense"));

    for (int r = FW_SIG_OK; r <= FW_SIG_NO_FILE; r++) {
        CHECK(fw_sig_why((fw_sig_result_t)r)[0] != '\0');
    }

    if (fails) {
        printf("%d release signature check(s) failed\n", fails);
        return 1;
    }
    printf("release signature tests passed\n");
    return 0;
}
