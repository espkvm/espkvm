/*
 * SPDX-FileCopyrightText: 2026 Evgenij Spitsyn and ESP-KVM contributors
 * SPDX-License-Identifier: Apache-2.0
 */
#include "usb_budget.h"

#include <stddef.h>

/* One endpoint: its max packet at high speed and at full speed. */
typedef struct {
    uint16_t hs, fs;
} ep_size_t;

typedef struct {
    const char *name;
    ep_size_t in[2];  /* a zero size ends the list */
    ep_size_t out[1];
} fn_cost_t;

#define BULK {512, 64}
#define HID {64, 64}

static const fn_cost_t k_cost[KVM_USB_FN_COUNT] = {
    [KVM_USB_FN_KEYBOARD] = {"keyboard", {HID}, {{0}}},
    [KVM_USB_FN_POINTER] = {"mouse", {HID}, {{0}}},
    [KVM_USB_FN_REL_MOUSE] = {"relative mouse", {HID}, {{0}}},
    [KVM_USB_FN_PAD] = {"gamepad", {HID}, {HID}},
    [KVM_USB_FN_MSC] = {"virtual media", {BULK}, {BULK}},
    /* the notify endpoint, then the data pair */
    [KVM_USB_FN_SERIAL] = {"serial port", {{16, 16}, BULK}, {BULK}},
    /* isochronous OUT only: 6 frames a microframe, or 1 ms of 48 kHz stereo */
    [KVM_USB_FN_SPEAKER] = {"speaker", {{0}}, {{28, 196}}},
    [KVM_USB_FN_VIDEO] = {"USB screen sharing", {BULK}, {BULK}},
    /* like the serial port: 16 bytes is the speed-change notification whole */
    [KVM_USB_FN_NET] = {"USB network", {{16, 16}, BULK}, {BULK}},
};

#define EP0_SIZE 64

const char *kvm_usb_fn_name(kvm_usb_fn_t fn)
{
    return fn < KVM_USB_FN_COUNT ? k_cost[fn].name : "?";
}

void kvm_usb_fn_eps(kvm_usb_fn_t fn, int *in, int *out)
{
    int i = 0, o = 0;
    if (fn < KVM_USB_FN_COUNT) {
        for (size_t k = 0; k < 2; k++) {
            i += k_cost[fn].in[k].hs != 0;
        }
        o = k_cost[fn].out[0].hs != 0;
    }
    if (in) {
        *in = i;
    }
    if (out) {
        *out = o;
    }
}

static int words(int bytes)
{
    return (bytes + 3) / 4;
}

void kvm_usb_budget(uint32_t fns, bool high_speed, kvm_usb_budget_t *out)
{
    int in = 0;
    int tx = words(EP0_SIZE);
    int largest_out = EP0_SIZE;
    for (int f = 0; f < KVM_USB_FN_COUNT; f++) {
        if (!(fns & KVM_USB_FN_BIT(f))) {
            continue;
        }
        for (size_t k = 0; k < 2; k++) {
            const ep_size_t *e = &k_cost[f].in[k];
            if (e->hs) {
                in++;
                tx += words(high_speed ? e->hs : e->fs);
            }
        }
        const ep_size_t *e = &k_cost[f].out[0];
        if (e->hs) {
            const int sz = 4 * words(high_speed ? e->hs : e->fs);
            if (sz > largest_out) {
                largest_out = sz;
            }
        }
    }
    /* calc_device_grxfsiz(), and buffer DMA's one word per endpoint and
     * direction. Both as in dcd_dwc2.c. */
    const int rx = 13 + 1 + 2 * (largest_out / 4 + 1) + 2 * KVM_USB_EP_COUNT;
    const int dma = 2 * KVM_USB_EP_COUNT;
    out->in_used = in;
    out->in_max = KVM_USB_IN_EPS;
    out->fifo_used = dma + rx + tx;
    out->fifo_max = KVM_USB_FIFO_WORDS;
    out->fits = in <= KVM_USB_IN_EPS && out->fifo_used <= KVM_USB_FIFO_WORDS;
}

bool kvm_usb_net_fits(int legacy, int pad)
{
    return kvm_usb_fns_from_settings(legacy, pad, 0, 0, 0, false, 1, 0) &
           KVM_USB_FN_BIT(KVM_USB_FN_NET);
}

uint32_t kvm_usb_fns_from_settings(int legacy, int pad, int msc, int serial, int speaker,
                                   bool video, int net, int rel)
{
    const bool pad_alone = pad == 2 || pad == 4 || pad == 5;
    if (pad_alone) {
        return KVM_USB_FN_BIT(KVM_USB_FN_PAD);
    }
    if (legacy) {
        return KVM_USB_FN_BIT(KVM_USB_FN_KEYBOARD);
    }
    uint32_t fns = KVM_USB_FN_BIT(KVM_USB_FN_KEYBOARD) |
                   KVM_USB_FN_BIT(rel ? KVM_USB_FN_REL_MOUSE : KVM_USB_FN_POINTER);
    if (pad == 1 || pad == 3) {
        fns |= KVM_USB_FN_BIT(KVM_USB_FN_PAD);
    }
    if (msc) {
        fns |= KVM_USB_FN_BIT(KVM_USB_FN_MSC);
    }
    if (serial) {
        fns |= KVM_USB_FN_BIT(KVM_USB_FN_SERIAL);
    }
    if (speaker) {
        fns |= KVM_USB_FN_BIT(KVM_USB_FN_SPEAKER);
    }
    if (video) {
        fns |= KVM_USB_FN_BIT(KVM_USB_FN_VIDEO);
    }
    if (net) {
        fns |= KVM_USB_FN_BIT(KVM_USB_FN_NET);
    }
    return fns;
}

uint32_t kvm_usb_budget_trim(uint32_t fns, bool high_speed, uint32_t *dropped)
{
    static const kvm_usb_fn_t order[] = {
        KVM_USB_FN_VIDEO, KVM_USB_FN_SERIAL, KVM_USB_FN_SPEAKER,
        KVM_USB_FN_PAD,   KVM_USB_FN_MSC,    KVM_USB_FN_NET,
    };
    uint32_t gone = 0;
    kvm_usb_budget_t b;
    kvm_usb_budget(fns, high_speed, &b);
    for (size_t i = 0; !b.fits && i < sizeof(order) / sizeof(order[0]); i++) {
        const uint32_t bit = KVM_USB_FN_BIT(order[i]);
        if (fns & bit) {
            fns &= ~bit;
            gone |= bit;
            kvm_usb_budget(fns, high_speed, &b);
        }
    }
    if (dropped) {
        *dropped = gone;
    }
    return fns;
}
