/*
 * SPDX-FileCopyrightText: 2026 Evgenij Spitsyn and ESP-KVM contributors
 * SPDX-License-Identifier: Apache-2.0
 *
 * A network link over the target's USB cable (CDC NCM), for a device with no
 * cable of its own. The target shares its connection on it (macOS Internet
 * Sharing, NetworkManager "shared", Windows ICS) and hands out an address by
 * DHCP; this side is a DHCP client like the Ethernet port.
 */
#pragma once

#include <stdbool.h>

#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

/**
 * Make the network interface. Called before the USB stack starts, when the
 * descriptor has the network function.
 */
esp_err_t usb_net_init(void);

/** The target's end of the link, 12 hex digits, for the descriptor's MAC string. */
const char *usb_net_host_mac(void);

/** The target turned the network's data interface on or off, or the bus reset or went away. */
void usb_net_link(bool on);

/** The target suspended the bus (went to sleep) or resumed it. The link is up
 * while the data interface is on and the bus is not suspended. */
void usb_net_suspend(bool suspended);

typedef struct {
    bool present; /**< the function is in this boot's USB descriptor */
    bool up;      /**< the target has the link on and is awake */
    bool active;  /**< it carries the default route: no Ethernet or WiFi is up */
    char ip4[16]; /**< the address the target's DHCP server gave, "" before one */
    /** Why there is no address although the target offered one: "" none,
     *  "subnet" (Ethernet or Wi-Fi is on it), "range" (the tailnet's or the
     *  hotspot's). Cleared by the next address taken. */
    const char *dropped;
} usb_net_status_t;

/** Where the link stands, for the console's network status. */
void usb_net_status(usb_net_status_t *out);

#ifdef __cplusplus
}
#endif
