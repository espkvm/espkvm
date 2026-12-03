/*
 * SPDX-FileCopyrightText: 2026 Evgenij Spitsyn and ESP-KVM contributors
 * SPDX-License-Identifier: Apache-2.0
 *
 * The USB network's transmit retry backs off only for a retry it set.
 */
#include <stdio.h>

#include "../usb_net_retry.h"

static int failures;
#define CHECK(c)                                                       \
    do {                                                               \
        if (!(c)) {                                                    \
            printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #c);         \
            failures++;                                                \
        }                                                              \
    } while (0)

static bool s_armed;
static uint32_t s_armed_us;

/* esp_timer_start_once: refused while the timer is running. */
static bool start(uint32_t us)
{
    if (s_armed) {
        return false;
    }
    s_armed = true;
    s_armed_us = us;
    return true;
}

int main(void)
{
    uint32_t d = USB_NET_RETRY_US;
    d = usb_net_retry(d, start);
    CHECK(s_armed_us == USB_NET_RETRY_US && d == 2 * USB_NET_RETRY_US);
    /* Frames written while that retry waits find the buffers full again. */
    for (int i = 0; i < 8; i++) {
        d = usb_net_retry(d, start);
    }
    CHECK(d == 2 * USB_NET_RETRY_US);
    s_armed = false; /* it fires */
    d = usb_net_retry(d, start);
    CHECK(s_armed_us == 2 * USB_NET_RETRY_US);

    /* Longer each time, up to the limit and no further. */
    for (int i = 0; i < 20; i++) {
        s_armed = false;
        d = usb_net_retry(d, start);
        CHECK(s_armed_us <= USB_NET_RETRY_MAX_US && d <= USB_NET_RETRY_MAX_US);
    }
    CHECK(s_armed_us == USB_NET_RETRY_MAX_US);
    if (failures) {
        printf("usb_net retry: %d failure(s)\n", failures);
        return 1;
    }
    printf("usb_net retry: all passed\n");
    return 0;
}
