/*
 * SPDX-FileCopyrightText: 2026 Evgenij Spitsyn and ESP-KVM contributors
 * SPDX-License-Identifier: Apache-2.0
 *
 * AmneziaWG options and datagrams (kvm_awg.c), on a host.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "chacha20.h"
#include "kvm_awg.h"

static int failures;

#define CHECK(cond)                                                 \
    do {                                                            \
        if (!(cond)) {                                              \
            printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); \
            failures++;                                             \
        }                                                           \
    } while (0)

/* A fixed generator, so a failure repeats. */
static uint32_t s_seed = 12345;
void kvm_awg_random(void *buf, size_t n)
{
    uint8_t *b = buf;
    for (size_t i = 0; i < n; i++) {
        s_seed = s_seed * 1103515245u + 12345u;
        b[i] = (uint8_t)(s_seed >> 16);
    }
}

static void hex(const char *s, uint8_t *out)
{
    for (size_t i = 0; s[2 * i]; i++) {
        unsigned v;
        sscanf(s + 2 * i, "%2x", &v);
        out[i] = (uint8_t)v;
    }
}

/* What an AmneziaWG 3.1 server made by the Amnezia app hands a client. */
static const char k_amnezia_31[] =
    "Jc = 5\n"
    "Jmin = 10\n"
    "Jmax = 50\n"
    "S1 = 12\n"
    "S2 = 12\n"
    "S3 = 12\n"
    "S4 = 12\n"
    "H1 = 1\n"
    "H2 = 2\n"
    "H3 = 3\n"
    "H4 = 4\n"
    "I1 = <r 2><b 0x858000010001000000000669636c6f756403636f6d0000010001c00c000100010000105a00044d583737>\n"
    "I2 = \n"
    "I3 = \n"
    "I4 = \n"
    "I5 = \n"
    "ContentPaddingAddition = 10-100\n"
    "RekeyAfterTime = 100-120\n"
    "RekeyTimeout = 3-7\n"
    "RejectAfterTime = 150-180\n"
    "KeepaliveTimeout = 5-15\n"
    "MaxHandshakeAttempts = 15-20\n"
    "RandomTrailers = on\n"
    "DisableCookies = on\n";

/* The same key three ways: base64, and hex as `awg show` prints it. */
static const char k_key_b64[] = "AAECAwQFBgcICQoLDA0ODxAREhMUFRYXGBkaGxwdHh8=";
static const char k_key_hex[] = "000102030405060708090a0b0c0d0e0f101112131415161718191a1b1c1d1e1f";

static void test_chacha_ietf(void)
{
    /* Checked against an independent ChaCha20 (Python's cryptography, nonce =
     * 4 zero counter bytes + these 12): key 0..31, nonce 100..111. */
    uint8_t key[32], nonce[12], ks[160] = {0}, want[16];
    for (int i = 0; i < 32; i++) key[i] = (uint8_t)i;
    for (int i = 0; i < 12; i++) nonce[i] = (uint8_t)(100 + i);
    struct chacha20_ctx ctx;
    chacha20_init_ietf(&ctx, key, nonce);
    chacha20(&ctx, ks, ks, sizeof(ks));
    hex("efda33228dc01766bbaba892678fc9c4", want);
    CHECK(memcmp(ks, want, 16) == 0);
    hex("d4df13cf61129815a77d352ca18b7dea", want);
    CHECK(memcmp(ks + 140, want, 16) == 0); /* past the first two blocks */
}

static void test_parse(void)
{
    kvm_awg_t c;
    char err[128];

    CHECK(kvm_awg_parse(&c, "", NULL, err, sizeof(err)));
    CHECK(!kvm_awg_active(&c)); /* nothing set = plain WireGuard */
    CHECK(kvm_awg_header(&c, KVM_AWG_INIT) == 1 && kvm_awg_header(&c, KVM_AWG_DATA) == 4);
    kvm_awg_clear(&c);

    CHECK(kvm_awg_parse(&c, k_amnezia_31, k_key_b64, err, sizeof(err)));
    CHECK(err[0] == '\0');
    CHECK(kvm_awg_active(&c));
    CHECK(c.jc == 5 && c.jmin == 10 && c.jmax == 50);
    CHECK(c.s[0] == 12 && c.s[3] == 12);
    CHECK(c.trailers && c.hp);
    CHECK(c.hp_key[0] == 0 && c.hp_key[31] == 31);
    CHECK(c.ipacket[0] && !c.ipacket[1]);
    uint8_t pkt[KVM_AWG_MAX_PACKET];
    CHECK(kvm_awg_ipacket(&c, 0, pkt, sizeof(pkt)) == 2 + 42); /* <r 2> + the bytes */
    CHECK(pkt[2] == 0x85 && pkt[3] == 0x80 && pkt[43] == 0x37);
    CHECK(kvm_awg_ipacket(&c, 1, pkt, sizeof(pkt)) == 0);
    kvm_awg_clear(&c);

    /* The key belongs in its own field, never in the options text. */
    CHECK(!kvm_awg_parse(&c, "S1=12\nS2=12\nS3=12\nS4=12\nHeaderProtectionKey = 000102030405060708090a0b0c0d0e0f101112131415161718191a1b1c1d1e1f", NULL, err, sizeof(err)));
    CHECK(strstr(err, "0001020304") == NULL);
    /* A key with a stray space or newline from a paste still works. */
    CHECK(kvm_awg_parse(&c, "S1=12\nS2=12\nS3=12\nS4=12", " 000102030405060708090a0b0c0d0e0f101112131415161718191a1b1c1d1e1f\n", err, sizeof(err)));
    /* A bad key is not repeated in the error. */
    CHECK(!kvm_awg_parse(&c, "S1=12\nS2=12\nS3=12\nS4=12", "AAECAwQFBgcICQoLDA0ODxAREhMUFRYXGBkaGxwdHh8=x", err, sizeof(err)));
    CHECK(strstr(err, "AAECAw") == NULL);
    /* Header protection needs S1-S4 of 12 or more. */
    CHECK(!kvm_awg_parse(&c, "S1=8\nS2=12\nS3=12\nS4=12", "AAECAwQFBgcICQoLDA0ODxAREhMUFRYXGBkaGxwdHh8=", err, sizeof(err)));
    CHECK(kvm_awg_parse(&c, "S1=12\nS2=12\nS3=12\nS4=12", "000102030405060708090a0b0c0d0e0f101112131415161718191a1b1c1d1e1f", err, sizeof(err)));
    CHECK(c.hp && c.hp_key[16] == 16);
    kvm_awg_clear(&c);
    CHECK(kvm_awg_parse(&c, "S1=12\nS2=12\nS3=12\nS4=12", k_key_hex, err, sizeof(err)));
    CHECK(c.hp);
    kvm_awg_clear(&c);

    /* AmneziaWG 1.0: single headers, no S3/S4. Sections and comments are fine. */
    CHECK(kvm_awg_parse(&c, "[Interface]\n# comment\nJc = 4\r\nJmin = 40\nJmax = 70\nS1 = 52\nS2 = 16\n"
                            "H1 = 1580891204\nH2 = 1104355937\nH3 = 2017446512\nH4 = 389384713\n",
                        "", err, sizeof(err)));
    CHECK(c.h[0].lo == 1580891204u && c.h[0].hi == 1580891204u && c.s[2] == 0);
    kvm_awg_clear(&c);

    /* Ranges (2.0). */
    CHECK(kvm_awg_parse(&c, "H1 = 100-200\nH2 = 300-400\nH3 = 500\nH4 = 600-4000000000", NULL, err, sizeof(err)));
    for (int i = 0; i < 200; i++) {
        uint32_t h = kvm_awg_header(&c, KVM_AWG_INIT);
        CHECK(h >= 100 && h <= 200);
        h = kvm_awg_header(&c, KVM_AWG_DATA);
        CHECK(h >= 600 && h <= 4000000000u);
    }
    kvm_awg_clear(&c);

    /* Refused, each with a reason. */
    static const char *const bad[] = {
        "Jc = x",
        "Jmin = 60\nJmax = 50",
        "H1 = 5\nH2 = 5",                      /* overlap */
        "H1 = 1-10\nH2 = 10-20",               /* overlap at the edge */
        "H1 = 20-10",
        "I1 = <q 1>",                          /* unknown tag */
        "I1 = <b 0x123>",                      /* odd hex */
        "I1 = <r 5000>",                       /* too long */
        "S1 = 8\nS2 = 12\nS3 = 12\nS4 = 12\nHeaderProtectionKey = AAECAwQFBgcICQoLDA0ODxAREhMUFRYXGBkaGxwdHh8=",
        "HeaderProtectionKey = short",
        "RandomTrailers = maybe",
        "PrivateKey = abc",                    /* not ours to read here */
        "Jc 5",
    };
    for (size_t i = 0; i < sizeof(bad) / sizeof(bad[0]); i++) {
        err[0] = '\0';
        const bool ok = kvm_awg_parse(&c, bad[i], NULL, err, sizeof(err));
        CHECK(!ok);
        CHECK(err[0] != '\0');
        if (ok) printf("  accepted: %s\n", bad[i]);
        kvm_awg_clear(&c);
    }
}

/* A message of the given type as wireguard_lwip would hand it over: the type
 * field set, the rest filled with something recognisable. */
static size_t make_msg(const kvm_awg_t *c, uint8_t type, uint8_t *out)
{
    static const size_t sizes[] = {148, 92, 64, 32 + 64};
    const size_t n = sizes[type - 1];
    const uint32_t h = kvm_awg_header(c, type);
    out[0] = (uint8_t)h;
    out[1] = (uint8_t)(h >> 8);
    out[2] = (uint8_t)(h >> 16);
    out[3] = (uint8_t)(h >> 24);
    for (size_t i = 4; i < n; i++) out[i] = (uint8_t)(i * 7);
    return n;
}

static void round_trip(const char *opts, const char *key)
{
    kvm_awg_t c;
    char err[128];
    CHECK(kvm_awg_parse(&c, opts, key, err, sizeof(err)));
    for (uint8_t type = KVM_AWG_INIT; type <= KVM_AWG_DATA; type++) {
        for (int rep = 0; rep < 50; rep++) {
            uint8_t msg[256], dg[1024];
            const size_t n = make_msg(&c, type, msg);
            const size_t pre = kvm_awg_prefix(&c, type);
            const size_t tr = kvm_awg_trailer(&c, type, pre + n);
            CHECK(pre + n + tr <= 500 || tr == 0);
            memcpy(dg + pre, msg, n);
            kvm_awg_seal(&c, type, dg, n, tr);
            if (c.hp) {
                CHECK(memcmp(dg + pre, msg, 16) != 0); /* the header is hidden */
            }
            size_t off = 0, len = 0;
            const uint8_t got = kvm_awg_input(&c, dg, pre + n + tr, &off, &len);
            CHECK(got == type);
            CHECK(off == pre);
            CHECK(len == (type == KVM_AWG_DATA ? n + tr : n));
            CHECK(memcmp(dg + off, msg, n) == 0); /* back as it was, MACs and all */
        }
    }
    kvm_awg_clear(&c);
}

static void test_wire(void)
{
    round_trip("", NULL);
    round_trip(k_amnezia_31, k_key_b64);
    round_trip("Jc=3\nJmin=40\nJmax=70\nS1=52\nS2=16\nH1=1580891204\nH2=1104355937\nH3=2017446512\nH4=389384713", NULL);
    round_trip("S1=15\nS2=18\nS3=20\nS4=23\nH1=100-200\nH2=300-400\nH3=500-600\nH4=700-800", k_key_b64);
    round_trip("S1=0\nS2=0\nH1=5\nH2=6\nH3=7\nH4=8\nRandomTrailers=on", NULL);

    /* Not ours: a plain WireGuard packet against AmneziaWG options, and junk. */
    kvm_awg_t c;
    char err[128];
    CHECK(kvm_awg_parse(&c, "S1=52\nS2=16\nH1=1580891204\nH2=1104355937\nH3=2017446512\nH4=389384713", NULL, err, sizeof(err)));
    uint8_t plain[148] = {1};
    size_t off, len;
    CHECK(kvm_awg_input(&c, plain, sizeof(plain), &off, &len) == 0);
    uint8_t junk[40];
    kvm_awg_random(junk, sizeof(junk));
    CHECK(kvm_awg_input(&c, junk, sizeof(junk), &off, &len) == 0);
    CHECK(kvm_awg_input(&c, junk, 10, &off, &len) == 0);
    kvm_awg_clear(&c);

    /* Junk lengths: Jmin up to, not including, Jmax (as amneziawg-go). */
    CHECK(kvm_awg_parse(&c, "Jc=4\nJmin=10\nJmax=50", NULL, err, sizeof(err)));
    size_t lo = 1000, hi = 0;
    for (int i = 0; i < 2000; i++) {
        const size_t n = kvm_awg_junk_len(&c);
        lo = n < lo ? n : lo;
        hi = n > hi ? n : hi;
    }
    CHECK(lo == 10 && hi == 49);
    kvm_awg_clear(&c);
    CHECK(kvm_awg_parse(&c, "Jc=4\nJmin=30\nJmax=30", NULL, err, sizeof(err)));
    CHECK(kvm_awg_junk_len(&c) == 30);
    kvm_awg_clear(&c);

    /* Every tag. */
    CHECK(kvm_awg_parse(&c, "I2 = <b 0xc0ffee><t><rc 6><rd 5><r 3><dz 2><d><ds>", NULL, err, sizeof(err)));
    uint8_t p[64];
    const size_t n = kvm_awg_ipacket(&c, 1, p, sizeof(p));
    CHECK(n == 3 + 4 + 6 + 5 + 3 + 2);
    CHECK(p[0] == 0xc0 && p[2] == 0xee);
    for (int i = 7; i < 13; i++) CHECK((p[i] >= 'a' && p[i] <= 'z') || (p[i] >= 'A' && p[i] <= 'Z'));
    for (int i = 13; i < 18; i++) CHECK(p[i] >= '0' && p[i] <= '9');
    CHECK(p[21] == 0 && p[22] == 0);
    CHECK(kvm_awg_ipacket(&c, 1, p, 10) == 0); /* does not fit: nothing */
    kvm_awg_clear(&c);
}

int main(void)
{
    test_chacha_ietf();
    test_parse();
    test_wire();
    if (failures) {
        printf("%d failure(s)\n", failures);
        return 1;
    }
    printf("AmneziaWG: all checks passed\n");
    return 0;
}
