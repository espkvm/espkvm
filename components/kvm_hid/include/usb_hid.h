/*
 * SPDX-FileCopyrightText: 2026 Evgenij Spitsyn and ESP-KVM contributors
 * SPDX-License-Identifier: Apache-2.0
 *
 * USB HID device presented to the target machine.
 *
 * Two interfaces:
 *   0  keyboard, boot protocol compatible, no report IDs - firmware setup
 *      screens and legacy BIOSes only understand this shape
 *   1  pointer, report IDs for absolute, relative and consumer control
 *   2  relative mouse
 *   3  gamepad, when the usb_pad setting adds one (or it is the only one)
 *
 * The absolute pointer is what makes a KVM usable: it puts the target's cursor
 * exactly where the operator clicked, regardless of the pointer acceleration
 * and speed settings on the target. Relative motion stays available for
 * software that captures the pointer, such as games and 3D viewers.
 */
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

/** Full-scale value for absolute coordinates, independent of capture resolution. */
#define USB_HID_ABS_MAX 32767

/** Keyboard LED bits as reported by the target. */
enum {
    USB_HID_LED_NUM_LOCK = 1u << 0,
    USB_HID_LED_CAPS_LOCK = 1u << 1,
    USB_HID_LED_SCROLL_LOCK = 1u << 2,
    USB_HID_LED_COMPOSE = 1u << 3,
    USB_HID_LED_KANA = 1u << 4,
};

/**
 * Gamepad buttons, as the HORI Pokken pad numbers them (Switch names). The face
 * buttons are positions: B is the bottom one, which an Xbox pad calls A.
 */
enum {
    USB_HID_PAD_Y = 1u << 0,
    USB_HID_PAD_B = 1u << 1,
    USB_HID_PAD_A = 1u << 2,
    USB_HID_PAD_X = 1u << 3,
    USB_HID_PAD_L = 1u << 4,
    USB_HID_PAD_R = 1u << 5,
    USB_HID_PAD_ZL = 1u << 6,
    USB_HID_PAD_ZR = 1u << 7,
    USB_HID_PAD_MINUS = 1u << 8,
    USB_HID_PAD_PLUS = 1u << 9,
    USB_HID_PAD_LSTICK = 1u << 10,
    USB_HID_PAD_RSTICK = 1u << 11,
    USB_HID_PAD_HOME = 1u << 12,
    USB_HID_PAD_CAPTURE = 1u << 13,
};

/** Hat directions: 0 up, then clockwise in steps of 45 degrees to 7; 8 is none. */
#define USB_HID_PAD_HAT_NONE 8
/** Stick centre; 0 is left / up, 255 right / down. */
#define USB_HID_PAD_CENTER 128

/** Start TinyUSB and the background report task. */
esp_err_t usb_hid_init(void);

/** The target has enumerated and configured the device. */
bool usb_hid_ready(void);

/** The target has suspended the bus: it is asleep, or has parked the port. */
bool usb_hid_target_suspended(void);

/**
 * There is a live USB bus on the target's side.
 *
 * True while the device controller sees the target's port, whether or not the
 * target has got as far as enumerating us. False means the port is unpowered or
 * the cable is out - which no amount of re-plugging from this end will fix.
 */
bool usb_hid_bus_alive(void);

/** What @ref usb_hid_power_on found and did. */
typedef enum {
    USB_HID_POWER_AWAKE,     /**< the target was running, nothing sent */
    USB_HID_POWER_WOKE,      /**< wake signal sent and the bus came back */
    USB_HID_POWER_NO_ANSWER, /**< wake signal sent, the target did not answer in 3 s */
} usb_hid_power_t;

/**
 * Turn the target on over USB, the way a keyboard key does on a board whose
 * BIOS allows it. Sends the USB wake signal even when the target did not ask
 * for it, which is what a machine that is fully off and set to power on from
 * the keyboard listens for. Blocks up to 3 s waiting for the bus to come back.
 */
usb_hid_power_t usb_hid_power_on(void);

/**
 * Absolute pointer position in 0..@ref USB_HID_ABS_MAX, origin top-left.
 * @param wheel vertical scroll clicks, @param pan horizontal scroll clicks.
 */
void usb_hid_mouse_abs(uint8_t buttons, uint16_t x, uint16_t y, int8_t wheel, int8_t pan);

/** True when the target has the relative mouse (setting mouse_mode): an
    absolute position then reaches it as a move, which its pointer speed-up
    scales, so it does not land where it was aimed. */
bool usb_hid_pointer_relative(void);

/** Relative motion in mickeys, for pointer-lock and captured-cursor software. */
void usb_hid_mouse_rel(uint8_t buttons, int16_t dx, int16_t dy, int8_t wheel, int8_t pan);

/**
 * One relative move that must reach the target as its own report.
 *
 * Queued motion is coalesced, which is right for a hand on a mouse and wrong
 * for a nudge there and back: the two halves add up to nothing and the target
 * gets a report with no movement in it, which is no activity at all. This one
 * refuses to be folded into its neighbours.
 */
void usb_hid_mouse_nudge(int16_t dx, int16_t dy);

/**
 * When something was last sent to the target, on the esp_timer clock.
 *
 * The jiggler uses it to keep out of the way: a nudge while the operator is
 * moving the mouse would fight them. Its own nudges land here too, so it
 * remembers the value it left and treats a later one as somebody real.
 */
int64_t usb_hid_last_input_us(void);

/**
 * Start the mouse jiggler, if `jiggle_s` asks for one.
 *
 * A nudge of one pixel and straight back, so the target counts it as activity
 * and nothing on screen moves. Runs on the device rather than in the console
 * because the point of it is a machine left alone - a browser tab that is closed
 * would take a console-side jiggler with it.
 */
void usb_hid_jiggler_start(void);

/** How many nudges it has sent since boot - what makes it testable. */
uint32_t usb_hid_jiggler_nudges(void);

/** Boot keyboard report: modifier bitmap plus up to six key usages. */
void usb_hid_keyboard(uint8_t modifier, const uint8_t keycode[6]);
/** VNC keyboard state, merged with the console and released independently. */
void usb_hid_vnc_keyboard(uint8_t modifier, const uint8_t keycode[6]);
/** VNC pointer state, merged with console buttons and released independently. */
void usb_hid_vnc_mouse_abs(uint8_t buttons, uint16_t x, uint16_t y, int8_t wheel, int8_t pan);
/** Clear VNC keys and buttons without moving the pointer. */
void usb_hid_vnc_release(void);

/** Consumer control usage (volume, media, power). 0 releases. */
void usb_hid_consumer(uint16_t usage);

/** One report on its way to the target, as a recording's subtitles see it. */
typedef enum {
    USB_HID_OBS_KEYBOARD,
    USB_HID_OBS_MOUSE_ABS, /**< x, y are 0..USB_HID_ABS_MAX */
    USB_HID_OBS_MOUSE_REL,
    USB_HID_OBS_CONSUMER,
} usb_hid_obs_type_t;

typedef struct {
    usb_hid_obs_type_t type;
    uint8_t modifier;
    uint8_t keys[6];
    uint8_t buttons;
    uint16_t x, y;
    uint16_t usage;
} usb_hid_obs_t;

/**
 * Be told about every keyboard, mouse and media-key report the device sends,
 * whoever sent it - the console, the REST API, a runbook. Called on the
 * sender's task, so it must only copy the report and return. NULL to stop.
 */
void usb_hid_set_observer(void (*cb)(const usb_hid_obs_t *report));

/**
 * Release every key and button.
 * Called when the browser tab loses focus or the socket drops, so a held key
 * cannot be left stuck on the target with no way to clear it.
 */
void usb_hid_release_all(void);
/** Release console-owned input while preserving an independent VNC key state. */
void usb_hid_release_console(void);

/** Is a gamepad part of the USB device (the usb_pad setting, from boot)? */
bool usb_hid_pad_present(void);

/**
 * The USB functions in the descriptor since boot (usb_budget.h bits), and the
 * ones the settings asked for that did not fit and were left out.
 */
void usb_hid_functions(uint32_t *on, uint32_t *left_out);

/*
 * The serial port on the target's USB cable (usb_serial), present when it was
 * on at boot, for the serial console or ESP-KVM Tools. Bytes from the target go to the
 * callback, from TinyUSB's task. A write returns how much went into the port.
 */
bool usb_hid_serial_present(void);
void usb_hid_serial_set_rx(void (*cb)(const uint8_t *data, size_t len));
/** DTR from the target: true while a program there has the port open. */
void usb_hid_serial_set_line_state(void (*cb)(bool dtr));
size_t usb_hid_serial_write(const void *data, size_t len);

/** Which one: "switch" (HORI pad), "xinput" (Xbox 360 pad), "" for none. */
const char *usb_hid_pad_kind(void);

/** Set the whole gamepad state: buttons (USB_HID_PAD_*), hat, sticks. */
void usb_hid_pad(uint16_t buttons, uint8_t hat, uint8_t lx, uint8_t ly, uint8_t rx, uint8_t ry);

/** Press buttons and/or a hat direction, hold for @p hold_ms (max 2000), let go. */
void usb_hid_pad_tap(uint16_t buttons, uint8_t hat, uint16_t hold_ms);

/** Button bit for a name ("a", "zl", "home", or Xbox words "lb", "start" ...), 0 if unknown. */
uint16_t usb_hid_pad_button(const char *name);

/** Hat value for a direction name ("up", "down_left", ...), USB_HID_PAD_HAT_NONE if unknown. */
uint8_t usb_hid_pad_hat(const char *name);

/** Last LED state reported by the target; see USB_HID_LED_*. */
uint8_t usb_hid_leds(void);

/** Invoked from the USB task whenever the target updates the keyboard LEDs. */
typedef void (*usb_hid_led_cb_t)(uint8_t leds, void *user);
void usb_hid_set_led_callback(usb_hid_led_cb_t cb, void *user);

/**
 * The current host's USB enumeration trace, as a compact string ("D" device,
 * "Cx" configuration, "Sxx" string index in hex) in request order. Used to
 * fingerprint the target OS. Writes into @p out, returns its length.
 */
size_t usb_hid_probe_trace(char *out, size_t len);

/**
 * The target OS inferred from how it enumerated us: "windows", "macos",
 * "linux", "android", or "unknown" before enough of an enumeration has been
 * seen. A best-effort fingerprint; the console lets the operator override it.
 */
const char *usb_hid_target_os(void);

/**
 * Choose the device type the virtual-media drive presents: a CD-ROM (for .iso
 * images) or a removable disk. If the drive is already enumerated and the type
 * changes, the device re-attaches so the host reads the new type. A no-op when
 * virtual media was not enabled at boot (no drive to re-type).
 */
void usb_hid_msc_set_type(bool cdrom);

/**
 * Come back to the target as a new device: drop off the bus for ~100 ms and
 * attach again, which is what pulling the cable and putting it back does. The
 * host forgets the address and configuration it handed out and enumerates from
 * scratch. Use it when the target has stopped taking input - after a restart or
 * an OTA above all, where this side forgets the bus but the target does not.
 * Returns at once; the device is back a fraction of a second later.
 */
void usb_hid_reattach(void);

/** Fills in the target's screen size in pixels, 0 when there is no picture. */
typedef void (*usb_hid_screen_fn_t)(uint16_t *w, uint16_t *h);

/**
 * Where the screen size comes from. The port has one pointer, absolute or
 * relative by the pointer mode, and the other kind of motion is turned into it
 * by this size; without it 1920x1080 is assumed.
 */
void usb_hid_set_screen_fn(usb_hid_screen_fn_t fn);

/**
 * Before a deliberate restart: off the bus for a second, so the target sees the
 * device removed rather than gone while configured. Blocks for that second;
 * called from the restart path (capture.c wraps esp_restart).
 */
void usb_hid_prepare_restart(void);

#ifdef __cplusplus
}
#endif
