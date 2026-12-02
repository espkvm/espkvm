/*
 * Host test: which sets of USB functions fit on the P4's high-speed port.
 * The FIFO figures are worked out by hand from dcd_dwc2.c.
 */
#include "usb_budget.h"

#include <stdio.h>

static int failures;
static void check(int ok, const char *what)
{
    printf("%-64s %s\n", what, ok ? "ok" : "FAIL");
    if (!ok) {
        failures++;
    }
}

#define B(f) KVM_USB_FN_BIT(KVM_USB_FN_##f)

int main(void)
{
    kvm_usb_budget_t b;

    kvm_usb_budget(KVM_USB_FNS_HID, true, &b);
    /* DMA 32 + RX 14 + 2*17 + 32 = 80 + TX EP0 16 + 3*16 = 64 */
    check(b.in_used == 3 && b.fifo_used == 176 && b.fits, "keyboard and mice: 3 IN, 176 words");

    const uint32_t today = KVM_USB_FNS_HID | B(MSC) | B(SERIAL) | B(SPEAKER) | B(VIDEO);
    kvm_usb_budget(today, true, &b);
    /* RX with a 512-byte OUT: 14 + 2*129 + 32 = 304; TX 16 + 48 + 128 + 4 + 128 + 128 = 452 */
    check(b.in_used == 7 && b.fifo_used == 32 + 304 + 452 && b.fits,
          "media, serial, speaker, screen sharing: 7 IN, fits");

    kvm_usb_budget(today | B(PAD), true, &b);
    check(b.in_used == 8 && !b.fits, "plus the gamepad: 8 IN, over");

    kvm_usb_budget(KVM_USB_FNS_HID | B(PAD) | B(MSC) | B(SERIAL), true, &b);
    check(b.in_used == 7 && b.fits, "gamepad and serial together: 7 IN, fits");

    uint32_t gone;
    uint32_t left = kvm_usb_budget_trim(today | B(PAD), true, &gone);
    check(gone == B(VIDEO) && left == (today | B(PAD)) - B(VIDEO), "trim drops screen sharing first");

    left = kvm_usb_budget_trim(KVM_USB_FNS_HID | B(MSC), true, &gone);
    check(gone == 0 && left == (KVM_USB_FNS_HID | B(MSC)), "a set that fits is left alone");

    kvm_usb_budget(today, false, &b);
    check(b.fits && b.fifo_used < 400, "full speed: small packets, FIFO no issue");

    check(kvm_usb_fns_from_settings(0, 2, 1, 1, 1, true, 1) == B(PAD), "pad alone: nothing else");
    check(kvm_usb_fns_from_settings(1, 1, 1, 1, 1, true, 1) == B(KEYBOARD), "old BIOS: keyboard only");
    check(kvm_usb_fns_from_settings(0, 3, 1, 2, 0, false, 0) ==
              (KVM_USB_FNS_HID | B(PAD) | B(MSC) | B(SERIAL)),
          "xinput pad, media, ESP-KVM Tools");

    check(kvm_usb_fns_from_settings(0, 0, 1, 0, 0, true, 1) ==
              (KVM_USB_FNS_HID | B(MSC) | B(VIDEO) | B(NET)),
          "media, screen sharing, USB network");

    /* The USB network takes the serial port's place: the same 2 IN and 1 OUT,
     * so the same FIFO as the set above. */
    const uint32_t net = KVM_USB_FNS_HID | B(MSC) | B(NET) | B(SPEAKER) | B(VIDEO);
    kvm_usb_budget(net, true, &b);
    check(b.in_used == 7 && b.fifo_used == 32 + 304 + 452 && b.fits,
          "media, network, speaker, screen sharing: 7 IN, fits");

    kvm_usb_budget(net | B(SERIAL), true, &b);
    check(b.in_used == 9 && !b.fits, "network and serial with the rest: 9 IN, over");

    left = kvm_usb_budget_trim(KVM_USB_FNS_HID | B(MSC) | B(SERIAL) | B(NET), true, &gone);
    check(gone == B(SERIAL) && (left & B(NET)), "trim drops the serial port, keeps the network");

    left = kvm_usb_budget_trim(KVM_USB_FNS_HID | B(PAD) | B(MSC) | B(NET) | B(SERIAL) | B(VIDEO),
                               true, &gone);
    check(gone == (B(VIDEO) | B(SERIAL)) && (left & B(NET)), "screen sharing and serial go first");

    /* Only HID and the network: 3 + 2 IN. Trimming drops the network last, so
     * a set that still did not fit would have lost everything else first. */
    left = kvm_usb_budget_trim(KVM_USB_FNS_HID | B(NET), true, &gone);
    check(gone == 0, "keyboard, mice and the network fit alone");

    int in, out;
    kvm_usb_fn_eps(KVM_USB_FN_NET, &in, &out);
    check(in == 2 && out == 1, "USB network: 2 IN, 1 OUT");
    kvm_usb_fn_eps(KVM_USB_FN_SERIAL, &in, &out);
    check(in == 2 && out == 1, "serial port: 2 IN, 1 OUT");
    kvm_usb_fn_eps(KVM_USB_FN_SPEAKER, &in, &out);
    check(in == 0 && out == 1, "speaker: 0 IN, 1 OUT");

    printf("%s\n", failures ? "FAILED" : "all passed");
    return failures != 0;
}
