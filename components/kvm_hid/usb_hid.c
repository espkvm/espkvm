/*
 * SPDX-FileCopyrightText: 2026 Evgenij Spitsyn and ESP-KVM contributors
 * SPDX-License-Identifier: Apache-2.0
 */
#include "usb_hid.h"

#include <assert.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

#include "class/hid/hid.h"
#include "class/hid/hid_device.h"
#include "class/msc/msc_device.h"
#include "device/dcd.h"
#include "driver/gpio.h"
#include "kvm_board.h"
#include "esp_check.h"
#include "esp_log.h"
#include "esp_mac.h"
#include "esp_task_wdt.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "sdkconfig.h"
#include "soc/usb_dwc_struct.h"
#include "tinyusb.h"
#include "usb_video.h"
#if CONFIG_KVM_ENABLE_USB_VIDEO
#include "usb_video_driver.h"
#endif
#include "tinyusb_cdc_acm.h"
#include "tinyusb_default_config.h"

#include "esp_heap_caps.h"
#include "kvm_caps.h"
#include "kvm_settings.h"
#include "kvm_media.h"
#include "mmc.h"
#include "xinput.h"
#include "kvm_timing.h"
#include "usb_budget.h"
#include "usb_net.h"

static const char *TAG = "usb_hid";

/* ---- HID interfaces ----------------------------------------------------- */

enum {
    ITF_KEYBOARD = 0,
    /*
     * One pointer, absolute or relative by the pointer mode, with the media
     * keys beside it. One mouse frees an IN endpoint for the rest (usb_budget.h).
     * Never both in one interface: macOS binds a mouse's buttons per interface,
     * and two pointer collections in one left it unable to tell which one a
     * click belonged to - the cursor moved and scrolled but never clicked.
     */
    ITF_POINTER = 1,
    /* Virtual media. Always present in the descriptor so the target need not
     * re-enumerate when an image is inserted; the drive simply reports no
     * medium until one is selected. */
    ITF_MSC = 2,
    ITF_COUNT,
};

#define NUM_HID_ITF 2 /* keyboard, pointer */

/* The gamepad, when on: after the two above (MSC then moves to 3), or alone. */
#define ITF_PAD_ADDED 2

#define HID_KBD_KEYS 6            /* boot-protocol keyboard: 6-key rollover */
#define HID_QUEUE_DEPTH 192       /* HID reports that can queue to the worker */
#define HID_WORKER_STACK 2560     /* bytes; peak 0.5 KB */
#define HID_WORKER_PRIO (tskIDLE_PRIORITY + 8) /* above stream/httpd so input isn't delayed */

/* How long to sit off the bus at startup so the target counts it as a detach.
 * The same 100 ms the media-type swap uses, and well past the microseconds a
 * host needs to see SE0 - the margin is for hub debounce, not for the spec. */
#define USB_REATTACH_MS 100

/*
 * The same trick when a person asks for it, and when nothing has enumerated us.
 *
 * A hub debounces a port change for 100 ms before it will report it (USB 2.0,
 * 7.1.7.3), so the startup figure sits exactly on the limit a host is allowed
 * to ignore. It is proved on hardware for the case it was written for - a warm
 * restart under a target that stayed on - and it is left alone. But a button
 * press has no deadline to meet, and a host that has already stopped listening
 * is the case where the extra margin is worth having.
 */
#define USB_REATTACH_LONG_MS 1000

/*
 * Endpoint numbers are handed out in descriptor order: the three HID ones are
 * 0x81-0x83, and each function after them takes the next free IN and OUT
 * numbers. Which functions fit together is usb_budget.h's call (7 IN endpoints
 * and a 4 KB FIFO on this port), not fixed pairs here.
 */
#if CONFIG_KVM_ENABLE_USB_VIDEO
#define USB_VIDEO_BUILT true
#else
#define USB_VIDEO_BUILT false
#endif
#define STR_CDC 8   /* the serial port's interface name in s_string_descriptor */
#define STR_AUDIO 9 /* the speaker's; its sound goes to kvm_audio (usb_source.c) */
#define STR_NET 10  /* the USB network's interface name */
#define STR_MAC 11  /* the target's end of the USB network (usb_net.c) */
#if CONFIG_KVM_ENABLE_USB_NET && !CFG_TUD_NCM
#error "CONFIG_KVM_ENABLE_USB_NET needs CONFIG_TINYUSB_NET_MODE_NCM"
#endif

/* Espressif's VID with the product IDs esp_tinyusb would compute (bit 0 = CDC):
 * the plain device keeps the ID it always had, the one with a serial port gets
 * its own so a target never mixes up the two. */
#define KVM_USB_VID 0x303A
#define KVM_USB_PID 0x4012
#define KVM_USB_PID_CDC 0x4013
/* The speaker changes the device as much as the serial port does, so it adds
 * its own bit: a target that cached the plain layout never mixes them up. */
#define KVM_USB_PID_AUDIO_BIT 0x0020
/* So does the network interface. */
#define KVM_USB_PID_NET_BIT 0x0040

/** Report IDs on the ITF_POINTER interface. Other interfaces use none. */
enum {
    RID_ABS_MOUSE = 1,
    RID_REL_MOUSE = 2,
    RID_CONSUMER = 3,
};

#if CFG_TUD_HID < 3
#error "Set CONFIG_TINYUSB_HID_COUNT to at least 3: keyboard, pointer and gamepad."
#endif

/*
 * Boot-protocol keyboard: no report ID, 8-byte input, 1-byte LED output.
 * A legacy BIOS will not talk to anything else.
 */
static const uint8_t s_kbd_report_desc[] = {
    TUD_HID_REPORT_DESC_KEYBOARD(),
};

/*
 * Absolute pointer. Logical range 0..32767 on both axes.
 *
 * No physical dimensions are declared, and that is deliberate. With a physical
 * range present, macOS reads it as the shape of the input surface and fits that
 * shape into the display while preserving its aspect ratio - a square range
 * (0..0x7fff on both axes) letterboxed into a 16:9 screen, so the cursor tracks
 * only near the centre and drifts further off toward the edges. Linux and
 * Windows ignore the physical range and map each axis to the screen directly;
 * dropping it makes macOS do the same, and the cursor lands where it is aimed
 * on all three.
 */
#define REPORT_DESC_ABS_MOUSE(...)                                                                  \
    HID_USAGE_PAGE(HID_USAGE_PAGE_DESKTOP), HID_USAGE(HID_USAGE_DESKTOP_MOUSE),                     \
        HID_COLLECTION(HID_COLLECTION_APPLICATION), __VA_ARGS__ HID_USAGE(HID_USAGE_DESKTOP_POINTER),\
        HID_COLLECTION(HID_COLLECTION_PHYSICAL),                                                    \
        HID_USAGE_PAGE(HID_USAGE_PAGE_BUTTON), HID_USAGE_MIN(1), HID_USAGE_MAX(5),                  \
        HID_LOGICAL_MIN(0), HID_LOGICAL_MAX(1), HID_REPORT_COUNT(5), HID_REPORT_SIZE(1),            \
        HID_INPUT(HID_DATA | HID_VARIABLE | HID_ABSOLUTE), HID_REPORT_COUNT(1), HID_REPORT_SIZE(3), \
        HID_INPUT(HID_CONSTANT), HID_USAGE_PAGE(HID_USAGE_PAGE_DESKTOP),                            \
        HID_USAGE(HID_USAGE_DESKTOP_X), HID_USAGE(HID_USAGE_DESKTOP_Y), HID_LOGICAL_MIN_N(0, 2),    \
        HID_LOGICAL_MAX_N(0x7fff, 2),                                                               \
        HID_REPORT_SIZE(16), HID_REPORT_COUNT(2),                                                   \
        HID_INPUT(HID_DATA | HID_VARIABLE | HID_ABSOLUTE), HID_USAGE(HID_USAGE_DESKTOP_WHEEL),      \
        HID_LOGICAL_MIN(0x81), HID_LOGICAL_MAX(0x7f), HID_REPORT_SIZE(8), HID_REPORT_COUNT(1),      \
        HID_INPUT(HID_DATA | HID_VARIABLE | HID_RELATIVE), HID_USAGE_PAGE(HID_USAGE_PAGE_CONSUMER), \
        HID_USAGE_N(HID_USAGE_CONSUMER_AC_PAN, 2), HID_LOGICAL_MIN(0x81), HID_LOGICAL_MAX(0x7f),    \
        HID_REPORT_SIZE(8), HID_REPORT_COUNT(1), HID_INPUT(HID_DATA | HID_VARIABLE | HID_RELATIVE), \
        HID_COLLECTION_END, HID_COLLECTION_END

/*
 * Relative pointer with 16-bit deltas. The usual 8-bit form caps one report at
 * 127 mickeys, so a fast drag has to be split across many USB frames.
 */
#define REPORT_DESC_REL_MOUSE(...)                                                                  \
    HID_USAGE_PAGE(HID_USAGE_PAGE_DESKTOP), HID_USAGE(HID_USAGE_DESKTOP_MOUSE),                     \
        HID_COLLECTION(HID_COLLECTION_APPLICATION), __VA_ARGS__ HID_USAGE(HID_USAGE_DESKTOP_POINTER),\
        HID_COLLECTION(HID_COLLECTION_PHYSICAL),                                                    \
        HID_USAGE_PAGE(HID_USAGE_PAGE_BUTTON), HID_USAGE_MIN(1), HID_USAGE_MAX(5),                  \
        HID_LOGICAL_MIN(0), HID_LOGICAL_MAX(1), HID_REPORT_COUNT(5), HID_REPORT_SIZE(1),            \
        HID_INPUT(HID_DATA | HID_VARIABLE | HID_ABSOLUTE), HID_REPORT_COUNT(1), HID_REPORT_SIZE(3), \
        HID_INPUT(HID_CONSTANT), HID_USAGE_PAGE(HID_USAGE_PAGE_DESKTOP),                            \
        HID_USAGE(HID_USAGE_DESKTOP_X), HID_USAGE(HID_USAGE_DESKTOP_Y),                             \
        HID_LOGICAL_MIN_N(-32768, 2), HID_LOGICAL_MAX_N(32767, 2), HID_REPORT_SIZE(16),             \
        HID_REPORT_COUNT(2), HID_INPUT(HID_DATA | HID_VARIABLE | HID_RELATIVE),                     \
        HID_USAGE(HID_USAGE_DESKTOP_WHEEL), HID_LOGICAL_MIN(0x81), HID_LOGICAL_MAX(0x7f),           \
        HID_REPORT_SIZE(8), HID_REPORT_COUNT(1), HID_INPUT(HID_DATA | HID_VARIABLE | HID_RELATIVE), \
        HID_USAGE_PAGE(HID_USAGE_PAGE_CONSUMER), HID_USAGE_N(HID_USAGE_CONSUMER_AC_PAN, 2),         \
        HID_LOGICAL_MIN(0x81), HID_LOGICAL_MAX(0x7f), HID_REPORT_SIZE(8), HID_REPORT_COUNT(1),      \
        HID_INPUT(HID_DATA | HID_VARIABLE | HID_RELATIVE), HID_COLLECTION_END, HID_COLLECTION_END

static const uint8_t s_pointer_report_desc[] = {
    REPORT_DESC_ABS_MOUSE(HID_REPORT_ID(RID_ABS_MOUSE)),
    TUD_HID_REPORT_DESC_CONSUMER(HID_REPORT_ID(RID_CONSUMER)),
};

/* The pointer in relative mode: the same interface, a relative mouse in place
 * of the absolute one. */
static const uint8_t s_pointer_rel_report_desc[] = {
    REPORT_DESC_REL_MOUSE(HID_REPORT_ID(RID_REL_MOUSE)),
    TUD_HID_REPORT_DESC_CONSUMER(HID_REPORT_ID(RID_CONSUMER)),
};

/*
 * The gamepad: a HORI Pokken Tournament Pro Pad. The Switch takes it as a
 * wired Pro Controller since system 3.0.0, and SDL - so Steam on a Steam Deck -
 * knows it by its IDs. 14 buttons, a hat, two 8-bit sticks, one vendor byte,
 * and an 8-byte output report the pad ignores. From the reverse-engineered
 * descriptor the Switch-Fightstick project published.
 */
static const uint8_t s_pad_report_desc[] = {
    HID_USAGE_PAGE(HID_USAGE_PAGE_DESKTOP), HID_USAGE(HID_USAGE_DESKTOP_GAMEPAD),
    HID_COLLECTION(HID_COLLECTION_APPLICATION),
    HID_LOGICAL_MIN(0), HID_LOGICAL_MAX(1), HID_PHYSICAL_MIN(0), HID_PHYSICAL_MAX(1),
    HID_REPORT_SIZE(1), HID_REPORT_COUNT(16), HID_USAGE_PAGE(HID_USAGE_PAGE_BUTTON),
    HID_USAGE_MIN(1), HID_USAGE_MAX(16), HID_INPUT(HID_DATA | HID_VARIABLE | HID_ABSOLUTE),
    HID_USAGE_PAGE(HID_USAGE_PAGE_DESKTOP), HID_LOGICAL_MAX(7), HID_PHYSICAL_MAX_N(315, 2),
    HID_REPORT_SIZE(4), HID_REPORT_COUNT(1), HID_UNIT(0x14), HID_USAGE(HID_USAGE_DESKTOP_HAT_SWITCH),
    HID_INPUT(HID_DATA | HID_VARIABLE | HID_ABSOLUTE | HID_NULL_STATE), HID_UNIT(0),
    HID_REPORT_COUNT(1), HID_INPUT(HID_CONSTANT),
    HID_LOGICAL_MAX_N(255, 2), HID_PHYSICAL_MAX_N(255, 2), HID_USAGE(HID_USAGE_DESKTOP_X),
    HID_USAGE(HID_USAGE_DESKTOP_Y), HID_USAGE(HID_USAGE_DESKTOP_Z), HID_USAGE(HID_USAGE_DESKTOP_RZ),
    HID_REPORT_SIZE(8), HID_REPORT_COUNT(4), HID_INPUT(HID_DATA | HID_VARIABLE | HID_ABSOLUTE),
    HID_USAGE_PAGE_N(HID_USAGE_PAGE_VENDOR, 2), HID_USAGE(0x20), HID_REPORT_COUNT(1),
    HID_INPUT(HID_DATA | HID_VARIABLE | HID_ABSOLUTE),
    HID_USAGE_N(0x2621, 2), HID_REPORT_COUNT(8), HID_OUTPUT(HID_DATA | HID_VARIABLE | HID_ABSOLUTE),
    HID_COLLECTION_END,
};

typedef struct __attribute__((packed)) {
    uint16_t buttons;
    uint8_t hat;
    uint8_t lx, ly, rx, ry;
    uint8_t vendor;
} pad_report_t;

typedef struct __attribute__((packed)) {
    uint8_t buttons;
    uint16_t x;
    uint16_t y;
    int8_t wheel;
    int8_t pan;
} abs_mouse_report_t;

typedef struct __attribute__((packed)) {
    uint8_t buttons;
    int16_t dx;
    int16_t dy;
    int8_t wheel;
    int8_t pan;
} rel_mouse_report_t;

/* Order matters: the string index each interface names below is this array's
 * subscript. 0 is the language ID, 1..3 are the device strings, 4+ name the
 * interfaces (keyboard 4, pointer 5, the pointer in relative mode 6, virtual media 7, serial
 * port 8, speaker 9, USB network 10), and 11 is the network's MAC address on
 * the target's side, which usb_hid_init fills in. The gamepad's interface has no name - nor does the real pad's. Not
 * const: the gamepad modes swap in the pad's own names. */
static const char *s_string_descriptor[] = {
    (char[]){0x09, 0x04},
    "ESP-KVM",
    "ESP-KVM",
    "0",
    "Keyboard",
    "Pointer",
    "Relative Mouse",
    "Virtual Media",
    "ESP-KVM Serial Console",
    "ESP-KVM Speaker",
    "ESP-KVM Network",
    "",
};
/* esp_tinyusb refuses a table longer than its own array. */
_Static_assert(sizeof(s_string_descriptor) / sizeof(s_string_descriptor[0]) <= 12,
               "raise USB_STRING_DESCRIPTOR_ARRAY_SIZE in esp_tinyusb");

/* The device itself when no gamepad stands in for it. bDeviceClass is patched
 * to "see the IADs" when the serial port, the speaker or the USB network is on:
 * Windows needs that to bind a CDC or audio function inside a composite device. */
static tusb_desc_device_t s_kvm_device_desc = {
    .bLength = sizeof(tusb_desc_device_t),
    .bDescriptorType = TUSB_DESC_DEVICE,
    .bcdUSB = 0x0200,
    .bDeviceClass = 0,
    .bDeviceSubClass = 0,
    .bDeviceProtocol = 0,
    .bMaxPacketSize0 = CFG_TUD_ENDPOINT0_SIZE,
    .idVendor = KVM_USB_VID,
    .idProduct = KVM_USB_PID,
    .bcdDevice = CONFIG_TINYUSB_DESC_BCD_DEVICE,
    .iManufacturer = 1,
    .iProduct = 2,
    .iSerialNumber = 3,
    .bNumConfigurations = 1,
};

/*
 * With the gamepad on, the device carries the pad's IDs and names. The Switch
 * picks its controllers by vendor and product, so a pad behind Espressif's IDs
 * would be just another HID device to it.
 */
static const tusb_desc_device_t k_pad_device_desc = {
    .bLength = sizeof(tusb_desc_device_t),
    .bDescriptorType = TUSB_DESC_DEVICE,
    .bcdUSB = 0x0200,
    .bDeviceClass = 0,
    .bDeviceSubClass = 0,
    .bDeviceProtocol = 0,
    .bMaxPacketSize0 = CFG_TUD_ENDPOINT0_SIZE,
    .idVendor = 0x0F0D,  /* HORI */
    .idProduct = 0x0092, /* Pokken Tournament Pro Pad */
    .bcdDevice = 0x0100,
    .iManufacturer = 1,
    .iProduct = 2,
    .iSerialNumber = 3,
    .bNumConfigurations = 1,
};

#if CFG_TUD_AUDIO
/*
 * The speaker: an audio control interface with a fixed 48 kHz clock (entity 4),
 * the USB stream in (terminal 1) and a desktop speaker out (terminal 3); then
 * the streaming interface, alt 0 idle and alt 1 with 16-bit stereo PCM. The
 * clock follows SOF, so no feedback endpoint. At high speed the endpoint is
 * polled every microframe (6 frames, room for 7): the DWC2 driver misses OUT
 * packets at longer intervals (found by JetKVM, whose descriptor this follows).
 */
#define USB_AUDIO_DESC(itf, ep, hs)                                                                \
    TUD_AUDIO_DESC_IAD(itf, 2, 0), TUD_AUDIO_DESC_STD_AC(itf, 0, STR_AUDIO),                     \
        TUD_AUDIO_DESC_CS_AC(0x0200, AUDIO_FUNC_DESKTOP_SPEAKER,                                  \
                             TUD_AUDIO_DESC_CLK_SRC_LEN + TUD_AUDIO_DESC_INPUT_TERM_LEN +         \
                                 TUD_AUDIO_DESC_OUTPUT_TERM_LEN,                                  \
                             0),                                                                  \
        TUD_AUDIO_DESC_CLK_SRC(4, 5, AUDIO_CTRL_R, 1, 0),                                          \
        TUD_AUDIO_DESC_INPUT_TERM(1, AUDIO_TERM_TYPE_USB_STREAMING, 0, 4, 2, 3, 0, 0, 0),          \
        TUD_AUDIO_DESC_OUTPUT_TERM(3, AUDIO_TERM_TYPE_OUT_DESKTOP_SPEAKER, 0, 1, 4, 0, 0),         \
        TUD_AUDIO_DESC_STD_AS_INT((itf) + 1, 0, 0, 0), TUD_AUDIO_DESC_STD_AS_INT((itf) + 1, 1, 1, 0), \
        TUD_AUDIO_DESC_CS_AS_INT(1, 0, AUDIO_FORMAT_TYPE_I, AUDIO_DATA_FORMAT_TYPE_I_PCM, 2, 3, 0), \
        TUD_AUDIO_DESC_TYPE_I_FORMAT(2, 16),                                                       \
        TUD_AUDIO_DESC_STD_AS_ISO_EP(ep, TUSB_XFER_ISOCHRONOUS | TUSB_ISO_EP_ATT_SYNCHRONOUS,      \
                                     (hs) ? 28 : 196, 1),                                          \
        TUD_AUDIO_DESC_CS_AS_ISO_EP(AUDIO_CS_AS_ISO_DATA_EP_ATT_NON_MAX_PACKETS_OK, 0, 0, 0)
#define USB_AUDIO_DESC_LEN                                                                         \
    (TUD_AUDIO_DESC_IAD_LEN + TUD_AUDIO_DESC_STD_AC_LEN + TUD_AUDIO_DESC_CS_AC_LEN +               \
     TUD_AUDIO_DESC_CLK_SRC_LEN + TUD_AUDIO_DESC_INPUT_TERM_LEN + TUD_AUDIO_DESC_OUTPUT_TERM_LEN + \
     2 * TUD_AUDIO_DESC_STD_AS_INT_LEN + TUD_AUDIO_DESC_CS_AS_INT_LEN +                            \
     TUD_AUDIO_DESC_TYPE_I_FORMAT_LEN + TUD_AUDIO_DESC_STD_AS_ISO_EP_LEN +                         \
     TUD_AUDIO_DESC_CS_AS_ISO_EP_LEN)
#else
#define USB_AUDIO_DESC_LEN 0
#endif

/*
 * The configuration descriptor is assembled at start-up rather than baked in,
 * because the set of USB functions is not fixed. The keyboard and pointers are
 * always present - they are a KVM's reason to exist - while mass storage (and,
 * later, a USB network interface) is optional. Presenting every function at once
 * can exceed the controller's endpoint budget, so only the enabled ones go into
 * the descriptor. The optional blocks are always appended after the three HID
 * interfaces, which keeps the interface numbers contiguous as required; a change
 * to the set needs a re-enumeration, so the toggles that drive it are marked
 * restart-required.
 *
 * The two speeds differ only in the MSC bulk endpoint size (512 high speed, 64
 * full speed), so each optional block that has one is kept in both flavours.
 */
#if CFG_TUD_NCM
#define USB_NET_DESC_LEN TUD_CDC_NCM_DESC_LEN
#else
#define USB_NET_DESC_LEN 0
#endif
#define CFG_DESC_MAX                                                                               \
    (TUD_CONFIG_DESC_LEN + NUM_HID_ITF * TUD_HID_DESC_LEN + TUD_HID_INOUT_DESC_LEN +              \
     XINPUT_IFACE_DESC_LEN + TUD_MSC_DESC_LEN + TUD_CDC_DESC_LEN + USB_AUDIO_DESC_LEN +            \
     USB_NET_DESC_LEN + 64)
/* The 64 at the end is screen sharing's interface (23 bytes) and slack. */

/* A placeholder header: wTotalLength and bNumInterfaces are patched in once the
 * enabled blocks are known. */
static const uint8_t k_cfg_header[] = {
    TUD_CONFIG_DESCRIPTOR(1, ITF_COUNT, 0, CFG_DESC_MAX, TUSB_DESC_CONFIG_ATT_REMOTE_WAKEUP, 500),
};
/*
 * interface, string index, protocol, report descriptor length, endpoint, size, interval.
 *
 * The interval is 4. At high speed - which this device runs at - it is an
 * exponent, 2^(n-1) microframes of 125 us, so the 10 these had was a poll
 * every 64 ms: on average 32 ms added to every key and every pointer move.
 * 4 is 1 ms at high speed. At full speed it is plain milliseconds, so the full
 * speed copy is patched to 1 (see build_config_descriptor).
 */
static const uint8_t k_hid_ifaces[] = {
    TUD_HID_DESCRIPTOR(ITF_KEYBOARD, 4, HID_ITF_PROTOCOL_KEYBOARD, sizeof(s_kbd_report_desc), 0x81,
                       CFG_TUD_HID_EP_BUFSIZE, 4),
    TUD_HID_DESCRIPTOR(ITF_POINTER, 5, HID_ITF_PROTOCOL_NONE, sizeof(s_pointer_report_desc), 0x82,
                       CFG_TUD_HID_EP_BUFSIZE, 4),
};
_Static_assert(sizeof(k_hid_ifaces) == NUM_HID_ITF * TUD_HID_DESC_LEN, "one HID block per interface");
/* The same in relative mode: only the pointer's report descriptor and name differ. */
static const uint8_t k_hid_ifaces_rel[] = {
    TUD_HID_DESCRIPTOR(ITF_KEYBOARD, 4, HID_ITF_PROTOCOL_KEYBOARD, sizeof(s_kbd_report_desc), 0x81,
                       CFG_TUD_HID_EP_BUFSIZE, 4),
    TUD_HID_DESCRIPTOR(ITF_POINTER, 6, HID_ITF_PROTOCOL_NONE, sizeof(s_pointer_rel_report_desc),
                       0x82, CFG_TUD_HID_EP_BUFSIZE, 4),
};
_Static_assert(sizeof(k_hid_ifaces_rel) == sizeof(k_hid_ifaces), "same layout in both modes");
/* The pointer mode (mouse_mode), read at start and on each change. */
static atomic_bool s_rel_mode;
/*
 * Old BIOS mode: the keyboard alone, with the 8-byte endpoint a boot keyboard
 * has. Some pre-UEFI BIOSes only drive a keyboard that is the whole device, and
 * read its endpoint as if it were 8 bytes.
 */
static const uint8_t k_hid_kbd_legacy[] = {
    TUD_HID_DESCRIPTOR(ITF_KEYBOARD, 4, HID_ITF_PROTOCOL_KEYBOARD, sizeof(s_kbd_report_desc), 0x81, 8, 10),
};
/* The gamepad alone: 64-byte endpoints like the real pad. An interval of 4 is
 * 4 ms at full speed and 1 ms at high speed. */
static const uint8_t k_pad_iface_alone[] = {
    TUD_HID_INOUT_DESCRIPTOR(0, 0, HID_ITF_PROTOCOL_NONE, sizeof(s_pad_report_desc), 0x01, 0x81,
                             64, 4),
};

static uint8_t s_fs_config_descriptor[CFG_DESC_MAX];
static uint8_t s_hs_config_descriptor[CFG_DESC_MAX];
#if CONFIG_KVM_ENABLE_USB_VIDEO
static uint8_t s_fs_config_without_video[CFG_DESC_MAX];
static uint8_t s_hs_config_without_video[CFG_DESC_MAX];
#endif

/* usb_pad setting: which pad, and whether it is alone on the device. */
typedef enum { PAD_OFF = 0, PAD_ADDED = 1, PAD_ALONE = 2 } pad_mode_t;
typedef enum { PAD_HORI = 0, PAD_XINPUT = 1, PAD_XID = 2 } pad_kind_t;
static pad_kind_t s_pad_kind;

/*
 * Assemble the configuration descriptor for @p fns (usb_budget.h bits) into
 * @p buf and return its length. Only the keyboard when @p kbd_only, only the
 * gamepad when @p pad is PAD_ALONE; otherwise the three HID interfaces and then
 * each function in @p fns, in usb_budget.h order, taking the next interface and
 * endpoint numbers. Screen sharing comes last so the other numbers do not move
 * when it appears and disappears. The header's wTotalLength and bNumInterfaces
 * are patched to match what was emitted.
 */
static size_t build_config_descriptor(uint8_t *buf, bool full_speed, bool kbd_only, pad_mode_t pad,
                                      uint32_t fns, bool with_video)
{
    size_t n = 0;
    uint8_t ifaces = 0;
    uint8_t ep_in = 0x80 | (NUM_HID_ITF + 1); /* after 0x81-0x82 */
    uint8_t ep_out = 0x01;
    const uint16_t bulk = full_speed ? 64 : 512;
    memcpy(buf + n, k_cfg_header, sizeof(k_cfg_header));
    n += sizeof(k_cfg_header);
    if (pad == PAD_ALONE) {
        if (s_pad_kind == PAD_XINPUT) {
            n += xinput_iface_desc(buf + n, 0, 0x81, 0x01);
        } else if (s_pad_kind == PAD_XID) {
            n += xid_iface_desc(buf + n, 0x81, 0x02);
        } else {
            memcpy(buf + n, k_pad_iface_alone, sizeof(k_pad_iface_alone));
            n += sizeof(k_pad_iface_alone);
        }
        ifaces = 1;
        fns = 0;
        with_video = false;
    } else if (kbd_only) {
        memcpy(buf + n, k_hid_kbd_legacy, sizeof(k_hid_kbd_legacy));
        n += sizeof(k_hid_kbd_legacy);
        ifaces = 1;
        fns = 0;
        with_video = false;
    } else {
        memcpy(buf + n, atomic_load(&s_rel_mode) ? k_hid_ifaces_rel : k_hid_ifaces,
               sizeof(k_hid_ifaces));
        if (full_speed) {
            /* bInterval is the last byte of each block's endpoint descriptor. */
            for (size_t i = 0; i < NUM_HID_ITF; i++) {
                buf[n + (i + 1) * TUD_HID_DESC_LEN - 1] = 1;
            }
        }
        n += sizeof(k_hid_ifaces);
        ifaces = NUM_HID_ITF;
    }
    if (fns & KVM_USB_FN_BIT(KVM_USB_FN_PAD)) {
        if (s_pad_kind == PAD_XINPUT) {
            n += xinput_iface_desc(buf + n, ITF_PAD_ADDED, ep_in, ep_out);
        } else {
            const uint8_t padd[] = {
                TUD_HID_INOUT_DESCRIPTOR(ITF_PAD_ADDED, 0, HID_ITF_PROTOCOL_NONE,
                                         sizeof(s_pad_report_desc), ep_out, ep_in, 64, 4),
            };
            memcpy(buf + n, padd, sizeof(padd));
            n += sizeof(padd);
        }
        ep_in++;
        ep_out++;
        ifaces++;
    }
    if (fns & KVM_USB_FN_BIT(KVM_USB_FN_MSC)) {
        /* interface, string index, EP out, EP in, EP size */
        const uint8_t msc[] = {TUD_MSC_DESCRIPTOR(ifaces, 7, ep_out, ep_in, bulk)};
        memcpy(buf + n, msc, sizeof(msc));
        n += sizeof(msc);
        ep_in++;
        ep_out++;
        ifaces++;
    }
    if (fns & KVM_USB_FN_BIT(KVM_USB_FN_SERIAL)) {
        const uint8_t cdc[] = {
            TUD_CDC_DESCRIPTOR(ifaces, STR_CDC, ep_in, 16, ep_out, (uint8_t)(ep_in + 1), bulk),
        };
        memcpy(buf + n, cdc, sizeof(cdc));
        n += sizeof(cdc);
        ep_in += 2;
        ep_out++;
        ifaces += 2;
    }
#if CFG_TUD_AUDIO
    if (fns & KVM_USB_FN_BIT(KVM_USB_FN_SPEAKER)) {
        const uint8_t audio[] = {USB_AUDIO_DESC(ifaces, ep_out, !full_speed)};
        _Static_assert(sizeof(audio) == USB_AUDIO_DESC_LEN, "speaker descriptor length");
        memcpy(buf + n, audio, sizeof(audio));
        n += sizeof(audio);
        ep_out++;
        ifaces += 2;
    }
#endif
#if CFG_TUD_NCM
    if (fns & KVM_USB_FN_BIT(KVM_USB_FN_NET)) {
        /* The notification endpoint polls every 2 ms (16 microframes, 2^(5-1)
         * at high speed): it only says "connected" and the link speed. */
        const uint8_t net[] = {
            TUD_CDC_NCM_DESCRIPTOR(ifaces, STR_NET, STR_MAC, ep_in, 16, ep_out, (uint8_t)(ep_in + 1),
                                   bulk, CFG_TUD_NET_MTU, full_speed ? 2 : 5,
                                   NCM_NETWORK_CAPS_ETH_FILTER | NCM_NETWORK_CAPS_NTB_INPUT_SIZE),
        };
        _Static_assert(sizeof(net) == TUD_CDC_NCM_DESC_LEN, "network descriptor length");
        memcpy(buf + n, net, sizeof(net));
        n += sizeof(net);
        ep_in += 2;
        ep_out++;
        ifaces += 2;
    }
#endif
#if CONFIG_KVM_ENABLE_USB_VIDEO
    if (with_video && (fns & KVM_USB_FN_BIT(KVM_USB_FN_VIDEO))) {
        const uint8_t video[] = {
            9, TUSB_DESC_INTERFACE, ifaces, 0, 2, TUSB_CLASS_VENDOR_SPECIFIC, USB_VIDEO_SUBCLASS, USB_VIDEO_PROTOCOL, 0,
            7, TUSB_DESC_ENDPOINT, ep_out, TUSB_XFER_BULK, (uint8_t)(bulk & 0xff), (uint8_t)(bulk >> 8), 0,
            7, TUSB_DESC_ENDPOINT, ep_in, TUSB_XFER_BULK, (uint8_t)(bulk & 0xff), (uint8_t)(bulk >> 8), 0,
        };
        memcpy(buf + n, video, sizeof(video));
        n += sizeof(video);
        ep_in++;
        ep_out++;
        ifaces++;
    }
#else
    (void)with_video;
#endif
    assert((ep_in & 0x7f) <= KVM_USB_IN_EPS + 1); /* usb_budget_trim saw to it */
    buf[2] = (uint8_t)(n & 0xff); /* wTotalLength, little-endian */
    buf[3] = (uint8_t)(n >> 8);
    buf[4] = ifaces;              /* bNumInterfaces */
    return n;
}

/* ---- report queue ------------------------------------------------------- */

typedef enum {
    Q_MOUSE_ABS,
    Q_VNC_MOUSE_ABS,
    Q_MOUSE_REL,
    Q_KEY,
    Q_VNC_KEY,
    Q_CONSUMER,
    Q_PAD,
    Q_RELEASE_CONSOLE,
    Q_VNC_RELEASE,
    Q_RELEASE_ALL,
} q_type_t;

typedef struct {
    q_type_t type;
    /* Keep this report whole: see usb_hid_mouse_nudge(). */
    bool solo;
    union {
        abs_mouse_report_t abs;
        struct {
            uint8_t buttons;
            int32_t dx;
            int32_t dy;
            int8_t wheel;
            int8_t pan;
        } rel;
        struct {
            uint8_t modifier;
            uint8_t keycode[HID_KBD_KEYS];
        } key;
        uint16_t consumer;
        struct {
            pad_report_t r;
            uint16_t hold_ms; /* >0: a tap - press, hold this long, let go */
        } pad;
    } u;
} q_msg_t;

static QueueHandle_t s_hid_q;
static TaskHandle_t s_hid_task;
/* Last absolute position sent, so buttons can be released without moving the
 * target's cursor somewhere it never was. It starts in the middle: the first
 * trackpad move in absolute mode goes from here (send_rel). */
static uint16_t s_last_abs_x = (USB_HID_ABS_MAX + 1) / 2;
static uint16_t s_last_abs_y = (USB_HID_ABS_MAX + 1) / 2;
/* Owned by the HID worker; source reports are folded there in queue order. */
static uint8_t s_console_buttons, s_vnc_buttons;
static struct {
    uint8_t modifier;
    uint8_t keycode[HID_KBD_KEYS];
} s_console_keys, s_vnc_keys;
static volatile uint8_t s_leds;
/* Old BIOS mode: the keyboard is the only interface there is. */
static bool s_kbd_only;
static pad_mode_t s_pad;

/*
 * TinyUSB numbers HID instances in descriptor order, which depends on the mode.
 * Each function's instance, or -1 when the mode leaves it out.
 */
/* FN_REL has no interface of its own any more; the number stays, as the
 * timing log (kvm_timing) records these. */
enum { FN_KBD, FN_PTR, FN_REL, FN_PAD, FN_COUNT };
static int8_t s_inst[FN_COUNT] = {0, 1, -1, -1};
static usb_hid_led_cb_t s_led_cb;
static void *s_led_cb_user;

/* ---- TinyUSB callbacks -------------------------------------------------- */

uint8_t const *tud_hid_descriptor_report_cb(uint8_t instance)
{
    if (instance == s_inst[FN_PAD]) {
        return s_pad_report_desc;
    }
    if (instance == s_inst[FN_KBD]) {
        return s_kbd_report_desc;
    }
    return atomic_load(&s_rel_mode) ? s_pointer_rel_report_desc : s_pointer_report_desc;
}

static pad_report_t s_pad_last = {
    .buttons = 0, .hat = USB_HID_PAD_HAT_NONE, .lx = 128, .ly = 128, .rx = 128, .ry = 128,
};

uint16_t tud_hid_get_report_cb(uint8_t instance, uint8_t report_id, hid_report_type_t report_type,
                               uint8_t *buffer, uint16_t reqlen)
{
    /* A host may ask the pad for its state instead of waiting for it; a stall
     * there reads as a broken device. */
    if (instance == s_inst[FN_PAD] && report_type == HID_REPORT_TYPE_INPUT) {
        const uint16_t n = reqlen < sizeof(s_pad_last) ? reqlen : sizeof(s_pad_last);
        memcpy(buffer, &s_pad_last, n);
        return n;
    }
    (void)report_id;
    (void)report_type;
    (void)buffer;
    (void)reqlen;
    return 0;
}

void tud_hid_set_report_cb(uint8_t instance, uint8_t report_id, hid_report_type_t report_type,
                           uint8_t const *buffer, uint16_t bufsize)
{
    (void)report_id;
    if (instance == s_inst[FN_PAD]) {
        return; /* the pad's output report carries nothing we use */
    }
    /* The only output report we expect is the keyboard LED bitmap. Reflecting it
     * to the browser is the only way an operator can tell whether Caps Lock is
     * on: the target's own indicator is not visible remotely. */
    if (instance != s_inst[FN_KBD] || report_type != HID_REPORT_TYPE_OUTPUT || bufsize < 1) {
        return;
    }
    const uint8_t leds = buffer[0];
    if (leds == s_leds) {
        return;
    }
    s_leds = leds;
    if (s_led_cb) {
        s_led_cb(leds, s_led_cb_user);
    }
}

void tud_hid_report_complete_cb(uint8_t instance, uint8_t const *report, uint16_t len)
{
    (void)instance;
    (void)report;
    (void)len;
    if (s_hid_task) {
        xTaskNotifyGive(s_hid_task);
    }
}

/* ---- target-OS detection ------------------------------------------------ */
/*
 * The host reveals its OS in how it enumerates us. Fingerprints measured on
 * real machines (the string column is the descriptor index; "D" device, "Cx"
 * configuration, "Sxx" string):
 *
 *   Windows  requests string 0xEE (the MS OS descriptor); the others never do.
 *   Android  D D C0 C0 <strings> then a second pass re-reading every string,
 *            each preceded by a langid (S00) request - so many S00 requests.
 *            The device's own strings (1-3) are among them: that is the tell.
 *            A Linux desktop does a langid-led second pass too, from user
 *            space (Steam on a Steam Deck: D D D C0 C0 S00 S02 S01 S03 C0 ...
 *            then S00 S04 S00 S05 S00 S06 over and over), but only over the
 *            interface strings (4 and up).
 *   macOS    reads each string twice in a row (S02 S02 ...) and asks for the
 *            langid (S00) last.
 *   Linux    reads the langid (S00) first and each string once; ~16 requests.
 *
 * The trace is recorded here and also exposed raw over the API
 * (usb_hid_probe_trace). kvm_usb_host_probe overrides the weak stub in
 * esp_tinyusb/descriptors_control.c.
 */
#define PROBE_MAX 80
static volatile int s_probe_n;
static uint16_t s_probe[PROBE_MAX]; /* (kind << 12) | index, in request order */

void kvm_usb_host_probe(int kind, uint16_t index)
{
    /*
     * A device-descriptor request after strings have already been read is a
     * fresh enumeration - the target rebooted or was replugged - so start the
     * trace over. This re-detects the current host without relying on a clean
     * detach event, which this OTG port does not always deliver.
     */
    if (kind == 0) {
        for (int i = 0; i < s_probe_n; i++) {
            if ((s_probe[i] >> 12) == 2) {
                s_probe_n = 0;
                break;
            }
        }
    }
    const int n = s_probe_n;
    if (n < PROBE_MAX) {
        s_probe[n] = (uint16_t)((kind << 12) | (index & 0x0FFF));
        s_probe_n = n + 1;
    }
}

const char *usb_hid_target_os(void)
{
    const int n = s_probe_n;
    if (n < 6) {
        return "unknown"; /* too little of an enumeration to tell */
    }
    int reread_dev = 0; /* a device string (1-3) read again, right after a langid */
    bool seen[4] = {false};
    bool has_ee = false, dup = false, langid_first = false, first_string = true;
    int prev = -1;
    for (int i = 0; i < n; i++) {
        if ((s_probe[i] >> 12) != 2) { /* string requests only */
            prev = -1;
            continue;
        }
        const int idx = s_probe[i] & 0x0FFF;
        if (first_string) {
            /* Linux asks for the langid (S00) before any string; macOS asks for
             * it last. This is the tell that separates them when a Linux host also
             * happens to re-read one string (e.g. udev reading the serial twice). */
            langid_first = (idx == 0);
            first_string = false;
        }
        if (idx == 0xEE) {
            has_ee = true;
        }
        if (idx >= 1 && idx <= 3) {
            if (seen[idx] && prev == 0) {
                reread_dev++;
            }
            seen[idx] = true;
        }
        if (idx == 0) {
            prev = 0;
        } else {
            if (idx == prev) {
                dup = true;
            }
            prev = idx;
        }
    }
    if (has_ee) {
        return "windows";
    }
    if (reread_dev >= 2) {
        return "android";
    }
    /* macOS reads strings twice in a row AND requests the langid last; a lone
     * repeated string on a host that asked for the langid first is Linux, not
     * macOS (an ASUS NUC on Ubuntu that re-read its serial three times was being
     * misidentified as a Mac). */
    if (dup && !langid_first) {
        return "macos";
    }
    return "linux";
}

size_t usb_hid_probe_trace(char *out, size_t len)
{
    if (!out || len == 0) {
        return 0;
    }
    size_t off = 0;
    const int n = s_probe_n;
    for (int i = 0; i < n && off + 8 < len; i++) {
        const int kind = s_probe[i] >> 12;
        const int idx = s_probe[i] & 0x0FFF;
        if (i) {
            out[off++] = ' ';
        }
        if (kind == 0) {
            off += snprintf(out + off, len - off, "D");
        } else if (kind == 1) {
            off += snprintf(out + off, len - off, "C%x", idx);
        } else {
            off += snprintf(out + off, len - off, "S%02x", idx);
        }
    }
    out[off] = '\0';
    return off;
}

/*
 * True from the moment we drop off the bus until we are back on it.
 *
 * The bus falling quiet during our own re-plug is a suspend as far as TinyUSB
 * is concerned, and logging it as one puts a false clue - "host suspended the
 * bus" - right where somebody is reading the log to find out whether the host
 * did anything. So the suspend line is only written when the quiet is not ours.
 */
static atomic_bool s_replugging;

static void msc_forget_request(void); /* MSC callbacks, below */

static void tinyusb_on_event(tinyusb_event_t *event, void *arg)
{
    (void)arg;
    if (!event) {
        return;
    }
    switch (event->id) {
    case TINYUSB_EVENT_ATTACHED:
        ESP_LOGI(TAG, "target attached");
        break;
    case TINYUSB_EVENT_DETACHED:
        usb_net_link(false);
        usb_net_suspend(false); /* the next target starts awake */
        msc_forget_request();
        s_leds = 0;
        s_probe_n = 0; /* next host's enumeration starts a fresh trace */
        ESP_LOGI(TAG, "target detached");
        break;
#ifdef CONFIG_TINYUSB_SUSPEND_CALLBACK
    /*
     * The bus going quiet is what a target's sleep looks like from here, and it
     * was invisible: an operator whose keyboard died after the machine woke had
     * a log that said nothing at all between the last keystroke and the
     * complaint. Whether the host ever came back is the first question, so
     * write both down.
     */
    case TINYUSB_EVENT_SUSPENDED:
        usb_net_suspend(true);
        if (!atomic_load(&s_replugging)) {
            ESP_LOGW(TAG, "host suspended the bus (remote wakeup %s)",
                     event->suspended.remote_wakeup ? "enabled" : "disabled");
        }
        break;
#endif
#ifdef CONFIG_TINYUSB_RESUME_CALLBACK
    case TINYUSB_EVENT_RESUMED:
        usb_net_suspend(false);
        ESP_LOGI(TAG, "host resumed the bus");
        break;
#endif
    default:
        break;
    }
}

/* ---- coming back as a new device ---------------------------------------- */
/*
 * Holding D+ low long enough to read as a detach and then attaching again is
 * electrically all a replug ever did: the host drops what it knew about us and
 * enumerates from scratch. For requests after boot, defer the reconnect so
 * callers never have to wait for the host to notice the detach.
 */
static esp_timer_handle_t s_reconnect_timer;
static StaticSemaphore_t s_reconnect_mutex_storage;
static _Atomic(SemaphoreHandle_t) s_reconnect_mutex;
static int64_t s_reconnect_at_us;
static atomic_bool s_preparing_restart;
static bool s_usb_driver_installed; /* guarded by s_reconnect_mutex */
#if CONFIG_KVM_ENABLE_USB_VIDEO
static atomic_bool s_video_requested;
static atomic_bool s_video_visible;

const uint8_t *kvm_usb_config_descriptor(const uint8_t *descriptor)
{
    if (atomic_load(&s_video_visible)) {
        return descriptor;
    }
    if (descriptor == s_fs_config_descriptor) {
        return s_fs_config_without_video;
    }
    return descriptor == s_hs_config_descriptor ? s_hs_config_without_video : descriptor;
}
#endif

static void reconnect_cb(void *arg)
{
    (void)arg;
    xSemaphoreTake(s_reconnect_mutex, portMAX_DELAY);
    /* A previous expiry may already be dispatched when a new detach starts. */
    if (!atomic_load(&s_preparing_restart) && atomic_load(&s_replugging)
        && esp_timer_get_time() >= s_reconnect_at_us) {
#if CONFIG_KVM_ENABLE_USB_VIDEO
        atomic_store(&s_video_visible, atomic_load(&s_video_requested));
#endif
        tud_connect();
        atomic_store(&s_replugging, false);
    }
    xSemaphoreGive(s_reconnect_mutex);
}

static void reattach_locked(uint32_t off_ms)
{
    if (atomic_load(&s_preparing_restart)) {
        return;
    }
    atomic_store(&s_replugging, true);
    tud_disconnect();
    const int64_t off_us = (int64_t)off_ms * 1000;
    s_reconnect_at_us = esp_timer_get_time() + off_us;
    (void)esp_timer_stop(s_reconnect_timer);
    (void)esp_timer_start_once(s_reconnect_timer, off_us);
}

static void reattach(uint32_t off_ms)
{
    SemaphoreHandle_t mutex = atomic_load(&s_reconnect_mutex);
    if (!mutex) {
        return;
    }
    xSemaphoreTake(mutex, portMAX_DELAY);
    if (s_reconnect_timer) {
        reattach_locked(off_ms);
    }
    xSemaphoreGive(mutex);
}

static bool finish_initial_reattach(void)
{
    xSemaphoreTake(s_reconnect_mutex, portMAX_DELAY);
    /* A restart or a timed replug can take over during the boot delay. */
    bool connected = false;
    if (!atomic_load(&s_preparing_restart) && !atomic_load(&s_replugging)) {
        connected = tud_connect();
    }
    xSemaphoreGive(s_reconnect_mutex);
    return connected;
}

/*
 * The replug at the end of usb_hid_init() is one attempt, and it can be missed:
 * a target that is itself booting, or is in the middle of its own bus reset,
 * looks at the input at the wrong moment and never comes back to it. The
 * operator then finds a keyboard that is dead until the cable is pulled by
 * hand - which is the whole thing this is here to avoid. So while nothing has
 * enumerated us, try again: ten seconds after the last attempt, then twenty,
 * then forty, and then stop. A target that is simply switched off is left in
 * peace rather than poked forever.
 *
 * A host that is talking to us right now is left alone too: the enumeration
 * trace grows with every descriptor request, so a trace that moved since the
 * last check means a conversation is under way and a replug would cut it off.
 */
#define REATTACH_TRIES 3
static const int64_t k_reattach_delay_us[REATTACH_TRIES] = {10000000, 20000000, 40000000};

static esp_timer_handle_t s_watchdog_timer;
static int s_watchdog_try;   /* attempts already scheduled, 0..REATTACH_TRIES */
static int s_watchdog_probe; /* s_probe_n as of the last check */
static bool s_no_bus_said;   /* the "no bus" line is written once per spell */

static void watchdog_arm(void)
{
    if (!s_watchdog_timer || s_watchdog_try >= REATTACH_TRIES) {
        return;
    }
    s_watchdog_probe = s_probe_n;
    (void)esp_timer_start_once(s_watchdog_timer, k_reattach_delay_us[s_watchdog_try]);
    s_watchdog_try++;
}

/* Look again after the same wait, without spending one of the three tries. */
static void watchdog_wait_again(void)
{
    if (!s_watchdog_timer) {
        return;
    }
    const int i = s_watchdog_try < REATTACH_TRIES ? s_watchdog_try : REATTACH_TRIES - 1;
    s_watchdog_probe = s_probe_n;
    (void)esp_timer_start_once(s_watchdog_timer, k_reattach_delay_us[i]);
}

static void watchdog_cb(void *arg)
{
    (void)arg;
    if (tud_mounted()) {
        return; /* enumerated: nothing to fix and nothing more to schedule */
    }
    /*
     * No bus at all - the target's port has no power, or the cable is out.
     * Re-plugging is toggling a pull-up on a wire nobody is listening to, so
     * spending a try on it only fills the log with attempts that cannot work.
     * Keep looking instead, and keep all three tries for when the port comes
     * back: a machine that slept for an hour deserves them more than the first
     * forty seconds after it went away did.
     */
    if (!tud_connected()) {
        if (!s_no_bus_said) {
            ESP_LOGW(TAG, "no live bus on the target's port - a re-plug from here cannot help");
            s_no_bus_said = true;
        }
        watchdog_wait_again();
        return;
    }
    if (s_no_bus_said) {
        ESP_LOGI(TAG, "the target's port is live again");
        s_no_bus_said = false;
    }
    if (s_probe_n != s_watchdog_probe) {
        /* Mid-enumeration. Give it another window instead of interrupting it. */
        watchdog_arm();
        return;
    }
    ESP_LOGW(TAG, "no host enumeration yet; re-attaching (try %d of %d)", s_watchdog_try,
             REATTACH_TRIES);
    reattach(USB_REATTACH_LONG_MS);
    watchdog_arm();
}

void usb_hid_reattach(void)
{
    ESP_LOGI(TAG, "re-attaching to the target on request (%d ms off the bus)",
             USB_REATTACH_LONG_MS);
    reattach(USB_REATTACH_LONG_MS);
}

/*
 * Leave the bus the way a pulled cable does before a deliberate restart. Reset
 * alone drops the device while the host still has it configured, and a host
 * that stays powered - a BIOS, a console - can keep that half-gone device
 * around. A second off the bus reads as a removal to any hub. The idea is from
 * ZacharyLeahan's espkvm-xbox, where a powered original Xbox kept a dead
 * controller otherwise. Nothing reconnects it: the restart follows.
 */
void usb_hid_prepare_restart(void)
{
    /* Publish restart before USB initialization can publish its mutex. */
    atomic_store(&s_preparing_restart, true);
    SemaphoreHandle_t mutex = atomic_load(&s_reconnect_mutex);
    if (!mutex) {
        return;
    }
    xSemaphoreTake(mutex, portMAX_DELAY);
    if (!s_usb_driver_installed) {
        xSemaphoreGive(mutex);
        return;
    }
    atomic_store(&s_replugging, true);
    if (s_reconnect_timer) {
        (void)esp_timer_stop(s_reconnect_timer);
    }
    if (s_watchdog_timer) {
        (void)esp_timer_stop(s_watchdog_timer);
    }
    tud_disconnect();
    xSemaphoreGive(mutex);
    vTaskDelay(pdMS_TO_TICKS(USB_REATTACH_LONG_MS));
}

#if CONFIG_KVM_ENABLE_USB_VIDEO
static void usb_video_visibility(bool visible)
{
    xSemaphoreTake(s_reconnect_mutex, portMAX_DELAY);
    atomic_store(&s_video_requested, visible);
    /* A scheduled reconnect can present the latest descriptor by itself. */
    if (!atomic_load(&s_replugging) && atomic_load(&s_video_visible) != visible) {
        reattach_locked(USB_REATTACH_LONG_MS);
    }
    xSemaphoreGive(s_reconnect_mutex);
}
#endif

/* ---- serial port (CDC ACM) ---------------------------------------------- */
/*
 * A serial port on the cable the target already has: Linux makes it ttyACM0,
 * macOS cu.usbmodem*, Windows a COM port, all with drivers they ship. What the
 * target sends goes to the serial console's ring through s_cdc_rx.
 */
static bool s_cdc_present;
static void (*s_cdc_rx)(const uint8_t *data, size_t len);
static void (*s_cdc_line)(bool dtr);

static void cdc_line_cb(int itf, cdcacm_event_t *event)
{
    (void)itf;
    if (s_cdc_line) {
        s_cdc_line(event->line_state_changed_data.dtr);
    }
}

static void cdc_rx_cb(int itf, cdcacm_event_t *event)
{
    (void)event;
    uint8_t buf[256];
    size_t n = 0;
    while (tinyusb_cdcacm_read((tinyusb_cdcacm_itf_t)itf, buf, sizeof(buf), &n) == ESP_OK && n > 0) {
        if (s_cdc_rx) {
            s_cdc_rx(buf, n);
        }
    }
}

bool usb_hid_serial_present(void)
{
    return s_cdc_present;
}

static uint32_t s_fns_on, s_fns_left_out;

void usb_hid_functions(uint32_t *on, uint32_t *left_out)
{
    if (on) {
        *on = s_fns_on;
    }
    if (left_out) {
        *left_out = s_fns_left_out;
    }
}

void usb_hid_serial_set_rx(void (*cb)(const uint8_t *data, size_t len))
{
    s_cdc_rx = cb;
}

void usb_hid_serial_set_line_state(void (*cb)(bool dtr))
{
    s_cdc_line = cb;
}

size_t usb_hid_serial_write(const void *data, size_t len)
{
    if (!s_cdc_present) {
        return 0;
    }
    /*
     * With the port closed on the target (no DTR) TinyUSB lets the FIFO be
     * overwritten, so nothing here waits on a reader that is not there. With
     * it open, give the target up to half a second to take a full FIFO.
     */
    const uint8_t *p = data;
    size_t done = 0;
    for (int tries = 0; done < len && tries < 50; tries++) {
        done += tinyusb_cdcacm_write_queue(TINYUSB_CDC_ACM_0, p + done, len - done);
        if (tinyusb_cdcacm_write_flush(TINYUSB_CDC_ACM_0, 0) == ESP_OK && done == len) {
            break;
        }
        if (done < len) {
            vTaskDelay(pdMS_TO_TICKS(10));
        }
    }
    return done;
}

/* ---- MSC (virtual media) callbacks -------------------------------------- */
/*
 * The target sees one removable LUN. Its medium is whatever kvm_media has
 * inserted; with none the drive answers "no medium" like an empty card reader, which
 * every host understands. The disk lives on the microSD (or on-flash rescue) and
 * is read on the target's behalf, so the firmware never yields the card - uploads
 * and target reads run at the same time. It is read-only except for the whole-card
 * passthrough, which the target may write while it owns the card exclusively.
 */

/*
 * The device type the host sees: a CD-ROM for .iso images (so it boots and mounts
 * as an optical drive), a removable disk otherwise. The host reads this once, at
 * enumeration; usb_hid_msc_set_type re-attaches the device when the type changes
 * so it is read again. s_msc_present tracks whether the MSC interface is even in
 * the descriptor (only when virtual media was enabled at boot). Block size follows
 * the type: 2048 for a CD, 512 for a disk.
 */
static bool s_msc_cdrom;
static bool s_msc_present;

static uint32_t msc_block_size(void)
{
    return s_msc_cdrom ? 2048u : 512u;
}

/* Setting usb_name: ESP-KVM's own names, plain ones, or the operator's own. */
enum { USB_NAME_ESPKVM, USB_NAME_PLAIN, USB_NAME_CUSTOM };
static int s_usb_name;
static char s_msc_cust_vendor[9], s_msc_cust_product[17];

/* The drive's SCSI names, space-padded as SCSI wants them. */
static void msc_names(uint8_t vendor[8], uint8_t product[16])
{
    if (s_usb_name == USB_NAME_CUSTOM) {
        memcpy(vendor, s_msc_cust_vendor, 8);
        memcpy(product, s_msc_cust_product, 16);
    } else if (s_usb_name == USB_NAME_PLAIN) {
        memcpy(vendor, "Generic ", 8);
        memcpy(product, s_msc_cdrom ? "USB CD-ROM      " : "USB Disk        ", 16);
    } else {
        memcpy(vendor, "ESP-KVM ", 8);
        memcpy(product, "Virtual Media   ", 16);
    }
}

void tud_msc_inquiry_cb(uint8_t lun, uint8_t vendor_id[8], uint8_t product_id[16],
                        uint8_t product_rev[4])
{
    (void)lun;
    msc_names(vendor_id, product_id);
    memcpy(product_rev, "1.0 ", 4);
}

/* The medium the host was last told about. A swap to another image, or to the
 * whole card, has to reach the host as a medium change: without it Linux keeps
 * the old size and partition table, and the new medium does not show up. */
static kvm_media_t s_msc_seen;
static bool s_msc_seen_valid;

bool tud_msc_test_unit_ready_cb(uint8_t lun)
{
    (void)lun;
    msc_forget_request(); /* a read still out was given up on */
    kvm_media_t m;
    kvm_media_info(&m);
    const bool changed = s_msc_seen_valid &&
                         (m.present != s_msc_seen.present || m.cdrom != s_msc_seen.cdrom ||
                          m.block_size != s_msc_seen.block_size ||
                          m.block_count != s_msc_seen.block_count ||
                          strncmp(m.name, s_msc_seen.name, sizeof(m.name)) != 0);
    s_msc_seen = m;
    s_msc_seen_valid = true;
    if (changed && m.present) {
        /* Unit attention, "not ready to ready change, medium may have changed":
         * the host reads the capacity and the partition table again. */
        tud_msc_set_sense(lun, SCSI_SENSE_UNIT_ATTENTION, 0x28, 0x00);
        return false;
    }
    if (!m.present) {
        /* Not ready, no medium - the standard "empty drive" answer (sense
         * 3A). Without setting sense a host may keep polling or error out. */
        tud_msc_set_sense(lun, SCSI_SENSE_NOT_READY, 0x3A, 0x00);
        return false;
    }
    return true;
}

void tud_msc_capacity_cb(uint8_t lun, uint32_t *block_count, uint16_t *block_size)
{
    (void)lun;
    kvm_media_t m;
    kvm_media_info(&m);
    *block_count = (uint32_t)m.block_count;
    *block_size = (uint16_t)m.block_size;
}

bool tud_msc_start_stop_cb(uint8_t lun, uint8_t power_condition, bool start, bool load_eject)
{
    (void)lun;
    (void)power_condition;
    (void)start;
    /* The host's software-eject (e.g. dragging the disk to the trash) removes
     * the medium; the operator re-inserts it from the console. */
    if (load_eject && !start) {
        ESP_LOGI(TAG, "the target ejected the drive");
        kvm_media_eject();
    }
    return true;
}

bool tud_msc_is_writable_cb(uint8_t lun)
{
    (void)lun;
    /* Only the whole-card passthrough is writable; everything else is read-only. */
    kvm_media_t m;
    kvm_media_info(&m);
    return m.writable;
}

/*
 * Reads and writes go to the media task, and TinyUSB waits for the answer
 * without holding its own task: keys and the mouse keep moving while a card or
 * a network is slow.
 *
 * The host may give up on a command before it is answered: after 30 s Linux
 * and Windows reset the drive, and then send the next command. The old answer
 * must not complete the new one. So each request has a number, the newest is
 * the only one TinyUSB waits for, and a bus reset or any other command ends
 * it. An answer for another number is dropped. Requests also carry their own
 * buffer: TinyUSB reuses its endpoint buffer for the next command as soon as
 * it gave up on this one. Two of them, as the media queue holds two requests.
 */
static portMUX_TYPE s_msc_mux = portMUX_INITIALIZER_UNLOCKED;
static uint32_t s_msc_seq;
static uint32_t s_msc_want;     /* the request TinyUSB waits for, 0: none */
static uint8_t *s_msc_ep;       /* its endpoint buffer */
static uint8_t *s_msc_buf[2];   /* PSRAM, CFG_TUD_MSC_EP_BUFSIZE each */

/* The sense of the last failed read or write. TinyUSB sets "no medium" on any
 * error from an asynchronous read or write, which would tell the host the disc
 * went away when one read failed. REQUEST SENSE answers with this instead. */
static bool s_msc_own_sense;
static uint8_t s_msc_sense[3];

static void msc_forget_request(void)
{
    taskENTER_CRITICAL(&s_msc_mux);
    s_msc_want = 0;
    taskEXIT_CRITICAL(&s_msc_mux);
}

static void msc_fail(uint8_t lun, uint8_t key, uint8_t asc, uint8_t ascq)
{
    tud_msc_set_sense(lun, key, asc, ascq);
    s_msc_sense[0] = key;
    s_msc_sense[1] = asc;
    s_msc_sense[2] = ascq;
    s_msc_own_sense = true;
}

int32_t tud_msc_request_sense_cb(uint8_t lun, void *buffer, uint16_t bufsize)
{
    (void)lun;
    if (s_msc_own_sense && bufsize >= 14) {
        uint8_t *b = buffer; /* fixed format: key at 2, ASC at 12, ASCQ at 13 */
        b[2] = (uint8_t)((b[2] & 0xF0) | (s_msc_sense[0] & 0x0F));
        b[12] = s_msc_sense[1];
        b[13] = s_msc_sense[2];
    }
    s_msc_own_sense = false;
    return 18; /* sizeof(scsi_sense_fixed_resp_t) */
}

static void msc_done(int32_t result, void *arg, bool write)
{
    const uint32_t id = (uint32_t)(uintptr_t)arg;
    taskENTER_CRITICAL(&s_msc_mux);
    const bool current = id && id == s_msc_want;
    if (current) {
        s_msc_want = 0;
    }
    uint8_t *ep = s_msc_ep;
    taskEXIT_CRITICAL(&s_msc_mux);
    if (!current) {
        return; /* the host gave up on it, and has moved on */
    }
    if (result == KVM_MEDIA_ERR_NO_MEDIUM) {
        msc_fail(0, SCSI_SENSE_NOT_READY, 0x3A, 0x00);
    } else if (result < 0) {
        /* Unrecovered read error, or a write fault. */
        msc_fail(0, SCSI_SENSE_MEDIUM_ERROR, write ? 0x03 : 0x11, 0x00);
    } else if (!write) {
        memcpy(ep, s_msc_buf[id & 1], (size_t)result);
    }
    tud_msc_async_io_done(result < 0 ? TUD_MSC_RET_ERROR : result, false);
}

static void msc_read_done(int32_t result, void *arg)
{
    msc_done(result, arg, false);
}

static void msc_write_done(int32_t result, void *arg)
{
    msc_done(result, arg, true);
}

/* A new request: its number and buffer, or 0 with no memory. */
static uint32_t msc_begin(uint8_t *ep, uint32_t len)
{
    s_msc_own_sense = false;
    for (int i = 0; i < 2; i++) {
        if (!s_msc_buf[i]) {
            s_msc_buf[i] = heap_caps_malloc(CFG_TUD_MSC_EP_BUFSIZE, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
        }
        if (!s_msc_buf[i]) {
            return 0;
        }
    }
    if (len > CFG_TUD_MSC_EP_BUFSIZE) {
        return 0;
    }
    taskENTER_CRITICAL(&s_msc_mux);
    uint32_t id = ++s_msc_seq;
    if (!id) {
        id = s_msc_seq = 1;
    }
    s_msc_want = id;
    s_msc_ep = ep;
    taskEXIT_CRITICAL(&s_msc_mux);
    return id;
}

int32_t tud_msc_read10_cb(uint8_t lun, uint32_t lba, uint32_t offset, void *buffer, uint32_t bufsize)
{
    const uint64_t addr = (uint64_t)lba * msc_block_size() + offset;
    const uint32_t id = msc_begin(buffer, bufsize);
    if (!id || kvm_media_read_async(addr, s_msc_buf[id & 1], bufsize, msc_read_done,
                                    (void *)(uintptr_t)id) != ESP_OK) {
        msc_forget_request();
        msc_fail(lun, SCSI_SENSE_NOT_READY, 0x04, 0x01); /* becoming ready: try again */
        return TUD_MSC_RET_ERROR;
    }
    return TUD_MSC_RET_ASYNC;
}

int32_t tud_msc_write10_cb(uint8_t lun, uint32_t lba, uint32_t offset, uint8_t *buffer,
                           uint32_t bufsize)
{
    kvm_media_t m;
    kvm_media_info(&m);
    if (!m.writable) {
        /* Reject with a write-protect sense; is_writable_cb already told the host. */
        msc_fail(lun, SCSI_SENSE_DATA_PROTECT, 0x27, 0x00);
        return TUD_MSC_RET_ERROR;
    }
    const uint64_t addr = (uint64_t)lba * msc_block_size() + offset;
    const uint32_t id = msc_begin(buffer, bufsize);
    if (id) {
        memcpy(s_msc_buf[id & 1], buffer, bufsize);
    }
    if (!id || kvm_media_write_async(addr, s_msc_buf[id & 1], bufsize, msc_write_done,
                                     (void *)(uintptr_t)id) != ESP_OK) {
        msc_forget_request();
        msc_fail(lun, SCSI_SENSE_NOT_READY, 0x04, 0x01);
        return TUD_MSC_RET_ERROR;
    }
    return TUD_MSC_RET_ASYNC;
}

/* What the host has been told about media events, for the optical drive. */
static mmc_events_t s_mmc_events;

/* Changes whenever another image goes in, even one of the same size. */
static uint32_t media_id(const kvm_media_t *m)
{
    uint32_t h = 2166136261u;
    for (const char *c = m->name; *c; c++) {
        h = (h ^ (uint8_t)*c) * 16777619u;
    }
    return h ^ (uint32_t)m->block_count;
}

int32_t tud_msc_scsi_cb(uint8_t lun, uint8_t const scsi_cmd[16], void *buffer, uint16_t bufsize)
{
    msc_forget_request(); /* a read still out was given up on */
    if (s_msc_cdrom) {
        /* An optical drive: READ TOC, GET CONFIGURATION, media events and the
         * rest that Windows, macOS and some firmware ask before trusting it. */
        kvm_media_t km;
        kvm_media_info(&km);
        const mmc_media_t m = {.present = km.present, .blocks = km.block_count, .id = media_id(&km)};
        mmc_sense_t sense = {0};
        const int32_t r = mmc_command(scsi_cmd, &m, &s_mmc_events, buffer, bufsize, &sense);
        if (r != MMC_NOT_MMC) {
            if (r < 0) {
                tud_msc_set_sense(lun, sense.key, sense.asc, sense.ascq);
            }
            return r;
        }
    }
    switch (scsi_cmd[0]) {
    case SCSI_CMD_PREVENT_ALLOW_MEDIUM_REMOVAL:
        /* We never lock the medium; acknowledge and move on. */
        return 0;
    default:
        tud_msc_set_sense(lun, SCSI_SENSE_ILLEGAL_REQUEST, 0x20, 0x00);
        return -1;
    }
}

uint32_t tud_msc_inquiry2_cb(uint8_t lun, scsi_inquiry_resp_t *resp, uint32_t bufsize)
{
    (void)lun;
    (void)bufsize;
    resp->peripheral_device_type = s_msc_cdrom ? SCSI_PDT_CD_DVD : SCSI_PDT_DIRECT_ACCESS;
    resp->is_removable = 1;
    msc_names(resp->vendor_id, resp->product_id);
    memcpy(resp->product_rev, "1.0 ", 4);
    return sizeof(scsi_inquiry_resp_t);
}

void usb_hid_msc_set_type(bool cdrom)
{
    if (cdrom == s_msc_cdrom) {
        return;
    }
    s_msc_cdrom = cdrom;
    /* A new drive to the host: it hears about the disc in it afresh. */
    memset(&s_mmc_events, 0, sizeof(s_mmc_events));
    /* Nothing for the host to re-read until the drive exists and is enumerated. */
    if (!s_msc_present || !tud_mounted()) {
        return;
    }
    /* Drop off the bus and come back, so the host re-issues INQUIRY and picks up
     * the new device type. The HID endpoints blink out for the ~100 ms this
     * takes, which is the cost of swapping an ISO for a disk image. */
    reattach(USB_REATTACH_MS);
}

/* ---- report emission ---------------------------------------------------- */

/** Wait for the previous report to leave the endpoint. */
static bool wait_report_sent(void)
{
    return ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(80)) > 0;
}

/*
 * Submit one report and wait for it to leave the endpoint, retrying once if the
 * endpoint is still busy with a prior report. Any stale completion left by an
 * earlier timeout is cleared first so it cannot satisfy this wait early: the
 * completion callback is not per-instance, but only one report is ever in flight
 * at a time, so a single shared notification is correct once stale ones are
 * dropped. Without the retry a report dropped on a busy endpoint - typically the
 * key-up/button-up after the host stalled an IN transfer past the 80 ms wait -
 * was never resent, leaving the key or button stuck down on the target.
 */
static void hid_emit(int fn, uint8_t id, const void *data, uint16_t len)
{
    const int inst = s_inst[fn];
    if (inst < 0) {
        return; /* no such interface: waiting on it would stall the others */
    }
    (void)ulTaskNotifyTake(pdTRUE, 0); /* drop any stale completion from a prior timeout */
    for (int attempt = 0; attempt < 2; attempt++) {
        if (tud_hid_n_report((uint8_t)inst, id, data, len)) {
            if (wait_report_sent()) {
                kvm_timing_input((uint8_t)fn, id, len ? *(const uint8_t *)data : 0, esp_timer_get_time());
            }
            return;
        }
        /* Endpoint busy: wait for the in-flight report to drain, then retry. */
        if (!wait_report_sent()) {
            return;
        }
    }
}

/*
 * The port has one pointer, absolute or relative by the pointer mode, but
 * both kinds of motion arrive: the touch trackpad and the jiggler move by
 * deltas in absolute mode, VNC and direct touch by position in relative mode.
 * The other kind is turned into this one with the target's screen size in
 * pixels. In absolute mode that is exact. In relative mode the target's own
 * pointer acceleration bends it, so a position lands near, not on, its spot.
 */
static usb_hid_screen_fn_t s_screen_fn;
/* What a conversion left below one unit, carried to the next one. */
static int32_t s_carry_x, s_carry_y;

void usb_hid_set_screen_fn(usb_hid_screen_fn_t fn)
{
    s_screen_fn = fn;
}

static void screen_size(int32_t *w, int32_t *h)
{
    uint16_t sw = 0, sh = 0;
    if (s_screen_fn) {
        s_screen_fn(&sw, &sh);
    }
    *w = sw ? sw : 1920; /* no picture yet: the common size */
    *h = sh ? sh : 1080;
}

/* @p delta in one unit, scaled by @p num / @p den, the remainder kept in @p carry. */
static int32_t scale_carry(int32_t delta, int32_t num, int32_t den, int32_t *carry)
{
    const int32_t v = delta * num + *carry;
    const int32_t out = v / den;
    *carry = v - out * den;
    return out;
}

static int32_t clamp_abs(int32_t v)
{
    return v < 0 ? 0 : v > USB_HID_ABS_MAX ? USB_HID_ABS_MAX : v;
}

bool usb_hid_pointer_relative(void)
{
    return atomic_load(&s_rel_mode);
}

static void send_abs(const abs_mouse_report_t *r)
{
    if (atomic_load(&s_rel_mode)) {
        int32_t w, h;
        screen_size(&w, &h);
        const rel_mouse_report_t rel = {
            .buttons = r->buttons,
            .dx = (int16_t)scale_carry((int32_t)r->x - s_last_abs_x, w, USB_HID_ABS_MAX + 1, &s_carry_x),
            .dy = (int16_t)scale_carry((int32_t)r->y - s_last_abs_y, h, USB_HID_ABS_MAX + 1, &s_carry_y),
            .wheel = r->wheel,
            .pan = r->pan,
        };
        s_last_abs_x = r->x;
        s_last_abs_y = r->y;
        hid_emit(FN_PTR, RID_REL_MOUSE, &rel, sizeof(rel));
        return;
    }
    s_last_abs_x = r->x;
    s_last_abs_y = r->y;
    hid_emit(FN_PTR, RID_ABS_MOUSE, r, sizeof(*r));
}

static void send_rel(uint8_t buttons, int32_t dx, int32_t dy, int8_t wheel, int8_t pan)
{
    if (dx > INT16_MAX) {
        dx = INT16_MAX;
    } else if (dx < INT16_MIN) {
        dx = INT16_MIN;
    }
    if (dy > INT16_MAX) {
        dy = INT16_MAX;
    } else if (dy < INT16_MIN) {
        dy = INT16_MIN;
    }
    if (!atomic_load(&s_rel_mode)) {
        int32_t w, h;
        screen_size(&w, &h);
        const abs_mouse_report_t abs = {
            .buttons = buttons,
            .x = (uint16_t)clamp_abs(s_last_abs_x +
                                     scale_carry(dx, USB_HID_ABS_MAX + 1, w, &s_carry_x)),
            .y = (uint16_t)clamp_abs(s_last_abs_y +
                                     scale_carry(dy, USB_HID_ABS_MAX + 1, h, &s_carry_y)),
            .wheel = wheel,
            .pan = pan,
        };
        send_abs(&abs);
        return;
    }
    rel_mouse_report_t r = {
        .buttons = buttons,
        .dx = (int16_t)dx,
        .dy = (int16_t)dy,
        .wheel = wheel,
        .pan = pan,
    };
    hid_emit(FN_PTR, RID_REL_MOUSE, &r, sizeof(r));
}

static void send_keyboard(uint8_t modifier, const uint8_t keycode[HID_KBD_KEYS])
{
    if (s_inst[FN_KBD] < 0) {
        return;
    }
    (void)ulTaskNotifyTake(pdTRUE, 0); /* drop any stale completion from a prior timeout */
    for (int attempt = 0; attempt < 2; attempt++) {
        if (tud_hid_n_keyboard_report((uint8_t)s_inst[FN_KBD], 0, modifier, (uint8_t *)keycode)) {
            (void)wait_report_sent();
            return;
        }
        if (!wait_report_sent()) {
            return;
        }
    }
}

static void send_consumer(uint16_t usage)
{
    hid_emit(FN_PTR, RID_CONSUMER, &usage, sizeof(usage));
}

static const pad_report_t k_pad_idle = {
    .buttons = 0, .hat = USB_HID_PAD_HAT_NONE, .lx = 128, .ly = 128, .rx = 128, .ry = 128,
};

/* The same state in the Xbox 360 pad's words. Buttons go by position: the
 * bottom face button (the Switch's B) is the Xbox's A. Its Y axes point up. */
static void to_xinput(const pad_report_t *r, uint8_t out[XINPUT_REPORT_LEN])
{
    static const struct {
        uint16_t pad;
        uint16_t xi;
    } map[] = {
        {USB_HID_PAD_PLUS, 0x0010},   {USB_HID_PAD_MINUS, 0x0020}, {USB_HID_PAD_LSTICK, 0x0040},
        {USB_HID_PAD_RSTICK, 0x0080}, {USB_HID_PAD_L, 0x0100},     {USB_HID_PAD_R, 0x0200},
        {USB_HID_PAD_HOME, 0x0400},   {USB_HID_PAD_B, 0x1000},     {USB_HID_PAD_A, 0x2000},
        {USB_HID_PAD_Y, 0x4000},      {USB_HID_PAD_X, 0x8000},
    };
    /* hat 0..7 clockwise from up -> up 1, down 2, left 4, right 8 */
    static const uint16_t hat_bits[8] = {0x1, 0x9, 0x8, 0xA, 0x2, 0x6, 0x4, 0x5};
    uint16_t b = r->hat < 8 ? hat_bits[r->hat] : 0;
    for (size_t i = 0; i < sizeof(map) / sizeof(map[0]); i++) {
        if (r->buttons & map[i].pad) {
            b |= map[i].xi;
        }
    }
    const int16_t axes[4] = {
        (int16_t)((r->lx - 128) * 256),
        (int16_t)(r->ly <= 0 ? 32767 : -((r->ly - 128) * 256)),
        (int16_t)((r->rx - 128) * 256),
        (int16_t)(r->ry <= 0 ? 32767 : -((r->ry - 128) * 256)),
    };
    memset(out, 0, XINPUT_REPORT_LEN);
    out[0] = 0x00; /* message type: input */
    out[1] = XINPUT_REPORT_LEN;
    out[2] = (uint8_t)(b & 0xff);
    out[3] = (uint8_t)(b >> 8);
    out[4] = (r->buttons & USB_HID_PAD_ZL) ? 255 : 0;
    out[5] = (r->buttons & USB_HID_PAD_ZR) ? 255 : 0;
    for (int i = 0; i < 4; i++) {
        out[6 + 2 * i] = (uint8_t)((uint16_t)axes[i] & 0xff);
        out[7 + 2 * i] = (uint8_t)((uint16_t)axes[i] >> 8);
    }
}

/* The original Xbox pad: d-pad, Start, Back and the stick clicks as bits, then
 * eight pressure bytes (A B X Y Black White LT RT), then the sticks as in
 * XInput. Black and White sit where R and L are. Home and Capture have no
 * button there. */
static void to_xid(const pad_report_t *r, uint8_t out[XINPUT_REPORT_LEN])
{
    uint8_t xi[XINPUT_REPORT_LEN];
    to_xinput(r, xi);
    memset(out, 0, XINPUT_REPORT_LEN);
    out[1] = XINPUT_REPORT_LEN;
    out[2] = (uint8_t)(xi[2] & 0xFF); /* up down left right start back LS RS: XInput's low byte */
    static const uint16_t press[8] = {
        USB_HID_PAD_B, USB_HID_PAD_A, USB_HID_PAD_Y, USB_HID_PAD_X,
        USB_HID_PAD_R, USB_HID_PAD_L, USB_HID_PAD_ZL, USB_HID_PAD_ZR,
    };
    for (int i = 0; i < 8; i++) {
        out[4 + i] = (r->buttons & press[i]) ? 255 : 0;
    }
    memcpy(out + 12, xi + 6, 8);
}

static void xinput_done(void)
{
    if (s_hid_task) {
        xTaskNotifyGive(s_hid_task);
    }
}

static void send_pad(const pad_report_t *r)
{
    s_pad_last = *r;
    if (s_pad == PAD_OFF) {
        return;
    }
    if (s_pad_kind == PAD_HORI) {
        hid_emit(FN_PAD, 0, r, sizeof(*r));
        return;
    }
    uint8_t rep[XINPUT_REPORT_LEN];
    if (s_pad_kind == PAD_XID) {
        to_xid(r, rep);
    } else {
        to_xinput(r, rep);
    }
    (void)ulTaskNotifyTake(pdTRUE, 0);
    for (int attempt = 0; attempt < 2; attempt++) {
        if (xinput_send(rep)) {
            (void)wait_report_sent();
            return;
        }
        if (!wait_report_sent()) {
            return;
        }
    }
}

static void send_release_all(void)
{
    memset(&s_console_keys, 0, sizeof(s_console_keys));
    memset(&s_vnc_keys, 0, sizeof(s_vnc_keys));
    s_console_buttons = s_vnc_buttons = 0;
    const uint8_t none[HID_KBD_KEYS] = {0};
    send_keyboard(0, none);
    send_pad(&k_pad_idle);
    send_consumer(0);
    send_rel(0, 0, 0, 0, 0);
    /*
     * The absolute pointer needs its own release. Clearing only the relative
     * one leaves a button the host believes is still down on the other report,
     * and the symptom is a target whose pointer moves but never clicks -
     * everything reads as one endless drag. Re-send the last position so the
     * release does not also teleport the cursor.
     */
    const abs_mouse_report_t idle = {
        .buttons = 0,
        .x = s_last_abs_x,
        .y = s_last_abs_y,
        .wheel = 0,
        .pan = 0,
    };
    send_abs(&idle);
}

static void send_combined_keyboard(void)
{
    uint8_t modifier = s_console_keys.modifier | s_vnc_keys.modifier;
    uint8_t keys[HID_KBD_KEYS] = {0};
    unsigned n = 0;
    const uint8_t *sources[] = {s_console_keys.keycode, s_vnc_keys.keycode};
    for (size_t source = 0; source < sizeof(sources) / sizeof(sources[0]); source++) {
        for (unsigned i = 0; i < HID_KBD_KEYS; i++) {
            const uint8_t key = sources[source][i];
            if (!key) continue;
            bool duplicate = false;
            for (unsigned j = 0; j < n; j++) duplicate |= keys[j] == key;
            if (!duplicate && n < HID_KBD_KEYS) keys[n++] = key;
        }
    }
    send_keyboard(modifier, keys);
}

static void send_console_release(void)
{
    memset(&s_console_keys, 0, sizeof(s_console_keys));
    s_console_buttons = 0;
    send_combined_keyboard();
    send_pad(&k_pad_idle);
    send_consumer(0);
    send_rel(0, 0, 0, 0, 0);
    const abs_mouse_report_t idle = {
        .buttons = s_vnc_buttons,
        .x = s_last_abs_x,
        .y = s_last_abs_y,
        .wheel = 0,
        .pan = 0,
    };
    send_abs(&idle);
}

static void send_vnc_release(void)
{
    memset(&s_vnc_keys, 0, sizeof(s_vnc_keys));
    s_vnc_buttons = 0;
    send_combined_keyboard();
    const abs_mouse_report_t idle = {
        .buttons = s_console_buttons,
        .x = s_last_abs_x,
        .y = s_last_abs_y,
        .wheel = 0,
        .pan = 0,
    };
    send_abs(&idle);
}

/**
 * Fold a newer message into a pending one of the same kind.
 * @return false when the kinds differ and the pending message must go out first.
 */
static bool merge_mouse(q_msg_t *acc, const q_msg_t *add)
{
    if (acc->type != add->type) {
        return false;
    }
    /* A nudge is two moves that cancel out. Folded together they become a
     * report with no motion in it, which is exactly the activity the target was
     * meant to see, so neither half may be merged. */
    if (acc->solo || add->solo) {
        return false;
    }
    /*
     * Coalesce motion, never a button edge. A click is a press report followed
     * by a release report; if both are waiting in the queue and get folded into
     * one, only the newest survives - the release - and the press is gone, so
     * the target sees the cursor move but never registers the click. Motion is
     * safe to drop because only the latest position matters; a change in the
     * buttons is not, so it forces the pending report out first.
     */
    const bool acc_abs = acc->type == Q_MOUSE_ABS || acc->type == Q_VNC_MOUSE_ABS;
    const bool add_abs = add->type == Q_MOUSE_ABS || add->type == Q_VNC_MOUSE_ABS;
    if (acc_abs != add_abs) {
        return false;
    }
    const uint8_t acc_buttons = acc_abs ? acc->u.abs.buttons : acc->u.rel.buttons;
    const uint8_t add_buttons = add_abs ? add->u.abs.buttons : add->u.rel.buttons;
    if (acc_buttons != add_buttons) {
        return false;
    }
    /* A held-button move is semantic input, not disposable cursor motion. In
     * particular, drawing and drag-and-drop targets need the intermediate
     * positions to reconstruct the path. Folding a whole held drag down to its
     * final position leaves some hosts with only the press and release marks.
     * The queue is deliberately deep enough to preserve these reports. */
    if (acc_buttons != 0) {
        return false;
    }
    if (acc_abs) {
        /* Only the newest position matters - intermediate ones are not motion
         * the target needs to see. Scroll clicks still accumulate. */
        const int wheel = (int)acc->u.abs.wheel + (int)add->u.abs.wheel;
        const int pan = (int)acc->u.abs.pan + (int)add->u.abs.pan;
        acc->u.abs = add->u.abs;
        acc->u.abs.wheel = (int8_t)(wheel > 127 ? 127 : (wheel < -127 ? -127 : wheel));
        acc->u.abs.pan = (int8_t)(pan > 127 ? 127 : (pan < -127 ? -127 : pan));
        return true;
    }
    acc->u.rel.buttons = add->u.rel.buttons;
    acc->u.rel.dx += add->u.rel.dx;
    acc->u.rel.dy += add->u.rel.dy;
    const int wheel = (int)acc->u.rel.wheel + (int)add->u.rel.wheel;
    const int pan = (int)acc->u.rel.pan + (int)add->u.rel.pan;
    acc->u.rel.wheel = (int8_t)(wheel > 127 ? 127 : (wheel < -127 ? -127 : wheel));
    acc->u.rel.pan = (int8_t)(pan > 127 ? 127 : (pan < -127 ? -127 : pan));
    return true;
}

/*
 * Ask a sleeping target to wake before typing at it.
 *
 * The descriptor has always said this device can wake the host, and hosts take
 * it - the log shows them enabling remote wakeup on their way down - but
 * nothing ever asked. So a machine that went to sleep stayed asleep while the
 * console dutifully sent keystrokes into a suspended bus. Pressing a key on a
 * KVM should wake the target, the way pressing one on a keyboard plugged
 * straight in does.
 *
 * Two things this cannot do. A host that never enabled remote wakeup refuses,
 * and one that cut the port's power entirely is not listening on any wire -
 * that is the case Wake-on-LAN and the ATX button exist for.
 */
static void wake_target_if_asleep(void)
{
    static bool refused;

    if (!tud_suspended()) {
        refused = false;
        return;
    }
    if (!tud_remote_wakeup()) {
        if (!refused) {
            ESP_LOGW(TAG, "the target is asleep and will not be woken over USB");
            refused = true;
        }
        return;
    }
    ESP_LOGI(TAG, "asked the sleeping target to wake");
    /* Give the resume somewhere to land. The host drives the bus back up in a
     * few tens of milliseconds; a second is generous and costs nothing, because
     * nothing was getting through anyway. */
    for (int i = 0; i < 100 && tud_suspended(); i++) {
        vTaskDelay(pdMS_TO_TICKS(10));
    }
}

/*
 * Power on over USB, from the power menu, a button, a schedule or Home
 * Assistant.
 *
 * Unlike the wake above, this sends the wake signal even when the target never
 * enabled remote wakeup. A machine that is fully off does not enable anything:
 * a BIOS set to power on from the keyboard just watches the port for the
 * signal. The signal is only sent while the bus is idle, so a running target
 * never sees it. A port the target left without power hears nothing at all,
 * and then the device usually has no power either.
 */
static uint8_t s_rhport; /* the controller TinyUSB runs on, set by usb_hid_init */

usb_hid_power_t usb_hid_power_on(void)
{
    if (tud_mounted() && !tud_suspended()) {
        return USB_HID_POWER_AWAKE;
    }
    if (!tud_remote_wakeup()) {
        dcd_remote_wakeup(s_rhport);
    }
    ESP_LOGI(TAG, "sent the USB wake signal to power the target on");
    for (int i = 0; i < 300; i++) {
        vTaskDelay(pdMS_TO_TICKS(10));
        if (tud_mounted() && !tud_suspended()) {
            return USB_HID_POWER_WOKE;
        }
    }
    return USB_HID_POWER_NO_ANSWER;
}

static void dispatch(const q_msg_t *m)
{
    /* Every kind of input counts as a nudge: moving the mouse wakes a machine
     * as readily as typing, and an operator who reaches for either expects the
     * same thing to happen. The report itself still goes out afterwards.
     *
     * Releasing the keys is the exception. It is sent when a session ends, not
     * by anybody's hand, and waking a machine to tell it that nothing is held
     * down would be the device deciding on its own that sleep was over. */
    if (m->type != Q_RELEASE_ALL && m->type != Q_RELEASE_CONSOLE && m->type != Q_VNC_RELEASE) {
        wake_target_if_asleep();
    }

    switch (m->type) {
    case Q_MOUSE_ABS:
        s_console_buttons = m->u.abs.buttons;
        {
            abs_mouse_report_t report = m->u.abs;
            report.buttons = s_console_buttons | s_vnc_buttons;
            send_abs(&report);
        }
        break;
    case Q_VNC_MOUSE_ABS:
        s_vnc_buttons = m->u.abs.buttons;
        {
            abs_mouse_report_t report = m->u.abs;
            report.buttons = s_console_buttons | s_vnc_buttons;
            send_abs(&report);
        }
        break;
    case Q_MOUSE_REL:
        send_rel(m->u.rel.buttons, m->u.rel.dx, m->u.rel.dy, m->u.rel.wheel, m->u.rel.pan);
        break;
    case Q_KEY:
        s_console_keys.modifier = m->u.key.modifier;
        memcpy(s_console_keys.keycode, m->u.key.keycode, sizeof(s_console_keys.keycode));
        send_combined_keyboard();
        break;
    case Q_VNC_KEY:
        s_vnc_keys.modifier = m->u.key.modifier;
        memcpy(s_vnc_keys.keycode, m->u.key.keycode, sizeof(s_vnc_keys.keycode));
        send_combined_keyboard();
        break;
    case Q_CONSUMER:
        send_consumer(m->u.consumer);
        break;
    case Q_PAD:
        send_pad(&m->u.pad.r);
        if (m->u.pad.hold_ms) {
            /* A console reads a pad every few milliseconds and wants a press to
             * last a frame or two; a tap that only lasts one poll can be lost. */
            vTaskDelay(pdMS_TO_TICKS(m->u.pad.hold_ms) ? pdMS_TO_TICKS(m->u.pad.hold_ms) : 1);
            send_pad(&k_pad_idle);
        }
        break;
    case Q_RELEASE_ALL:
        send_release_all();
        break;
    case Q_RELEASE_CONSOLE:
        send_console_release();
        break;
    case Q_VNC_RELEASE:
        send_vnc_release();
        break;
    }
}

static void hid_worker(void *arg)
{
    (void)arg;
    q_msg_t msg;
    /* Under the task watchdog: a worker stuck in a USB transfer would otherwise
     * leave the keyboard dead with nothing in the log. The wait is bounded so
     * an idle queue still feeds the dog. */
    (void)esp_task_wdt_add(NULL);
    for (;;) {
        esp_task_wdt_reset();
        /* A real pad reports on every poll, wanted or not, and a console may
         * not take a pad that only speaks when something changes. Repeat the
         * last state when nothing else is queued. */
        const TickType_t idle = s_pad != PAD_OFF ? pdMS_TO_TICKS(8) : pdMS_TO_TICKS(1000);
        if (xQueueReceive(s_hid_q, &msg, idle ? idle : 1) != pdTRUE) {
            if (s_pad != PAD_OFF && tud_mounted() && !tud_suspended()) {
                const pad_report_t last = s_pad_last;
                send_pad(&last);
            }
            continue;
        }
        if (!tud_mounted()) {
            continue;
        }
        if (msg.type != Q_MOUSE_ABS && msg.type != Q_VNC_MOUSE_ABS && msg.type != Q_MOUSE_REL) {
            dispatch(&msg);
            continue;
        }

        /* Coalesce the motion that piled up while the previous report was in
         * flight: replaying every queued position would lag behind the operator. */
        q_msg_t acc = msg;
        for (;;) {
            q_msg_t next;
            if (xQueuePeek(s_hid_q, &next, 0) != pdTRUE) {
                break;
            }
            if (!merge_mouse(&acc, &next)) {
                break;
            }
            (void)xQueueReceive(s_hid_q, &next, 0);
        }
        dispatch(&acc);
    }
}

/* ---- public API --------------------------------------------------------- */

bool usb_hid_ready(void)
{
    /* tud_mounted() is TinyUSB's own authoritative "the host has enumerated and
     * configured us" state. An earlier shadow flag set from the mount event could
     * desync: if the target had already enumerated the device before this task
     * registered its event handler (a warm reboot with the cable still attached),
     * the flag stayed false while the device was plainly mounted - so input kept
     * working (the worker only checks tud_mounted()) but the status indicator and
     * the REST "no USB target" checks wrongly reported no target until a replug. */
    return tud_mounted();
}

bool usb_hid_target_suspended(void)
{
    return tud_suspended();
}

bool usb_hid_bus_alive(void)
{
    /*
     * Whether there is a live bus at all, which is a different question from
     * whether the target has enumerated us. A port with no power and a host
     * that has stopped listening look identical from the console - "USB is not
     * active" - and they want opposite things done about them: one is the
     * target's port, the other is a replug. TinyUSB tracks it as `connected`,
     * set when the device controller sees the bus and cleared on unplug.
     */
    return tud_connected();
}

uint8_t usb_hid_leds(void)
{
    return s_leds;
}

void usb_hid_set_led_callback(usb_hid_led_cb_t cb, void *user)
{
    s_led_cb_user = user;
    s_led_cb = cb;
}

/* When something was last sent to the target. Read by the jiggler, which stands
   aside while the operator is using the mouse - and recognises its own nudges by
   the timestamp they leave here. */
static volatile int64_t s_last_input_us;

int64_t usb_hid_last_input_us(void)
{
    return s_last_input_us;
}

static void enqueue(const q_msg_t *m)
{
    if (!s_hid_q) {
        return;
    }
    s_last_input_us = esp_timer_get_time();
    (void)xQueueSend(s_hid_q, m, 0);
}

static void (*volatile s_observer)(const usb_hid_obs_t *report);

void usb_hid_set_observer(void (*cb)(const usb_hid_obs_t *report))
{
    s_observer = cb;
}

static void observe(const usb_hid_obs_t *report)
{
    void (*const cb)(const usb_hid_obs_t *) = s_observer;
    if (cb) {
        cb(report);
    }
}

void usb_hid_mouse_abs(uint8_t buttons, uint16_t x, uint16_t y, int8_t wheel, int8_t pan)
{
    if (x > USB_HID_ABS_MAX) {
        x = USB_HID_ABS_MAX;
    }
    if (y > USB_HID_ABS_MAX) {
        y = USB_HID_ABS_MAX;
    }
    observe(&(usb_hid_obs_t){.type = USB_HID_OBS_MOUSE_ABS, .buttons = buttons, .x = x, .y = y});
    const q_msg_t m = {
        .type = Q_MOUSE_ABS,
        .u.abs = {.buttons = buttons, .x = x, .y = y, .wheel = wheel, .pan = pan},
    };
    enqueue(&m);
}

void usb_hid_vnc_mouse_abs(uint8_t buttons, uint16_t x, uint16_t y, int8_t wheel, int8_t pan)
{
    if (x > USB_HID_ABS_MAX) x = USB_HID_ABS_MAX;
    if (y > USB_HID_ABS_MAX) y = USB_HID_ABS_MAX;
    observe(&(usb_hid_obs_t){.type = USB_HID_OBS_MOUSE_ABS, .buttons = buttons, .x = x, .y = y});
    const q_msg_t m = {
        .type = Q_VNC_MOUSE_ABS,
        .u.abs = {.buttons = buttons, .x = x, .y = y, .wheel = wheel, .pan = pan},
    };
    enqueue(&m);
}

void usb_hid_mouse_rel(uint8_t buttons, int16_t dx, int16_t dy, int8_t wheel, int8_t pan)
{
    observe(&(usb_hid_obs_t){.type = USB_HID_OBS_MOUSE_REL, .buttons = buttons});
    const q_msg_t m = {
        .type = Q_MOUSE_REL,
        .u.rel = {.buttons = buttons, .dx = dx, .dy = dy, .wheel = wheel, .pan = pan},
    };
    enqueue(&m);
}

void usb_hid_mouse_nudge(int16_t dx, int16_t dy)
{
    const q_msg_t m = {
        .type = Q_MOUSE_REL,
        .solo = true,
        .u.rel = {.buttons = 0, .dx = dx, .dy = dy, .wheel = 0, .pan = 0},
    };
    enqueue(&m);
}

void usb_hid_keyboard(uint8_t modifier, const uint8_t keycode[HID_KBD_KEYS])
{
    if (!keycode) {
        return;
    }
    usb_hid_obs_t obs = {.type = USB_HID_OBS_KEYBOARD, .modifier = modifier};
    memcpy(obs.keys, keycode, sizeof(obs.keys));
    observe(&obs);
    q_msg_t m = {.type = Q_KEY};
    m.u.key.modifier = modifier;
    memcpy(m.u.key.keycode, keycode, sizeof(m.u.key.keycode));
    enqueue(&m);
}

void usb_hid_vnc_keyboard(uint8_t modifier, const uint8_t keycode[HID_KBD_KEYS])
{
    if (!keycode) return;
    usb_hid_obs_t obs = {.type = USB_HID_OBS_KEYBOARD, .modifier = modifier};
    memcpy(obs.keys, keycode, sizeof(obs.keys));
    observe(&obs);
    q_msg_t m = {.type = Q_VNC_KEY};
    m.u.key.modifier = modifier;
    memcpy(m.u.key.keycode, keycode, sizeof(m.u.key.keycode));
    enqueue(&m);
}

void usb_hid_vnc_release(void)
{
    if (!s_hid_q) return;
    const q_msg_t m = {.type = Q_VNC_RELEASE};
    if (xQueueSend(s_hid_q, &m, 0) != pdTRUE) {
        xQueueReset(s_hid_q);
        (void)xQueueSend(s_hid_q, &m, 0);
    }
}

void usb_hid_consumer(uint16_t usage)
{
    observe(&(usb_hid_obs_t){.type = USB_HID_OBS_CONSUMER, .usage = usage});
    const q_msg_t m = {.type = Q_CONSUMER, .u.consumer = usage};
    enqueue(&m);
}

static const struct {
    const char *name;
    uint16_t bit;
} k_pad_names[] = {
    {"y", USB_HID_PAD_Y},           {"b", USB_HID_PAD_B},           {"a", USB_HID_PAD_A},
    {"x", USB_HID_PAD_X},           {"l", USB_HID_PAD_L},           {"r", USB_HID_PAD_R},
    {"zl", USB_HID_PAD_ZL},         {"zr", USB_HID_PAD_ZR},         {"minus", USB_HID_PAD_MINUS},
    {"plus", USB_HID_PAD_PLUS},     {"lstick", USB_HID_PAD_LSTICK}, {"rstick", USB_HID_PAD_RSTICK},
    {"home", USB_HID_PAD_HOME},     {"capture", USB_HID_PAD_CAPTURE},
    /* Xbox and PlayStation words for the same places. The face buttons keep
     * the Switch letters only, so "a" never means two different buttons. */
    {"lb", USB_HID_PAD_L},          {"rb", USB_HID_PAD_R},          {"lt", USB_HID_PAD_ZL},
    {"rt", USB_HID_PAD_ZR},         {"l1", USB_HID_PAD_L},          {"r1", USB_HID_PAD_R},
    {"l2", USB_HID_PAD_ZL},         {"r2", USB_HID_PAD_ZR},         {"back", USB_HID_PAD_MINUS},
    {"view", USB_HID_PAD_MINUS},    {"start", USB_HID_PAD_PLUS},    {"menu", USB_HID_PAD_PLUS},
    {"guide", USB_HID_PAD_HOME},    {"ls", USB_HID_PAD_LSTICK},     {"rs", USB_HID_PAD_RSTICK},
    {"south", USB_HID_PAD_B},       {"east", USB_HID_PAD_A},        {"west", USB_HID_PAD_Y},
    {"north", USB_HID_PAD_X},
};

uint16_t usb_hid_pad_button(const char *name)
{
    for (size_t i = 0; name && i < sizeof(k_pad_names) / sizeof(k_pad_names[0]); i++) {
        if (strcasecmp(name, k_pad_names[i].name) == 0) {
            return k_pad_names[i].bit;
        }
    }
    return 0;
}

uint8_t usb_hid_pad_hat(const char *name)
{
    static const char *const dirs[] = {"up",   "up_right",  "right", "down_right",
                                       "down", "down_left", "left",  "up_left"};
    for (uint8_t i = 0; name && i < 8; i++) {
        if (strcasecmp(name, dirs[i]) == 0) {
            return i;
        }
    }
    return USB_HID_PAD_HAT_NONE;
}

bool usb_hid_pad_present(void)
{
    return s_pad != PAD_OFF;
}

const char *usb_hid_pad_kind(void)
{
    return s_pad == PAD_OFF            ? ""
           : s_pad_kind == PAD_XINPUT ? "xinput"
           : s_pad_kind == PAD_XID    ? "xbox"
                                      : "switch";
}

static void pad_enqueue(uint16_t buttons, uint8_t hat, uint8_t lx, uint8_t ly, uint8_t rx,
                        uint8_t ry, uint16_t hold_ms)
{
    if (s_pad == PAD_OFF) {
        return;
    }
    q_msg_t m = {.type = Q_PAD};
    m.u.pad.hold_ms = hold_ms > 2000 ? 2000 : hold_ms;
    m.u.pad.r = (pad_report_t){
        .buttons = buttons & 0x3fff,
        .hat = hat <= 7 ? hat : USB_HID_PAD_HAT_NONE,
        .lx = lx,
        .ly = ly,
        .rx = rx,
        .ry = ry,
    };
    enqueue(&m);
}

void usb_hid_pad(uint16_t buttons, uint8_t hat, uint8_t lx, uint8_t ly, uint8_t rx, uint8_t ry)
{
    pad_enqueue(buttons, hat, lx, ly, rx, ry, 0);
}

void usb_hid_pad_tap(uint16_t buttons, uint8_t hat, uint16_t hold_ms)
{
    pad_enqueue(buttons, hat, USB_HID_PAD_CENTER, USB_HID_PAD_CENTER, USB_HID_PAD_CENTER,
                USB_HID_PAD_CENTER, hold_ms ? hold_ms : 1);
}

void usb_hid_release_all(void)
{
    if (!s_hid_q) {
        return;
    }
    const q_msg_t m = {.type = Q_RELEASE_ALL};
    if (xQueueSend(s_hid_q, &m, 0) != pdTRUE) {
        /*
         * The queue is full and this must not be the message that gets dropped:
         * a key or button left held on the target (the exact thing release-all
         * exists to prevent, e.g. on a control-session drop) is far worse than
         * losing queued motion. Clear the backlog and enqueue the release.
         */
        xQueueReset(s_hid_q);
        (void)xQueueSend(s_hid_q, &m, 0);
    }
}

void usb_hid_release_console(void)
{
    if (!s_hid_q) return;
    const q_msg_t m = {.type = Q_RELEASE_CONSOLE};
    if (xQueueSend(s_hid_q, &m, 0) != pdTRUE) {
        xQueueReset(s_hid_q);
        (void)xQueueSend(s_hid_q, &m, 0);
    }
}

/* Printable ASCII only: SCSI names allow nothing else, and a host shows the
 * rest badly. Empty after that gives @p def. */
static void ascii_copy(char *dst, size_t cap, const char *src, const char *def)
{
    size_t n = 0;
    for (; *src && n + 1 < cap; src++) {
        if (*src >= 0x20 && *src <= 0x7e) {
            dst[n++] = *src;
        }
    }
    dst[n] = '\0';
    while (n > 0 && dst[n - 1] == ' ') {
        dst[--n] = '\0';
    }
    if (n == 0) {
        strlcpy(dst, def, cap);
    }
}

/* A USB ID as 4 hex digits, "0x" allowed. Empty, zero or junk: false. */
static bool parse_usb_id(const char *s, uint16_t *out)
{
    if (s[0] == '0' && (s[1] == 'x' || s[1] == 'X')) {
        s += 2;
    }
    char *end;
    const unsigned long v = strtoul(s, &end, 16);
    if (end == s || *end != '\0' || v == 0 || v > 0xFFFF) {
        if (*s) {
            ESP_LOGW(TAG, "USB ID '%s' is not 4 hex digits, keeping the default", s);
        }
        return false;
    }
    *out = (uint16_t)v;
    return true;
}

/*
 * The pointer mode changed: the port's one pointer turns into the other kind.
 * That is a new descriptor, so the target sees the device unplugged for a
 * moment and plugged back, as with USB screen sharing. The keyboard comes
 * back with it.
 */
static void on_setting(const char *key, void *user)
{
    (void)user;
    /* "*" is a reset to defaults, which restarts nothing by itself. */
    if (!key || (strcmp(key, "mouse_mode") != 0 && strcmp(key, "*") != 0) || s_kbd_only ||
        s_pad == PAD_ALONE) {
        return;
    }
    SemaphoreHandle_t mutex = atomic_load(&s_reconnect_mutex);
    if (!mutex) {
        return;
    }
    xSemaphoreTake(mutex, portMAX_DELAY);
    /* Read under the mutex: a save and a profile switch can both get here, and
     * the later one must not leave the older mode. */
    const bool rel = kvm_setting_int("mouse_mode") == 1;
    if (atomic_load(&s_rel_mode) == rel) {
        xSemaphoreGive(mutex);
        return;
    }
    if (s_usb_driver_installed && s_reconnect_timer) {
        reattach_locked(USB_REATTACH_LONG_MS); /* off the bus before the descriptor changes */
    }
    atomic_store(&s_rel_mode, rel);
    s_carry_x = s_carry_y = 0;
    const uint32_t ptr = KVM_USB_FN_BIT(KVM_USB_FN_POINTER) | KVM_USB_FN_BIT(KVM_USB_FN_REL_MOUSE);
    s_fns_on = (s_fns_on & ~ptr) |
               KVM_USB_FN_BIT(rel ? KVM_USB_FN_REL_MOUSE : KVM_USB_FN_POINTER);
    build_config_descriptor(s_fs_config_descriptor, true, s_kbd_only, s_pad, s_fns_on, true);
    build_config_descriptor(s_hs_config_descriptor, false, s_kbd_only, s_pad, s_fns_on, true);
#if CONFIG_KVM_ENABLE_USB_VIDEO
    build_config_descriptor(s_fs_config_without_video, true, s_kbd_only, s_pad, s_fns_on, false);
    build_config_descriptor(s_hs_config_without_video, false, s_kbd_only, s_pad, s_fns_on, false);
#endif
    xSemaphoreGive(mutex);
    ESP_LOGI(TAG, "pointer mode now %s: re-attaching with the %s mouse", rel ? "relative" : "absolute",
             rel ? "relative" : "absolute");
}

esp_err_t usb_hid_init(void)
{
    if (s_hid_q) {
        return ESP_OK;
    }

    ESP_RETURN_ON_ERROR(kvm_board_gpio_isr_service(), TAG, "gpio isr service");

    s_hid_q = xQueueCreate(HID_QUEUE_DEPTH, sizeof(q_msg_t));
    ESP_RETURN_ON_FALSE(s_hid_q, ESP_ERR_NO_MEM, TAG, "queue");

    /*
     * Decide which optional USB functions to expose before the descriptor is
     * built. Mass storage is off unless the operator turned it on, so the device
     * is a plain keyboard and mouse by default and only claims the extra
     * endpoints when virtual media is actually wanted.
     */
    /* off, switch, switch_alone, xinput, xinput_alone, xbox (always alone) */
    const int32_t pad_setting = kvm_setting_int("usb_pad");
    s_pad = pad_setting == 1 || pad_setting == 3                       ? PAD_ADDED
            : pad_setting == 2 || pad_setting == 4 || pad_setting == 5 ? PAD_ALONE
                                                                       : PAD_OFF;
    s_pad_kind = pad_setting == 5 ? PAD_XID : pad_setting >= 3 ? PAD_XINPUT : PAD_HORI;
    s_kbd_only = s_pad != PAD_ALONE && kvm_setting_bool("usb_legacy");
    if (s_kbd_only) {
        s_pad = PAD_OFF; /* an old BIOS gets the keyboard and nothing else */
    }
    if (s_pad == PAD_ALONE) {
        s_inst[FN_KBD] = s_inst[FN_PTR] = -1;
        s_inst[FN_PAD] = 0;
    } else if (s_kbd_only) {
        s_inst[FN_PTR] = s_inst[FN_PAD] = -1;
    } else if (s_pad == PAD_ADDED) {
        s_inst[FN_PAD] = ITF_PAD_ADDED;
    }
    if (s_pad_kind != PAD_HORI) {
        /* Not a HID instance: its own class driver (xinput.c). */
        s_inst[FN_PAD] = -1;
    }
    xinput_enable(s_pad != PAD_OFF && s_pad_kind != PAD_HORI, s_pad_kind == PAD_XID);
    atomic_store(&s_rel_mode, !s_kbd_only && s_pad != PAD_ALONE && kvm_setting_int("mouse_mode") == 1);
    xinput_set_done_cb(xinput_done);
    /* usb_serial: 0 off, 1 the serial console, 2 ESP-KVM Tools. */
    const int32_t serial_mode = kvm_setting_int("usb_serial");
    /*
     * The settings refuse a set that does not fit the port, but a stored one
     * can still be over: an older firmware allowed it, or a profile brought
     * it. Then the lowest on usb_budget_trim's list step aside, and the
     * keyboard and mice always stay.
     */
    uint32_t dropped;
    uint32_t fns = kvm_usb_budget_trim(
        kvm_usb_fns_from_settings(kvm_setting_bool("usb_legacy"), (int)pad_setting,
                                  kvm_setting_bool("msc_enable"), serial_mode,
                                  CFG_TUD_AUDIO && kvm_setting_bool("aud_usb"),
                                  USB_VIDEO_BUILT,
                                  /* Never with the login off, however it was
                                   * set: the target would get the console. */
                                  CFG_TUD_NCM && kvm_setting_bool("usb_net") &&
                                      kvm_setting_bool("sec_auth"),
                                  atomic_load(&s_rel_mode)),
        true, &dropped);
    s_fns_on = fns;
    s_fns_left_out = dropped;
    const bool with_msc = fns & KVM_USB_FN_BIT(KVM_USB_FN_MSC);
    s_msc_present = with_msc;
    const bool with_cdc = fns & KVM_USB_FN_BIT(KVM_USB_FN_SERIAL);
    s_cdc_present = with_cdc;
    for (int f = 0; f < KVM_USB_FN_COUNT; f++) {
        if ((dropped & KVM_USB_FN_BIT(f)) && f != KVM_USB_FN_VIDEO) {
            ESP_LOGW(TAG, "%s left out: the USB port has no room for it next to the rest",
                     kvm_usb_fn_name((kvm_usb_fn_t)f));
        }
    }
    if (dropped & KVM_USB_FN_BIT(KVM_USB_FN_PAD)) {
        s_pad = PAD_OFF;
        s_inst[FN_PAD] = -1;
        xinput_enable(false, false);
    }
    /* The names the target lists. ESP-KVM Tools finds its port by the USB
     * IDs, not by these. */
    s_usb_name = kvm_setting_int("usb_name");
    static char cust_mfr[33], cust_product[33], cust_serial[33];
    if (s_usb_name == USB_NAME_CUSTOM) {
        ascii_copy(cust_mfr, sizeof(cust_mfr), kvm_setting_str("usb_mfr"), "ESP-KVM");
        ascii_copy(cust_product, sizeof(cust_product), kvm_setting_str("usb_product"), "ESP-KVM");
        ascii_copy(cust_serial, sizeof(cust_serial), kvm_setting_str("usb_sn"), "");
        snprintf(s_msc_cust_vendor, sizeof(s_msc_cust_vendor), "%-8.8s", cust_mfr);
        snprintf(s_msc_cust_product, sizeof(s_msc_cust_product), "%-16.16s", cust_product);
        s_string_descriptor[1] = cust_mfr;
        s_string_descriptor[2] = cust_product;
    } else if (s_usb_name == USB_NAME_PLAIN) {
        s_string_descriptor[1] = "Generic";
        s_string_descriptor[2] = "USB Device";
    }
    if (s_usb_name != USB_NAME_ESPKVM) {
        s_string_descriptor[STR_CDC] = "USB Serial";
        s_string_descriptor[STR_AUDIO] = "USB Speaker";
    } else if (serial_mode == 2) {
        s_string_descriptor[STR_CDC] = "ESP-KVM Tools";
    }
    /* A serial number of its own, from the MAC: with "0" on every device, two
     * of them on one computer looked like one device to Windows. */
    static char usb_serial[13];
    uint8_t mac[6];
    if (cust_serial[0]) {
        s_string_descriptor[3] = cust_serial;
    } else if (esp_efuse_mac_get_default(mac) == ESP_OK) {
        snprintf(usb_serial, sizeof(usb_serial), "%02X%02X%02X%02X%02X%02X", mac[0], mac[1], mac[2],
                 mac[3], mac[4], mac[5]);
        s_string_descriptor[3] = usb_serial;
    }
    /* The speaker: not on the old-BIOS keyboard or a pad alone, which must
     * look like the real thing. */
    const bool with_audio = fns & KVM_USB_FN_BIT(KVM_USB_FN_SPEAKER);
    bool with_net = fns & KVM_USB_FN_BIT(KVM_USB_FN_NET);
    if (with_net) {
        const esp_err_t err = usb_net_init();
        if (err == ESP_OK) {
            s_string_descriptor[STR_MAC] = usb_net_host_mac();
        } else {
            /* Without the interface behind it the function would be a dead
             * network card on the target. */
            ESP_LOGE(TAG, "USB network left out: %s", esp_err_to_name(err));
            fns &= ~KVM_USB_FN_BIT(KVM_USB_FN_NET);
            s_fns_on = fns;
            with_net = false;
        }
    }
#if CONFIG_KVM_ENABLE_USB_VIDEO
    const bool with_video = fns & KVM_USB_FN_BIT(KVM_USB_FN_VIDEO);
    if (s_kbd_only || s_pad == PAD_ALONE) {
        kvm_cap_report(KVM_CAP_USB_VIDEO, false,
                       "USB screen sharing does not work with the old BIOS keyboard or a pad-only gamepad.");
    } else if (!with_video) {
        kvm_cap_report(KVM_CAP_USB_VIDEO, false,
                       "No USB endpoint is left for USB screen sharing. Turn off the gamepad, "
                       "the serial port or virtual media.");
    }
#endif
    build_config_descriptor(s_fs_config_descriptor, true, s_kbd_only, s_pad, fns, true);
    build_config_descriptor(s_hs_config_descriptor, false, s_kbd_only, s_pad, fns, true);
#if CONFIG_KVM_ENABLE_USB_VIDEO
    build_config_descriptor(s_fs_config_without_video, true, s_kbd_only, s_pad, fns, false);
    build_config_descriptor(s_hs_config_without_video, false, s_kbd_only, s_pad, fns, false);
#endif
    if (s_kbd_only) {
        ESP_LOGI(TAG, "USB functions: old BIOS mode - keyboard only, full speed");
    } else if (s_pad == PAD_ALONE) {
        ESP_LOGI(TAG, "USB functions: %s gamepad only, full speed",
                 s_pad_kind == PAD_XINPUT ? "XInput" : s_pad_kind == PAD_XID ? "original Xbox" : "HORI");
    } else {
        ESP_LOGI(TAG, "USB functions: HID%s%s%s%s%s",
                 s_pad != PAD_ADDED ? "" : s_pad_kind == PAD_XINPUT ? " + XInput gamepad" : " + HORI gamepad",
                 with_msc ? " + mass storage" : "", with_cdc ? " + serial port" : "",
                 with_audio ? " + speaker" : "", with_net ? " + network" : "");
    }

    tinyusb_config_t tusb_cfg = TINYUSB_DEFAULT_CONFIG(tinyusb_on_event);
    s_rhport = (uint8_t)tusb_cfg.port;
    if (with_cdc || with_audio || with_net) {
        /* All three come as an interface association. */
        s_kvm_device_desc.bDeviceClass = TUSB_CLASS_MISC;
        s_kvm_device_desc.bDeviceSubClass = MISC_SUBCLASS_COMMON;
        s_kvm_device_desc.bDeviceProtocol = MISC_PROTOCOL_IAD;
        s_kvm_device_desc.idProduct = (with_cdc ? KVM_USB_PID_CDC : KVM_USB_PID) |
                                      (with_audio ? KVM_USB_PID_AUDIO_BIT : 0) |
                                      (with_net ? KVM_USB_PID_NET_BIT : 0);
    }
    if (s_usb_name == USB_NAME_CUSTOM) {
        /* The operator's own IDs, the same for every set of interfaces. */
        uint16_t id;
        if (parse_usb_id(kvm_setting_str("usb_vid"), &id)) {
            s_kvm_device_desc.idVendor = id;
        }
        if (parse_usb_id(kvm_setting_str("usb_pid"), &id)) {
            s_kvm_device_desc.idProduct = id;
        }
    }
    tusb_cfg.descriptor.device = &s_kvm_device_desc;
    static tusb_desc_device_t xinput_dev, hori_dev;
    if (s_pad != PAD_OFF && s_pad_kind == PAD_HORI) {
        hori_dev = k_pad_device_desc;
        tusb_cfg.descriptor.device = &hori_dev;
        s_string_descriptor[1] = "HORI CO.,LTD.";
        s_string_descriptor[2] = "POKKEN CONTROLLER";
        s_string_descriptor[3] = "0"; /* the pad as it always was */
    } else if (s_pad != PAD_OFF && s_pad_kind == PAD_XID) {
        /* No strings: the real pad has none, and the console never asks. */
        tusb_cfg.descriptor.device = &xid_device_desc;
    } else if (s_pad != PAD_OFF) {
        /* Beside the keyboard the device has to say "see the interfaces". */
        xinput_dev = xinput_device_desc;
        if (s_pad == PAD_ADDED) {
            xinput_dev.bDeviceClass = 0;
            xinput_dev.bDeviceSubClass = 0;
            xinput_dev.bDeviceProtocol = 0;
        }
        tusb_cfg.descriptor.device = &xinput_dev;
        s_string_descriptor[1] = "\xc2\xa9Microsoft Corporation";
        s_string_descriptor[2] = "Controller";
        s_string_descriptor[3] = "0";
    }
    if (s_pad == PAD_ADDED && (with_cdc || with_audio || with_net)) {
        /* The pad's IDs, but the serial port, the speaker and the network
         * still come as an interface association, which the device class has
         * to announce. */
        tusb_desc_device_t *d = s_pad_kind == PAD_HORI ? &hori_dev : &xinput_dev;
        d->bDeviceClass = TUSB_CLASS_MISC;
        d->bDeviceSubClass = MISC_SUBCLASS_COMMON;
        d->bDeviceProtocol = MISC_PROTOCOL_IAD;
    }
    tusb_cfg.descriptor.full_speed_config = s_fs_config_descriptor;
    tusb_cfg.descriptor.string = s_string_descriptor;
    tusb_cfg.descriptor.string_count = sizeof(s_string_descriptor) / sizeof(s_string_descriptor[0]);
#if (TUD_OPT_HIGH_SPEED)
    tusb_cfg.descriptor.high_speed_config = s_hs_config_descriptor;
#endif

    /* TinyUSB can attach before the reconnect timers exist. Serialize driver
     * installation with restart so a live port can always be detached. */
    SemaphoreHandle_t reconnect_mutex = xSemaphoreCreateMutexStatic(&s_reconnect_mutex_storage);
    atomic_store(&s_reconnect_mutex, reconnect_mutex);
    xSemaphoreTake(reconnect_mutex, portMAX_DELAY);
    esp_err_t usb_err = atomic_load(&s_preparing_restart)
        ? ESP_ERR_INVALID_STATE : tinyusb_driver_install(&tusb_cfg);
    s_usb_driver_installed = usb_err == ESP_OK;
    xSemaphoreGive(reconnect_mutex);
    kvm_cap_report(KVM_CAP_HID, usb_err == ESP_OK, "USB device stack failed to start (%s)",
                   esp_err_to_name(usb_err));
#if CONFIG_KVM_ENABLE_USB_VIDEO
    if (usb_err != ESP_OK) {
        kvm_cap_report(KVM_CAP_USB_VIDEO, false, "USB device stack failed to start (%s)", esp_err_to_name(usb_err));
    }
#endif
    ESP_RETURN_ON_ERROR(usb_err, TAG, "tinyusb_driver_install");
    if (with_cdc) {
        const tinyusb_config_cdcacm_t acm = {
            .cdc_port = TINYUSB_CDC_ACM_0,
            .callback_rx = cdc_rx_cb,
            .callback_line_state_changed = cdc_line_cb,
        };
        if (tinyusb_cdcacm_init(&acm) != ESP_OK) {
            ESP_LOGE(TAG, "serial port: CDC init failed");
            s_cdc_present = false;
        }
    }

    /*
     * Come back as a NEW device, not the one the target thinks it still has.
     *
     * A restart - an OTA above all - resets this side while the target's VBUS
     * never drops, and this OTG port does not always give the host a clean
     * detach (the same gap the probe trace works around in kvm_usb_host_probe).
     * The host then keeps the address and configuration it handed out before the
     * restart while this side has forgotten both, so every report goes into
     * nothing and the operator finds the keyboard dead until the cable is pulled
     * by hand. Holding D+ low long enough to read as a detach and then attaching
     * again puts the host through a fresh enumeration, which is all a replug
     * ever did. Same trick as usb_hid_msc_set_type, for the same reason.
     */
    xSemaphoreTake(reconnect_mutex, portMAX_DELAY);
    if (atomic_load(&s_preparing_restart)) {
        xSemaphoreGive(reconnect_mutex);
        return ESP_ERR_INVALID_STATE;
    }
    const esp_timer_create_args_t reconn_args = {.callback = reconnect_cb, .name = "usb_reconn"};
    (void)esp_timer_create(&reconn_args, &s_reconnect_timer);
    const esp_timer_create_args_t watch_args = {.callback = watchdog_cb, .name = "usb_watch"};
    (void)esp_timer_create(&watch_args, &s_watchdog_timer);
    xSemaphoreGive(reconnect_mutex);
    (void)kvm_settings_subscribe(on_setting, NULL);
#if CONFIG_KVM_ENABLE_USB_VIDEO
    if (!s_kbd_only && s_pad != PAD_ALONE && with_video) {
        if (s_reconnect_timer) {
            usb_video_init(s_fs_config_without_video[4], usb_video_visibility);
        } else {
            kvm_cap_report(KVM_CAP_USB_VIDEO, false, "USB reattach timer unavailable");
        }
    }
#endif
    tud_disconnect();
#if (TUD_OPT_HIGH_SPEED)
    if (s_kbd_only || s_pad == PAD_ALONE) {
        /* Full speed (USB 1.1) on the high-speed port. TinyUSB always asks this
         * PHY for high speed, so set the controller's device speed ourselves
         * while detached; nothing rewrites it later. 1 = full speed on a HS PHY.
         * The pad alone runs at full speed because the real one does. */
        USB_DWC_HS.dcfg_reg.devspd = 1;
    }
#endif
    vTaskDelay(pdMS_TO_TICKS(USB_REATTACH_MS));
    if (finish_initial_reattach()) {
        ESP_LOGI(TAG, "re-attached to the target so it enumerates this boot");
    }

    /* And keep an eye on whether that took. */
    watchdog_arm();

    /* Above stream/httpd work so HID reports are not delayed by MJPEG or WS parsing. */
    BaseType_t ok = xTaskCreate(hid_worker, "usb_hid", HID_WORKER_STACK, NULL, HID_WORKER_PRIO, &s_hid_task);
    ESP_RETURN_ON_FALSE(ok == pdPASS, ESP_ERR_NO_MEM, TAG, "task");

    return ESP_OK;
}
