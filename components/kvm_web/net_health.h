/*
 * SPDX-FileCopyrightText: 2026 Evgenij Spitsyn and ESP-KVM contributors
 * SPDX-License-Identifier: Apache-2.0
 *
 * Whether the device is on a network, as net_guard.c's trial and watchdog ask
 * it. The network over the target's USB cable does not count: the target's
 * gateway answering says nothing about the network the operator reaches the
 * device on, and counting it would keep a change that cut the device off its
 * LAN, or leave a Wi-Fi chip that went quiet without its restart. Somebody
 * working over the cable keeps a change by opening the console. A routable IPv6
 * address still counts while the cable carries the IPv4 default route: the
 * USB link has no IPv6, so that address is on the LAN (an IPv6-only network).
 */
#pragma once

#include <stdbool.h>

/**
 * @param hotspot     the device runs its own hotspot
 * @param hotspot_up  that hotspot is up: whoever uses it is next to the device
 * @param usb_only    the USB network carries the default route, so no Ethernet
 *                    or Wi-Fi link has an IPv4 address
 * @param gateway     asks the default route's gateway (takes a moment)
 * @param ipv6        the Ethernet or Wi-Fi link has a routable IPv6 address
 */
static inline bool net_health_on_network(bool hotspot, bool hotspot_up, bool usb_only,
                                         bool (*gateway)(void), bool (*ipv6)(void))
{
    if (hotspot) {
        return hotspot_up;
    }
    if (usb_only) {
        return ipv6();
    }
    return gateway() || ipv6();
}

/**
 * Whether the watchdog may restart a Wi-Fi station, or Ethernet with Wi-Fi as
 * the backup (Auto), that is not on a network. Not while the USB link is up
 * with nothing a restart could bring up: no Wi-Fi network set up and, in Auto
 * mode, no Ethernet cable in. That restart would only cut the link the device
 * is used over. Without the USB link it still may, as before.
 *
 * @param auto_mode   Ethernet with Wi-Fi as the backup, else a Wi-Fi station
 * @param eth_up      the Ethernet cable is in (Auto mode)
 * @param wifi_known  a Wi-Fi network is set up to join
 * @param usb_up      the target has the USB link on
 */
static inline bool net_health_wd_station(bool auto_mode, bool eth_up, bool wifi_known,
                                         bool usb_up)
{
    return wifi_known || !usb_up || (auto_mode && eth_up);
}
