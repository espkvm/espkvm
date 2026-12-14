/*
 * SPDX-FileCopyrightText: 2026 Evgenij Spitsyn and ESP-KVM contributors
 * SPDX-License-Identifier: Apache-2.0
 *
 * The display-driver interface. The core (kvm_display.c) gathers telemetry into a
 * plain, self-contained struct and hands it to a driver, which owns EVERYTHING
 * panel-specific: its transport (I2C on the shared capture bus, or SPI on
 * dedicated pins), its pixel format (1-bit mono, RGB565, ...), and its layout. So
 * a monochrome OLED and a round colour TFT implement the same three calls in
 * completely different ways, and neither the core nor one driver knows about the
 * other.
 *
 * To add a display:
 *   1. create drivers/<name>/<name>.c that defines a kvm_display_driver_t and
 *      implements attach() / render() / detach();
 *   2. add its extern to the drivers table in kvm_display.c and to the "disp_type"
 *      setting's choices.
 * Monochrome I2C OLEDs can reuse drivers/mono_oled.* for the framebuffer, font,
 * layout and bus, so such a driver is only its init sequence and column offset.
 */
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

/**
 * A snapshot of device telemetry for a panel to render. Deliberately made of only
 * strings and scalars - no cross-component types - so a driver depends on nothing
 * but this header.
 */
/* What a notice shows besides its text: the virtual media menu draws each image
   as the thing it is. The low bits say what, the high bits add to it. */
enum {
    KVM_DISP_ICON_NONE,
    KVM_DISP_ICON_CD,    /* an image the target sees as a CD-ROM */
    KVM_DISP_ICON_STICK, /* an image the target sees as a USB disk */
    KVM_DISP_ICON_EJECT, /* the empty drive */
};
#define KVM_DISP_ICON_KIND(i) ((i) & 0x0f)
#define KVM_DISP_ICON_IN 0x80     /* it is in the drive now */
#define KVM_DISP_ICON_RESCUE 0x40 /* the rescue image */

/** A notice's picture, for the panels that can draw one: @c icon says what,
    @c label is written on it (a whole file name, longer than the title), and
    the two lines go under it. A text-only panel shows the title and detail. */
typedef struct kvm_disp_pic {
    uint8_t icon; /**< KVM_DISP_ICON_*, NONE for a notice without one */
    char label[40];
    char line1[20];
    char line2[20];
} kvm_disp_pic_t;

typedef struct {
    char hostname[32]; /**< configured hostname (also the mDNS name) */
    /**
     * How to reach the console: the IPv4 address, or the mDNS name where there is
     * no IPv4 (an IPv6-only network). A raw IPv6 address is not offered - it does
     * not fit a panel this size and nobody would read it back off one - and this
     * is "" only when the link is down.
     */
    char ip[40];
    char link[12];     /**< "Ethernet" / "Wi-Fi" / "AP mode" */
    char ssid[33];     /**< Wi-Fi SSID (station) or hotspot name (AP), else "" */
    char ts_ip[24];    /**< Tailscale 100.x address, or "" when not on a tailnet */
    bool ap_mode;      /**< the rescue/AP hotspot is the active link */
    /**
     * A ready-to-encode Wi-Fi join string for the rescue hotspot, in the format
     * phone cameras understand ("WIFI:T:WPA;S:<ssid>;P:<pass>;;"), or "" when the
     * hotspot is not the active link. Built by the core, already escaped, so a
     * driver never has to know the format - it just hands this to a QR encoder.
     *
     * The point of the hotspot is that the device is otherwise unreachable, and
     * the person standing in front of it should not have to type a passphrase off
     * a screen this small. A panel with room for a scannable code draws one; one
     * without ignores this field.
     */
    char join_qr[256];

    /**
     * The hotspot's passphrase, plain, or "" when the hotspot is open or is not
     * the active link. For panels too small to carry a scannable code - a
     * 128x64 OLED would need about forty modules across and has room for
     * fourteen - which leaves reading it off the glass and typing it.
     *
     * Printing a password on a screen is exactly as safe as the hotspot it
     * belongs to: it is there so that whoever is standing at the device can get
     * in, and standing at the device is already the credential.
     */
    char ap_pass[64];

    /**
     * A notice that outranks everything else on the panel: while @c notice is
     * non-empty a driver must draw it and nothing else, ignoring its own screen
     * rotation. See kvm_display_notice().
     *
     * The title is meant to stay put while the detail line changes underneath
     * it, so the panel reads as one thing progressing rather than a slideshow.
     */
    char notice[16];
    char notice_detail[24];
    int8_t notice_pct; /**< 0..100 of progress, or -1 for a notice with none */
    kvm_disp_pic_t notice_pic; /**< its picture, icon NONE for none */

    bool video_signal; /**< HDMI is locked and delivering pixels */
    uint16_t hres;     /**< active width, 0 until locked */
    uint16_t vres;     /**< active height */
    uint16_t fps;      /**< encoded frames per second (whole) */
    char codec[8];     /**< "MJPEG" / "H.264" */

    int temp_c;              /**< chip temperature, degrees C */
    uint32_t heap_kb;        /**< free internal heap, KB */
    uint32_t heap_total_kb;  /**< total internal heap, KB (for a usage bar) */
    uint32_t psram_kb;       /**< free PSRAM, KB */
    uint32_t psram_total_kb; /**< total PSRAM, KB (for a usage bar) */
    uint32_t uptime_s;       /**< seconds since boot */
    uint8_t viewers;         /**< what keeps the encoder running: a recording too */
    uint8_t watch_browser;   /**< people watching in a browser, on the WebSocket or MJPEG stream */
    uint8_t watch_webrtc;    /**< ... over WebRTC */
    uint8_t watch_vnc;       /**< ... with a VNC viewer */
    /** A newer release, as kvm_display_offer_update() was told, or "". */
    char update_to[32];
    /** It can be installed from here: the device may fetch releases itself. */
    bool update_here;
    /** The last alert about the target that its picture does not show (a
        word in its log), for ALERT_S after it came, for a panel with room to
        show it beside what it shows. @c alert_seq tells a new one from the last;
        0 for none. */
    uint32_t alert_seq;
    char alert_title[24];
    char alert_body[96];
    char alert_at[8]; /**< "14:32", or "" while the time is not known */
    /** The USB link to the target: 0 no bus (cable out, target off),
        1 a bus but not enumerated yet, 2 working, 3 the target is asleep. */
    uint8_t usb;
    /** What the target is, as the console's OS button says it
        (web/src/state/targetKind.ts): "switch", "steamdeck" or "android" from
        its HDMI-CEC name, else "windows", "macos", "linux" or "android" from
        the USB guess while USB works. "" when unknown. */
    char target_os[12];
    /** Presses of the display's page button so far: a driver that pages
        moves on when this changes. */
    uint32_t page_presses;
    /** Seconds each status page stays up, or 0: pages change only on the
        button. */
    uint8_t dwell_s;
    /** Which pages to show, bit n = KVM_DISP_PAGE_* n. A panel skips the
        ones it does not have (the picture on a mono OLED), and shows the
        logo when none is left. */
    uint8_t pages;
    /** The image the target's USB drive holds now, by its file name, or "" when
        the drive is empty. While it holds one, the core adds the Media page to
        @c pages: it is not a page anyone has to tick. */
    char media[64];
    char media_kind[8];  /**< "CD-ROM" or "disk" */
    char media_src[12];  /**< where it is read from: "card", "URL", "computer", "rescue", "whole card" */
    uint32_t media_mb;   /**< its size in MB */
    bool media_busy;     /**< the target is reading or writing it right now */
    char version[32];        /**< firmware version, e.g. "v.0.20.0" */
} kvm_display_status_t;

/**
 * A display driver: one panel type. See the file header for the contract.
 *
 * The core calls render() on a steady tick (about once a second) with the latest
 * telemetry. HOW that is presented is entirely the driver's business: a small
 * panel can auto-cycle pages and keep an internal page counter between calls; a
 * round panel can draw a fixed layout (say a progress ring around the data); a
 * large panel can show everything at once. A driver that wants smoother animation
 * than the tick provides can run its own timer from attach(). The core never
 * paginates or lays anything out.
 */
/* The status pages, in the order they cycle; disp_pages has one bit each. */
enum {
    KVM_DISP_PAGE_NETWORK,
    KVM_DISP_PAGE_VIDEO,
    KVM_DISP_PAGE_HEALTH,
    KVM_DISP_PAGE_PICTURE, /* a small copy of the target's screen, colour panels */
    KVM_DISP_PAGE_MEDIA,   /* the image on the USB drive, only while there is one */
    KVM_DISP_PAGE_NONE = 0xff, /* none of this panel's pages is ticked: the logo */
};

/**
 * The page after @p cur among those set in @p pages, below @p count (the pages
 * this panel has), wrapping around. @p cur need not be set itself: that is how
 * a page switched off while up is left. KVM_DISP_PAGE_NONE when none is set.
 */
static inline uint8_t kvm_disp_page_next(uint8_t pages, uint8_t cur, uint8_t count)
{
    for (uint8_t i = 1; i <= count; i++) {
        const uint8_t p = (uint8_t)((cur + i) % count);
        if (pages & (1u << p)) {
            return p;
        }
    }
    return KVM_DISP_PAGE_NONE;
}

/** @p cur if it is still shown, else the next one that is. */
static inline uint8_t kvm_disp_page_valid(uint8_t pages, uint8_t cur, uint8_t count)
{
    return cur < count && (pages & (1u << cur)) ? cur : kvm_disp_page_next(pages, cur, count);
}

typedef struct {
    const char *name;  /**< selector value (matches a "disp_type" choice) + log tag */
    const char *label; /**< human-readable name */
    /**
     * Detect and bring the panel up. Return ESP_ERR_NOT_FOUND when the panel is
     * absent (so auto-detection just moves on), or ESP_OK with *ctx set to a
     * per-instance context the other calls receive.
     */
    esp_err_t (*attach)(void **ctx);
    /** Draw the current @p status. Called on each tick; the driver owns layout. */
    esp_err_t (*render)(void *ctx, const kvm_display_status_t *status);
    /** Blank the panel and release everything attach() acquired. */
    void (*detach)(void *ctx);
    /**
     * Optional: how many ms the driver wants until its next render(), for a
     * page that moves, such as the picture. 0, or no function, keeps the
     * usual tick of about a second. A notice still cuts the wait short.
     */
    uint32_t (*next_render_ms)(void *ctx);
    /**
     * Turn the glass dark (@p asleep) or back on, keeping everything attach()
     * set up. No render() comes while it is dark; the first one after waking
     * redraws the whole screen.
     */
    void (*sleep)(void *ctx, bool asleep);
    /** The panel can offer a new release and install it (a touch screen). */
    bool offers_updates;
} kvm_display_driver_t;

/**
 * A small copy of the target's screen for a driver to draw: RGB565, high byte
 * first as SPI panels take it, scaled to fit @p max_w x @p max_h with its
 * aspect kept (the PPA scales in sixteenths, so it can come out smaller than
 * the box). Blocks for up to a frame or two. Provided by the core.
 *
 * @return ESP_OK with *w x *h pixels in @p dst at a stride of *w;
 *         ESP_ERR_NOT_FOUND with no signal; ESP_ERR_NOT_SUPPORTED on a board
 *         whose capture format the PPA cannot read; other errors when no
 *         frame came in time
 */
esp_err_t kvm_display_picture(uint16_t *dst, int max_w, int max_h, int *w, int *h);

/** The same without a copy, for a panel that reads its frame buffer from
    memory (MIPI-DSI): @p fn gets the picture in memory order, low byte first,
    w x h at a stride of w, and it holds still until @p fn returns. @p fn runs
    on the caller's task, and only on ESP_OK. */
typedef void (*kvm_display_picture_fn)(const uint16_t *px, int w, int h, void *ctx);
/** @p area: the part of the screen, in 1/KVM_DISP_AREA_ONE of it, or NULL
    for all of it. */
#define KVM_DISP_AREA_ONE 4096
typedef struct {
    uint16_t x, y, w, h;
} kvm_disp_area_t;
esp_err_t kvm_display_picture_use(int max_w, int max_h, const kvm_disp_area_t *area, kvm_display_picture_fn fn,
                                  void *ctx);

/** kvm_display_picture_use in two halves, so that the wait for a frame runs
    while the panel shows the last one. Ask and take on the same task, and
    take (or drop: @p fn NULL) before anything else asks or draws into @p dst.
    A picture that comes out exactly dst->w x dst->h is put in @p dst by the
    PPA, turned if dst->turned, and @p fn gets px NULL; another size comes as
    with kvm_display_picture_use. See capture_thumbnail_ask. */
typedef struct {
    uint16_t *buf;
    size_t len;
    int stride, rows; /* the frame buffer, in pixels */
    int x, y, w, h;   /* the box, counted as drawn: from the far corner if turned */
    bool turned;
} kvm_disp_dst_t;
esp_err_t kvm_display_picture_ask(int max_w, int max_h, const kvm_disp_area_t *area, const kvm_disp_dst_t *dst);
esp_err_t kvm_display_picture_take(uint32_t timeout_ms, kvm_display_picture_fn fn, void *ctx);

/** The backlight in percent as the settings want it now: disp_bright, or
    disp_night during the night hours once the clock is known. */
int kvm_display_brightness(void);

/** Install the release offered in update_to. ESP_ERR_NOT_FOUND when there
    is none. */
esp_err_t kvm_display_install_update(void);

/** For a driver with input of its own (a touch screen): counts as a wake-up,
    lights a dark screen, and asks for a render now. Any task may call it. */
void kvm_display_wake_now(void);

#ifdef __cplusplus
}
#endif
