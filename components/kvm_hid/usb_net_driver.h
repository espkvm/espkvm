/*
 * SPDX-FileCopyrightText: 2026 Evgenij Spitsyn and ESP-KVM contributors
 * SPDX-License-Identifier: Apache-2.0
 *
 * The NCM class driver usb_net.c puts in front of TinyUSB's, for
 * usbd_app_driver_get_cb.
 */
#pragma once

#include "sdkconfig.h"

#if CONFIG_KVM_ENABLE_USB_NET
#include "device/usbd_pvt.h"

extern const usbd_class_driver_t usb_net_driver;
#endif
