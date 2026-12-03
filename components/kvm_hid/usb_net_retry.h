/*
 * SPDX-FileCopyrightText: 2026 Evgenij Spitsyn and ESP-KVM contributors
 * SPDX-License-Identifier: Apache-2.0
 *
 * How long usb_net.c waits before looking at the NCM transmit buffers again:
 * a few 512-byte packets' time at first, then longer each time, because a
 * target that has not turned the data interface on yet takes nothing until it
 * does.
 */
#pragma once

#include <stdbool.h>
#include <stdint.h>

#define USB_NET_RETRY_US 250
#define USB_NET_RETRY_MAX_US 50000

/**
 * Set a retry @p delay_us from now with @p start, which fails while one is set
 * already. Only a retry that was set backs off: a frame written while one waits
 * does not push the next one further out.
 * @return the delay for the retry after this one
 */
static inline uint32_t usb_net_retry(uint32_t delay_us, bool (*start)(uint32_t us))
{
    if (!start(delay_us)) {
        return delay_us;
    }
    return delay_us >= USB_NET_RETRY_MAX_US / 2 ? USB_NET_RETRY_MAX_US : delay_us * 2;
}
