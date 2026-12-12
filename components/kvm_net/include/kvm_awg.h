/*
 * SPDX-FileCopyrightText: 2026 Evgenij Spitsyn and ESP-KVM contributors
 * SPDX-License-Identifier: Apache-2.0
 *
 * AmneziaWG: WireGuard whose packets do not look like WireGuard. The keys and
 * the cryptography are WireGuard's own; what changes is the outside of each
 * datagram. Versions 1.0 to 3.1 of the protocol:
 *
 *   Jc, Jmin, Jmax   that many datagrams of random bytes before each handshake
 *   I1..I5           datagrams built from tags (<b 0x..>, <r n>, ...) before those
 *   S1..S4           random bytes before each kind of message
 *   H1..H4           the type field: a number or a range, not 1..4
 *   HeaderProtectionKey  ChaCha20 over the message headers (all of a
 *                    handshake, the first 16 bytes of data), its nonce the
 *                    first 12 random bytes
 *   RandomTrailers   random bytes after handshake messages
 *
 * Plain C with no lwIP in it, so a host test can run it (test/test_awg.c).
 * kvm_wg.c joins it to wireguard_lwip's wire hook.
 */
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* The WireGuard message types, as wireguard_lwip numbers them. */
#define KVM_AWG_INIT 1
#define KVM_AWG_RESPONSE 2
#define KVM_AWG_COOKIE 3
#define KVM_AWG_DATA 4

#define KVM_AWG_IPACKETS 5
/* The largest datagram it builds: a junk or I packet. */
#define KVM_AWG_MAX_PACKET 1400

typedef struct {
    uint32_t lo, hi;
} kvm_awg_range_t;

typedef struct {
    uint32_t jc, jmin, jmax;
    uint16_t s[4];          /* S1..S4, by message type - 1 */
    kvm_awg_range_t h[4];   /* H1..H4, by message type - 1 */
    char *ipacket[KVM_AWG_IPACKETS]; /* I1..I5, checked; NULL when not set */
    bool trailers;          /* RandomTrailers */
    bool hp;                /* a HeaderProtectionKey is set */
    uint8_t hp_key[32];
} kvm_awg_t;

/**
 * Read the AmneziaWG options: "Key = Value" lines, as an AmneziaWG .conf has
 * them. @p hp_key is the HeaderProtectionKey kept apart (base64), may be NULL
 * or empty. Fills @p cfg (free it with kvm_awg_clear) and returns true; on a
 * bad line returns false with the reason in @p err.
 */
bool kvm_awg_parse(kvm_awg_t *cfg, const char *text, const char *hp_key, char *err, size_t err_n);
void kvm_awg_clear(kvm_awg_t *cfg);
/** Does it differ from plain WireGuard at all? */
bool kvm_awg_active(const kvm_awg_t *cfg);

/** The type field for a message of @p type: H picks one value of its range. */
uint32_t kvm_awg_header(const kvm_awg_t *cfg, uint8_t type);

/**
 * A received datagram: which message it holds (KVM_AWG_*, 0 if none), where
 * it starts and how long it is. Undoes the header protection in place.
 */
uint8_t kvm_awg_input(const kvm_awg_t *cfg, uint8_t *data, size_t len, size_t *offset, size_t *msg_len);

/** Random bytes before a message of @p type (S1..S4). */
size_t kvm_awg_prefix(const kvm_awg_t *cfg, uint8_t type);
/** A random trailer length for a datagram of @p size bytes so far (0 if off). */
size_t kvm_awg_trailer(const kvm_awg_t *cfg, uint8_t type, size_t size);
/**
 * Finish a datagram laid out as [prefix][message, msg_len bytes][trailer]:
 * fill the prefix and the trailer, protect the message's header.
 */
void kvm_awg_seal(const kvm_awg_t *cfg, uint8_t type, uint8_t *dgram, size_t msg_len, size_t trailer);

/** The length of one junk datagram: random, from Jmin up to Jmax. */
size_t kvm_awg_junk_len(const kvm_awg_t *cfg);
/** Build I packet @p i (0..4) into @p out: its length, 0 when it is not set. */
size_t kvm_awg_ipacket(const kvm_awg_t *cfg, int i, uint8_t *out, size_t cap);

/** Provided by the platform: @p n random bytes. */
void kvm_awg_random(void *buf, size_t n);

#ifdef __cplusplus
}
#endif
