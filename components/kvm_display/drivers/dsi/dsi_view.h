/*
 * SPDX-FileCopyrightText: 2026 Evgenij Spitsyn and ESP-KVM contributors
 * SPDX-License-Identifier: Apache-2.0
 *
 * The large status screen as a drawing: everything it shows comes in one
 * struct, and it draws into a plain RGB565 buffer. No panel, no touch, no
 * other component here, so the same code draws on the device and in a
 * preview on a computer.
 */
#pragma once

#include <stdbool.h>
#include <stdint.h>

#include "esp_err.h"
#include "kvm_display_driver.h"

#define DSI_W 1024
#define DSI_H 600

/* The small copy of the target's screen on the status sheet, and the largest
   one, on the picture tab. */
#define DSI_THUMB_W 520
#define DSI_THUMB_H 292
#define DSI_PIC_W DSI_W
#define DSI_PIC_H (DSI_H - 52) /* the bar with the tabs under it */

enum { DSI_TAB_STATUS, DSI_TAB_PICTURE, DSI_TAB_QR, DSI_TAB_DEVICE, DSI_TAB_COUNT };
/* Opened from the microSD card on the status tab, not in the tab bar: the
   images on the card for the target's USB drive. */
#define DSI_TAB_MEDIA DSI_TAB_COUNT
#define DSI_MEDIA_MAX 48  /* entries kept: Eject, the rescue image, files */
#define DSI_MEDIA_PAGE 8  /* rows on one page */

typedef struct {
    char name[64];    /* an msc_image value: a file, "@rescue", "" for Eject */
    uint32_t mb;
    bool cdrom;
} dsi_media_t;

/* The on-screen keyboard, under the picture while it is open. */
#define DSI_KB_H 244

/* Zoom on the picture tab, in sixteenths: 1x to 4x. */
#define DSI_ZOOM_ONE 16
#define DSI_ZOOM_MAX 64

/* What a touch can land on. */
enum {
    DSI_HIT_NONE,
    DSI_HIT_TAB0, /* + tab */
    DSI_HIT_POWER = DSI_HIT_TAB0 + DSI_TAB_COUNT,
    DSI_HIT_RESET,
    DSI_HIT_WOL,
    DSI_HIT_PORT0, /* + port */
    DSI_HIT_PICTURE = DSI_HIT_PORT0 + 8,
    DSI_HIT_SD,      /* Screenshot, to the card */
    DSI_HIT_REC,     /* the record button under the small picture: start or stop */
    DSI_HIT_BRIGHT,  /* the brightness slider */
    DSI_HIT_NIGHT,
    DSI_HIT_LOCK,
    DSI_HIT_INSTALL,
    DSI_HIT_THUMB,   /* Pause on the status tab, or the small picture itself */
    DSI_HIT_KEY0,               /* + a key in the strip under the picture */
    DSI_HIT_KB0 = DSI_HIT_KEY0 + 16, /* + a key of the on-screen keyboard */
    DSI_HIT_MEDIA0 = DSI_HIT_KB0 + 80, /* + a row on the media page */
    DSI_HIT_MEDIA_MORE = DSI_HIT_MEDIA0 + DSI_MEDIA_PAGE,
    DSI_HIT_SDCARD, /* the microSD card on the status tab: the media page */
    DSI_HIT_ALERT,  /* the alert in the header: closes it */
    DSI_HIT_END,
};
#define DSI_MAX_PORTS 4

/* What a key on the screen does. */
enum {
    DSI_KEY_PRESS, /* sends code with mod, and the latched modifiers */
    DSI_KEY_MOD,   /* latches mod for the next key */
    DSI_KEY_FN,    /* the top row turns into Esc and F1-F12, and back */
    DSI_KEY_KBD,   /* opens or closes the keyboard */
    DSI_KEY_PAUSE, /* holds the picture still, and lets it go */
    DSI_KEY_SAFE,  /* a key that can do harm (Ctrl+Alt+Del): sent on a second tap */
};
typedef struct {
    uint8_t kind, code, mod;
} dsi_key_t;

typedef struct {
    int16_t x, y, w, h;
} dsi_box_t;

typedef struct {
    const kvm_display_status_t *st;
    int tab;
    int pressed;  /* DSI_HIT_* under the finger, drawn pressed */
    int armed;    /* DSI_HIT_POWER or _RESET waiting for the second tap */
    char clock[8]; /* "14:32", or "" while the time is not known */

    bool atx;     /* the power and reset outputs are set up */
    bool atx_led; /* and the power LED is read */
    bool atx_on;
    bool wol;     /* a Wake-on-LAN address is set */
    bool sw;      /* a KVM switch is set up */
    int sw_ports;
    int sw_port;  /* 0-based, -1 unknown */
    bool sw_busy;
    int eth_mbps;
    bool sd;
    uint64_t sd_total, sd_free;
    bool rec;
    uint32_t rec_s;
    bool rec_event;
    bool dashcam;
    bool ts_enabled;
    char ts_name[48];
    bool usb_ready;
    bool pointer_rel; /* the target has the relative mouse: the picture is a touchpad */

    /* The picture tab. */
    bool kbd;        /* the keyboard is open */
    bool kb_fn;      /* its top row is Esc and F1-F12 */
    uint8_t kb_mods; /* modifiers latched for the next key */
    bool caps;       /* the target's Caps Lock light is on */
    int zoom;        /* DSI_ZOOM_ONE.. */
    bool locked;     /* the touch screen waits for a held finger (disp_lock) */
    bool paused;     /* the picture is held still */
    bool alert;      /* st->alert_* is shown: there is one, and it was not closed */

    /* The device tab. */
    int bright;      /* the slider, 5-100 */
    int bright_now;  /* what the backlight is at, the night's while it is night */
    int night, night_from, night_to;
    bool lock_on;

    /* The media page. */
    const dsi_media_t *media;
    int media_n, media_page;
    bool media_on;     /* virtual media is switched on */
    char media_in[64]; /* what the drive holds now, as msc_image says */

    /* The picture: pic_w x pic_h at a stride of pic_stride pixels, or pic_w 0
       for none yet. A negative stride is a picture read back from a turned
       frame buffer (dsi_at): its rows and pixels both run backwards.
       pic_age_s is how old it is. */
    const uint16_t *pic;
    int pic_w, pic_h, pic_stride;
    int pic_age_s;
    esp_err_t pic_err;
} dsi_view_t;

/* Draw the whole screen into @p fb (DSI_W x DSI_H). @p pic_box gets where the
   picture went, or all 0 for none: the touch maps back through it on the
   picture tab. */
void dsi_draw(uint16_t *fb, const dsi_view_t *v, dsi_box_t *pic_box);

/* Only the picture, @p at->w x @p at->h from @p px at a stride of @p stride,
   into a frame that already has the rest. */
void dsi_blit(uint16_t *fb, const dsi_box_t *at, const uint16_t *px, int stride);

/* Upside down: every drawing goes in turned through 180 degrees. Set it
   before drawing, and draw whole frames after a change. */
void dsi_set_turned(bool turned);

/* Where pixel (@p x, @p y) of a drawn frame sits in @p fb, and the stride to
   read the rows from there, for dsi_blit or pic. */
const uint16_t *dsi_at(const uint16_t *fb, int x, int y, int *stride);

/* The screen @p v shows: -1 a notice, -2 the setup hotspot, else its tab. */
int dsi_screen(const dsi_view_t *v);

/* What is at @p x,@p y on the screen @p v drew. */
int dsi_hit(const dsi_view_t *v, const dsi_box_t *pic_box, int x, int y);

/* What the key @p hit does on the screen @p v; false for no key. */
bool dsi_key(const dsi_view_t *v, int hit, dsi_key_t *out);

/* The entry on the first row of the media page shown. */
int dsi_media_first(const dsi_view_t *v);

/* The largest picture the picture tab has room for. */
void dsi_pic_room(const dsi_view_t *v, int *w, int *h);

/* The brightness the slider gives at @p x. */
int dsi_bright_at(int x);

/* What goes over the picture on the picture tab (the zoom, a lock): drawn
   after each new picture. */
void dsi_overlay(uint16_t *fb, const dsi_view_t *v, const dsi_box_t *pic_box);
