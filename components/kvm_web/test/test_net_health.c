/*
 * SPDX-FileCopyrightText: 2026 Evgenij Spitsyn and ESP-KVM contributors
 * SPDX-License-Identifier: Apache-2.0
 *
 * When the network guard counts the device as on a network.
 */
#include <stdio.h>

#include "net_health.h"

static int asked;
static bool yes(void) { asked++; return true; }
static bool no(void) { asked++; return false; }

static int fails;
#define CHECK(c)                                                    \
    do {                                                            \
        if (!(c)) {                                                 \
            printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #c);     \
            fails++;                                                \
        }                                                           \
    } while (0)

int main(void)
{
    /* a LAN gateway that answers, or an IPv6-only network */
    CHECK(net_health_on_network(false, false, false, yes, no));
    CHECK(net_health_on_network(false, false, false, no, yes));
    CHECK(!net_health_on_network(false, false, false, no, no));

    /* only the target's cable: its gateway counts for nothing and is not
       even asked */
    asked = 0;
    CHECK(!net_health_on_network(false, false, true, yes, no));
    CHECK(asked == 1); /* only the IPv6 check */

    /* the cable carries the IPv4 default route on an IPv6-only LAN: the LAN's
       IPv6 address still counts */
    CHECK(net_health_on_network(false, false, true, no, yes));

    /* the device's own hotspot, with or without the cable */
    CHECK(net_health_on_network(true, true, true, no, no));
    CHECK(!net_health_on_network(true, false, false, yes, yes));

    /* the watchdog, for a Wi-Fi station (auto_mode false) or Auto mode */
    CHECK(net_health_wd_station(false, false, true, true));  /* a network to join */
    CHECK(net_health_wd_station(false, false, false, false)); /* nothing to lose */
    CHECK(!net_health_wd_station(false, false, false, true)); /* nothing to gain */
    CHECK(!net_health_wd_station(false, true, false, true));  /* a station has no use for a cable */
    CHECK(net_health_wd_station(true, true, false, true));    /* a cable in */
    CHECK(!net_health_wd_station(true, false, false, true));
    CHECK(net_health_wd_station(true, false, false, false));

    puts(fails ? "net_health: FAILED" : "net_health: ok");
    return fails != 0;
}
