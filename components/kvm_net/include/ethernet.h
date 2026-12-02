/*
 * SPDX-FileCopyrightText: 2026 Evgenij Spitsyn and ESP-KVM contributors
 * SPDX-License-Identifier: Apache-2.0
 */
#pragma once

#include <stdbool.h>

#include "esp_err.h"

esp_err_t ethernet_init(void);

/**
 * Advertise the console over mDNS as <hostname>.local, under the service the
 * device actually serves (_https or _http). Called by whichever interface
 * becomes the active link - Ethernet or WiFi.
 */
void kvm_net_advertise(const char *hostname);

/**
 * The name another device already holds. mDNS on the LAN renames this device
 * to "<name>-2" when it finds its name taken, and Tailscale names it
 * "<name>-1". Each buffer gets the name it ended up with there, or "" when it
 * got the one it asked for.
 */
void kvm_net_name_taken(char *lan, size_t lan_len, char *tailnet, size_t tailnet_len);

/**
 * Told the IPv4 address the device just got, so it can be named in the TLS
 * certificate. Returns true if that was news (the recorder logs it).
 *
 * A callback rather than a direct call because the address is learned down here
 * in the network layer and the certificate lives up in the web layer, which
 * already depends on this one.
 */
/** Which lease an address is: each link's is named in the certificate. */
enum {
    KVM_IP4_MAIN,   /**< Ethernet, or the WiFi station in a WiFi mode */
    KVM_IP4_BACKUP, /**< the WiFi station standing by for Ethernet ("auto" mode) */
    KVM_IP4_USB,    /**< the network over the target's USB cable */
    KVM_IP4_LINKS,
};
typedef bool (*kvm_net_ip4_identity_cb_t)(const char *ip, int link);
void kvm_net_set_ip4_identity_cb(kvm_net_ip4_identity_cb_t cb);

/**
 * Hand a freshly-acquired IPv4 address to that callback, off the event task.
 * Called by whichever link came up; safe to call with no callback registered.
 * @p link is one of KVM_IP4_*.
 */
void kvm_net_record_ip4(const char *ip, int link);

/**
 * Current Ethernet link state. @p up is set to whether the cable is up, @p mbps
 * to the negotiated speed (10 or 100, 0 when down). Either pointer may be NULL.
 */
void kvm_eth_link(bool *up, int *mbps);

/**
 * Send a Wake-on-LAN magic packet to @p mac ("AA:BB:CC:DD:EE:FF") as a UDP
 * broadcast, to power on a target that has WoL enabled. Returns
 * ESP_ERR_INVALID_ARG for a malformed MAC.
 */
esp_err_t kvm_wol_send(const char *mac);/** Let only Ethernet answer the mDNS name while the cable is up ("auto"). */
void kvm_net_mdns_policy_soon(void);


