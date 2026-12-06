/*
 * SPDX-FileCopyrightText: 2026 Evgenij Spitsyn and ESP-KVM contributors
 * SPDX-License-Identifier: Apache-2.0
 *
 * What fits on the target's USB port.
 *
 * The P4's high-speed USB controller has two limits. It has 7 IN endpoints
 * besides the control one, and one 4 KB FIFO shared by all endpoints. Each USB
 * function costs some of both. This file holds the cost of each function and
 * does the FIFO math the way TinyUSB's DWC2 driver does it (dcd_dwc2.c,
 * dfifo_alloc), so a set that passes here also opens there.
 *
 * The settings check refuses a set that does not fit, and the descriptor
 * builder takes its endpoint numbers in the same order. Pure C, tested on a
 * host.
 */
#pragma once

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/**
 * The USB functions. Bit numbers are part of the REST API (GET /api/v1/usb)
 * and the console, so a new function is added at the end. The descriptor puts
 * them in this order except that screen sharing goes last (usb_hid.c).
 */
typedef enum {
    KVM_USB_FN_KEYBOARD = 0,
    KVM_USB_FN_POINTER,   /**< absolute mouse + media keys */
    KVM_USB_FN_REL_MOUSE, /**< relative mouse + media keys, in place of the absolute one */
    KVM_USB_FN_PAD,       /**< gamepad next to the keyboard and mouse */
    KVM_USB_FN_MSC,       /**< virtual media */
    KVM_USB_FN_SERIAL,    /**< serial port (CDC ACM) */
    KVM_USB_FN_SPEAKER,   /**< sound from the target (UAC2) */
    KVM_USB_FN_VIDEO,     /**< USB screen sharing */
    KVM_USB_FN_NET,       /**< network over USB (CDC NCM) */
    KVM_USB_FN_COUNT,
} kvm_usb_fn_t;

#define KVM_USB_FN_BIT(f) (1u << (f))
/* The keyboard and the mouse in absolute mode; relative mode has
 * KVM_USB_FN_REL_MOUSE in place of the pointer. */
#define KVM_USB_FNS_HID (KVM_USB_FN_BIT(KVM_USB_FN_KEYBOARD) | KVM_USB_FN_BIT(KVM_USB_FN_POINTER))

/** The P4 high-speed controller (TinyUSB dwc2_esp32.h). */
#define KVM_USB_IN_EPS 7         /**< IN endpoints besides EP0 */
#define KVM_USB_EP_COUNT 16      /**< endpoints per direction, EP0 included */
#define KVM_USB_FIFO_WORDS 1024  /**< 32-bit words */

typedef struct {
    int in_used;     /**< IN endpoints, EP0 not counted */
    int in_max;      /**< KVM_USB_IN_EPS */
    int fifo_used;   /**< words: RX FIFO + every TX FIFO + the DMA reserve */
    int fifo_max;    /**< KVM_USB_FIFO_WORDS */
    bool fits;
} kvm_usb_budget_t;

/** Name of a function for messages and the console. */
const char *kvm_usb_fn_name(kvm_usb_fn_t fn);

/** IN and OUT endpoints @p fn takes. */
void kvm_usb_fn_eps(kvm_usb_fn_t fn, int *in, int *out);

/** Weigh a set of functions (KVM_USB_FN_BIT mask). */
void kvm_usb_budget(uint32_t fns, bool high_speed, kvm_usb_budget_t *out);

/**
 * The functions the settings ask for.
 * @param legacy   usb_legacy: the old-BIOS keyboard, alone
 * @param pad      usb_pad: 0 off, 1 and 3 next to the keyboard, 2, 4 and 5 alone
 * @param msc      msc_enable
 * @param serial   usb_serial, 0 = off
 * @param speaker  aud_usb
 * @param video    whether this firmware has USB screen sharing
 * @param net      usb_net
 * @param rel      mouse_mode is relative: the relative mouse instead of the
 *                 absolute one. The port has one mouse at a time.
 */
uint32_t kvm_usb_fns_from_settings(int legacy, int pad, int msc, int serial, int speaker,
                                   bool video, int net, int rel);

/**
 * Whether the old BIOS keyboard (@p legacy) and the gamepad choice (@p pad)
 * leave the USB network room on the port: not with either of them alone.
 */
bool kvm_usb_net_fits(int legacy, int pad);

/**
 * Drop functions until the set fits, in this order: USB screen sharing, then
 * the serial port, the speaker, the gamepad, virtual media, the USB network.
 * The keyboard and mice always stay. A stored set can be over the limit after
 * an update or a profile switch, and the target must never lose its keyboard
 * over it. The network goes last because it may be the only way to reach the
 * device.
 * @param dropped  set to the functions taken out; may be NULL
 */
uint32_t kvm_usb_budget_trim(uint32_t fns, bool high_speed, uint32_t *dropped);

#ifdef __cplusplus
}
#endif
