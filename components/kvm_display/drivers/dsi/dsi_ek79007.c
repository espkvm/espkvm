/*
 * SPDX-FileCopyrightText: 2026 Evgenij Spitsyn and ESP-KVM contributors
 * SPDX-License-Identifier: Apache-2.0
 *
 * The 7-inch 1024x600 MIPI-DSI panel (EK79007 controller, GT911 touch), as on
 * Waveshare's 7" DSI screen. A whole status sheet: a small copy of the
 * target's screen, six cards, the target's power buttons and the KVM switch,
 * and tabs for a full-size picture and a QR code. The drawing is dsi_draw.c;
 * this file is the panel, the touch and what a tap does.
 *
 * Costs and limits, measured on the Function EV with 1080p H.264:
 *  - The panel reads its frame buffer from PSRAM all the time, and that takes
 *    PSRAM bandwidth from the encoder: RGB565 at 30 Hz costs about 11% of the
 *    frame rate, at 60 Hz about 19%. So RGB565, 30 Hz.
 *  - The DPI panel cannot be deleted and made again (the second one crashes in
 *    the DMA driver), so it is made once and kept. Switching the display off
 *    turns the backlight off, and the panel keeps scanning until a restart.
 *  - Each picture shown costs another read of a whole captured frame, so
 *    the pictures come slower while anyone watches (see PICTURE_MS).
 *  - Drawing the whole screen is about 50 ms of PSRAM writes, so it is drawn
 *    once a second or on a touch, and the frames between change only the
 *    picture.
 *  - The next picture is asked for as soon as a frame is shown, and the PPA
 *    writes it straight into the buffer drawn next (turned there if need be):
 *    the wait for a captured frame runs while this task sleeps, and a frame
 *    between snapshots costs about 40 ms instead of 130.
 *
 * The touch has its own task, which only notes what was touched, acts on a
 * tap and wakes the display task; drawing stays with the display task, as for
 * every panel.
 */
#include <math.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"

#include "driver/gpio.h"
#include "driver/i2c_master.h"
#include "driver/ledc.h"
#include "esp_heap_caps.h"
#include "esp_lcd_ek79007.h"
#include "esp_lcd_mipi_dsi.h"
#include "esp_lcd_panel_ops.h"
#include "esp_lcd_touch_gt911.h"
#include "esp_ldo_regulator.h"
#include "esp_log.h"
#include "esp_system.h"
#include "esp_timer.h"

#include "capture.h"
#include "dsi_view.h"
#include "ethernet.h"
#include "kvm_atx.h"
#include "kvm_display.h"
#include "kvm_display_driver.h"
#include "kvm_record.h"
#include "kvm_settings.h"
#include "kvm_storage.h"
#include "kvm_ts.h"
#include "usb_hid.h"

#define TAG "dsi_ek79007"

#define W DSI_W
#define H DSI_H
/* 26 MHz is a 30 Hz refresh: half the PSRAM reads of 60 Hz, and no flicker
   seen on the panel. */
#define DPI_MHZ 26
#define LDO_CHAN 3 /* the DSI PHY's supply */
#define LDO_MV 2500

#define BL_TIMER LEDC_TIMER_1 /* the same as the round LCD's: one display at a time */
#define BL_CHANNEL LEDC_CHANNEL_1
#define BL_BITS LEDC_TIMER_10_BIT

/* Every picture is another read of a whole captured frame from PSRAM, the
   encoder's bottleneck: at 1080p H.264, 2-3 small pictures a second cost the
   stream about 2 frames a second. So far fewer while anyone watches. */
#define PICTURE_MS 50          /* the full-size picture, up to 20 frames a second */
#define PICTURE_WATCHED_MS 200 /* ... with a viewer */
#define THUMB_MS 200           /* the small one on the status tab */
#define THUMB_WATCHED_MS 1000
#define SHEET_MS 1000  /* the rest of the screen, when nothing was touched */
#define TOUCH_POLL_MS 25
#define ARM_MS 3000    /* what can do harm wants a second tap within this */
#define KEY_TAP_MS 50  /* a key sent as one tap is held this long */
#define EXTRAS_MS 5000 /* how often the card, the recorder and Tailscale are asked */
#define UNLOCK_MS 1000    /* disp_lock: a finger held this long unlocks */
#define LOCK_IDLE_MS 30000 /* and it locks again after this long untouched */
#define ABS_PRESS_MS 75   /* a second finger may follow: the button waits this long */
#define NIGHT_ON 20       /* the night brightness the toggle sets */

typedef struct {
    uint16_t *fb[2];
    int back; /* the buffer drawn into next */
    SemaphoreHandle_t frame_done;
    esp_lcd_touch_handle_t touch;
    TaskHandle_t touch_task;
    volatile bool stop_touch;
    bool bl_ready;
    int bl_pin;

    /* Written by the touch task, read by the display task. */
    volatile int tab;
    volatile int pressed;
    volatile int armed;
    volatile int64_t armed_until;
    volatile bool asleep;
    /* What the screen shows, taken once a second or on a touch: the
       frames between only bring the picture up to date. Drawing the whole
       screen is about 50 ms of PSRAM writes, the picture alone a quarter of
       that. The touch task hit-tests against it while the display task may be
       writing it; the worst a torn read does is miss one tap. */
    dsi_view_t shown;
    kvm_display_status_t shown_st;
    int64_t shown_at_us;
    uint32_t gen; /* counts the snapshots */
    dsi_box_t pic_box;

    /* Per frame buffer: which snapshot it holds, its screen and where its
       picture went. */
    struct {
        uint32_t gen;
        int screen;
        dsi_box_t pic;
    } buf[2];
    int64_t render_at_us;
    int64_t pic_at_us;
    esp_err_t pic_err;
    bool turned; /* disp_rotate_180, as attached */

    /* The next picture, asked for as soon as a frame is shown: the PPA puts
       it straight into buffer pre_back, at pre_box, while the display task
       waits for the next frame time. */
    bool pre_out;
    int pre_back, pre_screen;
    uint32_t pre_gen;
    dsi_box_t pre_box;
    kvm_disp_area_t pre_area;

    /* The picture as a touchpad, for the relative mouse: see picture_touch. */
    bool pad;
    int pad_x, pad_y, pad_cx, pad_cy, pad_dist;
    int64_t pad_at_us;
    bool abs_down;   /* the absolute mouse's button is held */
    bool pic_cancel; /* a second finger came: this touch zooms, it does not click */

    /* The picture tab, set by the touch task. */
    volatile bool kbd, kb_fn;
    volatile bool paused; /* no new pictures: the PSRAM and the PPA rest */
    volatile uint32_t alert_closed; /* the alert_seq tapped away */

    /* The media page: the card's images, read when it opens and now and then. */
    dsi_media_t *media; /* DSI_MEDIA_MAX of them, in PSRAM */
    int media_n;
    volatile int media_page;
    volatile bool media_stale;
    int64_t media_at;
    volatile uint8_t kb_mods;
    volatile int zoom, zoom_cx, zoom_cy; /* DSI_ZOOM_ONE.., the middle in KVM_DISP_AREA_ONE */
    volatile int room_w, room_h;         /* the space the Picture tab has for the picture */
    kvm_disp_area_t pic_area;            /* the part of the screen the picture on the glass shows */
    uint8_t key_mod;                     /* what the key under the finger pressed */
    bool key_held;

    volatile int bright_drag; /* the slider while a finger is on it, else -1 */
    volatile bool locked;
    volatile int64_t touched_us;
    /* Counts what the touch task changed on the screen: a new count asks for
       a new snapshot. */
    volatile uint32_t touch_gen;
    uint32_t shown_touch_gen;

    int64_t extras_at;
    kvm_storage_status_t sd;
    kvm_record_status_t rec;
    kvm_ts_status_t ts;
} dsi_t;

/* Made once and never deleted, see the file header. */
static esp_lcd_panel_handle_t s_panel;
static esp_lcd_panel_io_handle_t s_dbi; /* the panel's command channel */
static esp_ldo_channel_handle_t s_ldo;
static uint16_t *s_fbs[2];
static dsi_t *s_dsi;

/* ------------------------------------------------------------------ touch */

enum { PT_DOWN, PT_MOVE, PT_UP, PT_CANCEL };

#define PAD_SLOP 8    /* a finger that moved less than this taps */
#define PAD_TAP_MS 300

/* How much of the target's screen, in KVM_DISP_AREA_ONE, the zoom @p z
   shows on each axis. At 1x the whole screen fits the room. Zoomed in, the
   part shown takes the room's shape, so the picture spreads over the whole
   width (with the keyboard open, a wide and low strip) instead of keeping
   the screen's shape between black bars. */
static void zoom_span(const dsi_t *d, int z, int *aw, int *ah)
{
    const int one = KVM_DISP_AREA_ONE;
    const float tw = d->shown_st.hres ? d->shown_st.hres : 1920;
    const float th = d->shown_st.vres ? d->shown_st.vres : 1080;
    const float rw = d->room_w ? d->room_w : DSI_PIC_W, rh = d->room_h ? d->room_h : DSI_PIC_H;
    const float fit = rw / tw < rh / th ? rw / tw : rh / th;
    const float scale = fit * (float)z / DSI_ZOOM_ONE; /* glass pixels per target pixel */
    const int w = (int)(rw / scale / tw * one), h = (int)(rh / scale / th * one);
    *aw = w > one ? one : w < 1 ? 1 : w;
    *ah = h > one ? one : h < 1 ? 1 : h;
}

/* The part of the target's screen the zoom shows. */
static kvm_disp_area_t zoom_area(const dsi_t *d)
{
    const int one = KVM_DISP_AREA_ONE;
    int aw, ah;
    zoom_span(d, d->zoom, &aw, &ah);
    int x = d->zoom_cx - aw / 2, y = d->zoom_cy - ah / 2;
    x = x < 0 ? 0 : x > one - aw ? one - aw : x;
    y = y < 0 ? 0 : y > one - ah ? one - ah : y;
    return (kvm_disp_area_t){(uint16_t)x, (uint16_t)y, (uint16_t)aw, (uint16_t)ah};
}

/* A finger on the picture is the mouse. With the absolute mouse the pointer
   goes under the finger and the left button is held while it stays down,
   once it is clear no second finger follows to zoom. With the relative one
   (setting mouse_mode) a position cannot be aimed at: the target speeds the
   moves up by its own rule. So the picture is a touchpad: the finger moves
   the pointer, and a tap clicks. Coordinates map through the zoom. */
static void picture_touch(dsi_t *d, int phase, int x, int y)
{
    const dsi_box_t b = d->pic_box;
    const kvm_disp_area_t a = d->pic_area;
    if (b.w < 2 || b.h < 2 || !a.w || !a.h) {
        return;
    }
    const int64_t now = esp_timer_get_time();
    if (phase == PT_DOWN) {
        d->pad = usb_hid_pointer_relative();
        d->pad_x = x;
        d->pad_y = y;
        d->pad_dist = 0;
        d->pad_at_us = now;
        d->pad_cx = d->pad_cy = 0;
        d->abs_down = false;
        d->pic_cancel = false;
    }
    if (phase == PT_CANCEL) {
        if (!d->pad && d->abs_down) {
            usb_hid_mouse_abs(0, 0, 0, 0, 0); /* no move: only the button up */
        }
        d->abs_down = false;
        d->pic_cancel = true;
        return;
    }
    if (d->pic_cancel) {
        return;
    }
    if (d->pad) {
        if (phase == PT_MOVE) {
            /* As far on the target's screen as the finger went on the
               picture, before the target's speed-up. */
            const int hres = (d->shown_st.hres ? d->shown_st.hres : b.w) * a.w / KVM_DISP_AREA_ONE;
            const int vres = (d->shown_st.vres ? d->shown_st.vres : b.h) * a.h / KVM_DISP_AREA_ONE;
            d->pad_dist += abs(x - d->pad_x) + abs(y - d->pad_y);
            d->pad_cx += (x - d->pad_x) * hres;
            d->pad_cy += (y - d->pad_y) * vres;
            const int dx = d->pad_cx / b.w, dy = d->pad_cy / b.h;
            d->pad_cx -= dx * b.w;
            d->pad_cy -= dy * b.h;
            d->pad_x = x;
            d->pad_y = y;
            if (dx || dy) {
                usb_hid_mouse_rel(0, (int16_t)dx, (int16_t)dy, 0, 0);
            }
        } else if (phase == PT_UP && d->pad_dist < PAD_SLOP && now - d->pad_at_us < PAD_TAP_MS * 1000) {
            usb_hid_mouse_rel(1, 0, 0, 0, 0);
            usb_hid_mouse_rel(0, 0, 0, 0, 0);
        }
        return;
    }
    int fx = a.x + (x - b.x) * a.w / (b.w - 1);
    int fy = a.y + (y - b.y) * a.h / (b.h - 1);
    fx = fx < 0 ? 0 : fx > KVM_DISP_AREA_ONE ? KVM_DISP_AREA_ONE : fx;
    fy = fy < 0 ? 0 : fy > KVM_DISP_AREA_ONE ? KVM_DISP_AREA_ONE : fy;
    const uint16_t ax = (uint16_t)((int64_t)fx * USB_HID_ABS_MAX / KVM_DISP_AREA_ONE);
    const uint16_t ay = (uint16_t)((int64_t)fy * USB_HID_ABS_MAX / KVM_DISP_AREA_ONE);
    if (phase == PT_UP) {
        if (!d->abs_down) {
            usb_hid_mouse_abs(1, ax, ay, 0, 0); /* a quick tap */
        }
        usb_hid_mouse_abs(0, ax, ay, 0, 0);
        d->abs_down = false;
        return;
    }
    if (!d->abs_down && now - d->pad_at_us >= ABS_PRESS_MS * 1000) {
        d->abs_down = true;
    }
    usb_hid_mouse_abs(d->abs_down ? 1 : 0, ax, ay, 0, 0);
}

/* Two fingers on the picture: spread to zoom in, pinch to zoom out, move
   both to pan. */
typedef struct {
    bool on;
    int dist0, zoom0, mx0, my0, cx0, cy0;
} pinch_t;

static void pinch(dsi_t *d, pinch_t *p, const esp_lcd_touch_point_data_t pt[2])
{
    const int dx = pt[1].x - pt[0].x, dy = pt[1].y - pt[0].y;
    const int dist = (int)sqrtf((float)(dx * dx + dy * dy));
    const int mx = (pt[0].x + pt[1].x) / 2, my = (pt[0].y + pt[1].y) / 2;
    if (!p->on) {
        *p = (pinch_t){true, dist > 20 ? dist : 20, d->zoom, mx, my, d->zoom_cx, d->zoom_cy};
        return;
    }
    int z = p->zoom0 * dist / p->dist0;
    z = z < DSI_ZOOM_ONE + 2 ? DSI_ZOOM_ONE : z > DSI_ZOOM_MAX ? DSI_ZOOM_MAX : z;
    const dsi_box_t b = d->pic_box;
    const int one = KVM_DISP_AREA_ONE;
    int aw, ah;
    zoom_span(d, z, &aw, &ah);
    int cx = one / 2, cy = one / 2;
    if (z > DSI_ZOOM_ONE && b.w > 1 && b.h > 1) {
        cx = p->cx0 - (mx - p->mx0) * aw / b.w;
        cy = p->cy0 - (my - p->my0) * ah / b.h;
        cx = cx < aw / 2 ? aw / 2 : cx > one - aw / 2 ? one - aw / 2 : cx;
        cy = cy < ah / 2 ? ah / 2 : cy > one - ah / 2 ? one - ah / 2 : cy;
    }
    d->zoom = z;
    d->zoom_cx = cx;
    d->zoom_cy = cy;
}

/* A key for the target: down with the finger, up with it. */
static void key_down(dsi_t *d, const dsi_key_t *k)
{
    const uint8_t keys[6] = {k->code};
    d->key_mod = (uint8_t)(k->mod | d->kb_mods);
    usb_hid_keyboard(d->key_mod, keys);
    d->key_held = true;
}

static void key_up(dsi_t *d, bool from_keyboard)
{
    if (!d->key_held) {
        return;
    }
    const uint8_t none[6] = {0};
    usb_hid_keyboard(0, none);
    d->key_held = false;
    if (from_keyboard) {
        d->kb_mods = 0; /* a latched modifier is for one key */
    }
}

/* What takes a while (the card, the network) runs on a task of its own: the
   touch task's stack is small, and the screen should not stop answering. */
typedef void (*job_fn)(void);

static void job_task(void *arg)
{
    ((job_fn)arg)();
    vTaskDelete(NULL);
}

static void run_job(job_fn fn)
{
    if (xTaskCreatePinnedToCore(job_task, "kvm_dsi_job", 6144, (void *)fn, tskIDLE_PRIORITY + 2, NULL, 1) !=
        pdPASS) {
        kvm_display_notice("Not now", "out of memory", -1, 3000);
    }
}

static void job_screenshot(void)
{
    char file[64] = "", why[96] = "";
    const esp_err_t err = kvm_record_screenshot(file, sizeof(file), why, sizeof(why));
    kvm_display_notice("Screenshot", err == ESP_OK ? "saved to the card" : why[0] ? why : "did not work", -1,
                       3000);
}

static void job_record(void)
{
    if (kvm_record_active()) {
        kvm_record_stop("stopped on the screen");
        kvm_display_notice("Recording", "stopped", -1, 2000);
        return;
    }
    char why[96] = "";
    const esp_err_t err = kvm_record_start(0, why, sizeof(why));
    kvm_display_notice("Recording", err == ESP_OK ? "started" : why[0] ? why : "did not start", -1, 3000);
}

static char s_job_image[64];

static void job_media(void)
{
    char why[64] = "";
    const bool ok = kvm_storage_choose_image(s_job_image, why, sizeof(why));
    const char *what = !s_job_image[0] ? "Ejected" : "Mounted";
    char name[40];
    snprintf(name, sizeof(name), "%.39s", strcmp(s_job_image, "@rescue") == 0 ? "Rescue image" : s_job_image);
    kvm_display_notice(what, ok ? (s_job_image[0] ? name : "the drive is empty") : why[0] ? why : "did not work",
                       -1, ok ? 2500 : 4000);
    if (s_dsi) {
        s_dsi->media_stale = true;
    }
}

static void job_install(void)
{
    const esp_err_t err = kvm_display_install_update();
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "install from the screen: %s", esp_err_to_name(err));
        kvm_display_notice("UPDATE", err == ESP_ERR_INVALID_STATE ? "one is running" : "could not start", -1,
                           4000);
    }
}

/* What can do harm to the machine waits for a second tap on the same thing
   within ARM_MS: true on that second tap. The header says what it will do. */
static bool confirmed(dsi_t *d, int hit, int64_t now)
{
    if (d->armed == hit && now < d->armed_until) {
        d->armed = DSI_HIT_NONE;
        return true;
    }
    d->armed = hit;
    d->armed_until = now + (int64_t)ARM_MS * 1000;
    return false;
}

/* A tap that ended on what it started on. */
static void act(dsi_t *d, int hit)
{
    const int64_t now = esp_timer_get_time();
    if (hit >= DSI_HIT_TAB0 && hit < DSI_HIT_TAB0 + DSI_TAB_COUNT) {
        d->tab = hit - DSI_HIT_TAB0;
        d->armed = DSI_HIT_NONE;
        return;
    }
    if (hit == DSI_HIT_INSTALL) {
        if (confirmed(d, hit, now)) {
            run_job(job_install);
        }
        return;
    }
    if (hit == DSI_HIT_POWER || hit == DSI_HIT_RESET) {
        kvm_atx_status_t atx;
        kvm_atx_status(&atx);
        if (atx.enabled && confirmed(d, hit, now)) {
            const esp_err_t err = hit == DSI_HIT_POWER ? kvm_atx_power_click() : kvm_atx_reset();
            ESP_LOGI(TAG, "%s from the screen: %s", hit == DSI_HIT_POWER ? "power" : "reset",
                     esp_err_to_name(err));
        }
        return;
    }
    dsi_key_t sk;
    if (dsi_key(&d->shown, hit, &sk) && sk.kind == DSI_KEY_SAFE) {
        if (d->shown.usb_ready && confirmed(d, hit, now)) {
            const uint8_t keys[6] = {sk.code}, none[6] = {0};
            usb_hid_keyboard(sk.mod, keys);
            vTaskDelay(pdMS_TO_TICKS(KEY_TAP_MS));
            usb_hid_keyboard(0, none);
        }
        return;
    }
    if (hit == DSI_HIT_REC && kvm_record_active()) {
        if (confirmed(d, hit, now)) {
            run_job(job_record);
        }
        return;
    }
    if (hit >= DSI_HIT_PORT0 && hit < DSI_HIT_PORT0 + DSI_MAX_PORTS) {
        kvm_kvmsw_status_t sw;
        kvm_kvmsw_status(&sw);
        const int port = hit - DSI_HIT_PORT0;
        if (sw.enabled && port < sw.ports && port != d->shown.sw_port && confirmed(d, hit, now)) {
            kvm_kvmsw_select(port);
        }
        return;
    }
    if (hit >= DSI_HIT_MEDIA0 && hit < DSI_HIT_MEDIA0 + DSI_MEDIA_PAGE) {
        const int i = dsi_media_first(&d->shown) + hit - DSI_HIT_MEDIA0;
        /* What is in the drive already needs nothing; what changes the drive
           under a machine that may be reading it needs the second tap. */
        if (i < d->media_n && strcmp(d->media[i].name, d->shown.media_in) != 0 && confirmed(d, hit, now)) {
            snprintf(s_job_image, sizeof(s_job_image), "%s", d->media[i].name);
            run_job(job_media);
        }
        return;
    }
    d->armed = DSI_HIT_NONE;
    dsi_key_t k;
    if (dsi_key(&d->shown, hit, &k)) {
        if (k.kind == DSI_KEY_MOD) {
            d->kb_mods ^= k.mod;
        } else if (k.kind == DSI_KEY_FN) {
            d->kb_fn = !d->kb_fn;
        } else if (k.kind == DSI_KEY_PAUSE) {
            d->paused = !d->paused;
        } else if (k.kind == DSI_KEY_KBD) {
            d->kbd = !d->kbd;
            d->kb_mods = 0;
            d->kb_fn = false;
        }
        return;
    }
    if (hit == DSI_HIT_ALERT) {
        d->alert_closed = d->shown_st.alert_seq;
        return;
    }
    if (hit == DSI_HIT_SDCARD) {
        d->tab = DSI_TAB_MEDIA;
        d->media_page = 0;
        d->media_stale = true;
        return;
    }
    if (hit == DSI_HIT_MEDIA_MORE) {
        const int per = DSI_MEDIA_PAGE - 1;
        const int pages = (d->media_n + per - 1) / per;
        d->media_page = pages ? (d->media_page + 1) % pages : 0;
        return;
    }
    if (hit == DSI_HIT_THUMB) {
        d->paused = !d->paused;
    } else if (hit == DSI_HIT_SD) {
        run_job(job_screenshot);
    } else if (hit == DSI_HIT_REC) {
        run_job(job_record);
    } else if (hit == DSI_HIT_NIGHT) {
        kvm_setting_set_int("disp_night", kvm_setting_int("disp_night") > 0 ? 0 : NIGHT_ON);
    } else if (hit == DSI_HIT_LOCK) {
        kvm_setting_set_int("disp_lock", !kvm_setting_bool("disp_lock"));
    } else if (hit == DSI_HIT_WOL) {
        const char *mac = kvm_setting_str("pwr_wol_mac");
        if (mac && mac[0]) {
            const esp_err_t err = kvm_wol_send(mac);
            ESP_LOGI(TAG, "wake on LAN from the screen: %s", esp_err_to_name(err));
            kvm_display_notice("Wake on LAN", err == ESP_OK ? "packet sent" : "could not send", -1, 2000);
        }
    }
}

static void touch_task(void *arg)
{
    dsi_t *d = arg;
    bool was_down = false, woke_only = false, unlocking = false;
    int start = DSI_HIT_NONE, last_x = 0, last_y = 0;
    int64_t down_at = 0;
    pinch_t pz = {0};
    while (!d->stop_touch) {
        esp_lcd_touch_point_data_t p[2];
        uint8_t n = 0;
        if (esp_lcd_touch_read_data(d->touch) != ESP_OK ||
            esp_lcd_touch_get_data(d->touch, p, &n, 2) != ESP_OK) {
            n = 0;
        }
        const int64_t now = esp_timer_get_time();
        const bool down = n > 0;
        const int x = down ? p[0].x : last_x, y = down ? p[0].y : last_y;

        /* disp_lock: locked again after a while untouched. */
        const bool lock_on = kvm_setting_bool("disp_lock");
        if (!lock_on && d->locked) {
            d->locked = false;
            d->touch_gen++;
        } else if (lock_on && !d->locked && !down && now - d->touched_us > (int64_t)LOCK_IDLE_MS * 1000) {
            d->locked = true;
            d->touch_gen++;
        }

        if (down && !was_down) {
            down_at = now;
            /* A dark screen only wakes; nothing under the finger is pressed. */
            woke_only = d->asleep;
            unlocking = d->locked && !woke_only;
            start = woke_only || unlocking ? DSI_HIT_NONE : dsi_hit(&d->shown, &d->pic_box, x, y);
            d->pressed = start;
            dsi_key_t k;
            if (start == DSI_HIT_PICTURE) {
                picture_touch(d, PT_DOWN, x, y);
            } else if (start == DSI_HIT_BRIGHT) {
                d->bright_drag = dsi_bright_at(x);
            } else if (dsi_key(&d->shown, start, &k) && k.kind == DSI_KEY_PRESS && d->shown.usb_ready) {
                key_down(d, &k);
            }
            d->touch_gen++;
            kvm_display_wake_now();
        } else if (down) {
            if (unlocking && now - down_at >= (int64_t)UNLOCK_MS * 1000) {
                unlocking = false;
                d->locked = false;
                d->touch_gen++;
                kvm_display_wake_now();
            }
            if (start == DSI_HIT_PICTURE && (n >= 2 || pz.on)) {
                if (!pz.on) {
                    picture_touch(d, PT_CANCEL, x, y);
                }
                if (n >= 2) {
                    pinch(d, &pz, p);
                }
            } else if (start == DSI_HIT_PICTURE) {
                picture_touch(d, PT_MOVE, x, y);
            } else if (start == DSI_HIT_BRIGHT) {
                const int b = dsi_bright_at(x);
                if (b != d->bright_drag) {
                    d->bright_drag = b;
                    d->touch_gen++;
                    kvm_display_wake_now();
                }
            }
        } else if (!down && was_down) {
            if (start == DSI_HIT_PICTURE) {
                /* Let go where the finger was last seen: the GT911 reports
                   no point once it is up. */
                picture_touch(d, PT_UP, last_x, last_y);
            } else if (start == DSI_HIT_BRIGHT) {
                kvm_setting_set_int("disp_bright", d->bright_drag);
                d->bright_drag = -1;
            } else if (d->key_held) {
                key_up(d, start >= DSI_HIT_KB0);
            } else if (!woke_only && start != DSI_HIT_NONE) {
                act(d, start);
            }
            pz.on = false;
            d->pressed = DSI_HIT_NONE;
            start = DSI_HIT_NONE;
            unlocking = false;
            d->touch_gen++;
            kvm_display_wake_now();
        }
        if (down) {
            d->touched_us = now;
        }
        was_down = down;
        last_x = x;
        last_y = y;
        vTaskDelay(pdMS_TO_TICKS(TOUCH_POLL_MS));
    }
    /* Nothing stays held on the target when the screen goes away. */
    key_up(d, true);
    if (d->abs_down) {
        usb_hid_mouse_abs(0, 0, 0, 0, 0); /* no move: only the button up */
        d->abs_down = false;
    }
    d->touch_task = NULL;
    vTaskDelete(NULL);
}

/* The GT911 sits on the capture chip's I2C bus, at one of its two addresses. */
static esp_lcd_touch_handle_t touch_init(void)
{
    i2c_master_bus_handle_t bus = capture_i2c_bus();
    if (!bus) {
        return NULL;
    }
    uint8_t addr = 0;
    if (i2c_master_probe(bus, ESP_LCD_TOUCH_IO_I2C_GT911_ADDRESS, 50) == ESP_OK) {
        addr = ESP_LCD_TOUCH_IO_I2C_GT911_ADDRESS;
    } else if (i2c_master_probe(bus, ESP_LCD_TOUCH_IO_I2C_GT911_ADDRESS_BACKUP, 50) == ESP_OK) {
        addr = ESP_LCD_TOUCH_IO_I2C_GT911_ADDRESS_BACKUP;
    } else {
        ESP_LOGW(TAG, "no GT911 touch on the capture I2C bus");
        return NULL;
    }
    esp_lcd_panel_io_i2c_config_t ioc = ESP_LCD_TOUCH_IO_I2C_GT911_CONFIG();
    ioc.dev_addr = addr;
    ioc.scl_speed_hz = 100000;
    esp_lcd_panel_io_handle_t io;
    if (esp_lcd_new_panel_io_i2c(bus, &ioc, &io) != ESP_OK) {
        return NULL;
    }
    esp_lcd_touch_io_gt911_config_t gc = {.dev_addr = addr};
    const esp_lcd_touch_config_t tc = {
        .x_max = W,
        .y_max = H,
        .rst_gpio_num = -1,
        .int_gpio_num = -1,
        /* dsi_attach sets the mirrors for the way the panel is turned. */
        .driver_data = &gc,
    };
    esp_lcd_touch_handle_t t = NULL;
    if (esp_lcd_touch_new_i2c_gt911(io, &tc, &t) != ESP_OK) {
        esp_lcd_panel_io_del(io);
        ESP_LOGW(TAG, "GT911 did not start");
        return NULL;
    }
    ESP_LOGI(TAG, "GT911 touch at 0x%02x", addr);
    return t;
}

/* -------------------------------------------------------------- the panel */

static bool IRAM_ATTR on_frame_done(esp_lcd_panel_handle_t panel, esp_lcd_dpi_panel_event_data_t *e, void *user)
{
    (void)panel;
    (void)e;
    BaseType_t woken = pdFALSE;
    xSemaphoreGiveFromISR((SemaphoreHandle_t)user, &woken);
    return woken == pdTRUE;
}

static esp_err_t panel_make(int rst, SemaphoreHandle_t frame_done)
{
    if (s_panel) {
        return ESP_OK;
    }
    esp_err_t err = ESP_OK;
    if (!s_ldo) {
        const esp_ldo_channel_config_t lc = {.chan_id = LDO_CHAN, .voltage_mv = LDO_MV};
        err = esp_ldo_acquire_channel(&lc, &s_ldo);
        if (err != ESP_OK) {
            ESP_LOGW(TAG, "LDO %d: %s", LDO_CHAN, esp_err_to_name(err));
            return err;
        }
    }
    esp_lcd_dsi_bus_handle_t dsi;
    const esp_lcd_dsi_bus_config_t bus = EK79007_PANEL_BUS_DSI_2CH_CONFIG();
    err = esp_lcd_new_dsi_bus(&bus, &dsi);
    if (err != ESP_OK) {
        return err;
    }
    esp_lcd_panel_io_handle_t dbi;
    const esp_lcd_dbi_io_config_t dc = EK79007_PANEL_IO_DBI_CONFIG();
    err = esp_lcd_new_panel_io_dbi(dsi, &dc, &dbi);
    if (err != ESP_OK) {
        esp_lcd_del_dsi_bus(dsi);
        return err;
    }
    esp_lcd_dpi_panel_config_t dpi = EK79007_1024_600_PANEL_60HZ_CONFIG_CF(LCD_COLOR_FMT_RGB565);
    dpi.dpi_clock_freq_mhz = DPI_MHZ;
    dpi.num_fbs = 2; /* draw into one while the other is shown */
    ek79007_vendor_config_t vc = {
        .mipi_config = {.dsi_bus = dsi, .dpi_config = &dpi, .lane_num = 2},
    };
    const esp_lcd_panel_dev_config_t pc = {
        .reset_gpio_num = rst,
        .rgb_ele_order = LCD_RGB_ELEMENT_ORDER_RGB,
        .bits_per_pixel = 16,
        .vendor_config = &vc,
    };
    esp_lcd_panel_handle_t p = NULL;
    err = esp_lcd_new_panel_ek79007(dbi, &pc, &p);
    if (err != ESP_OK) {
        esp_lcd_panel_io_del(dbi);
        esp_lcd_del_dsi_bus(dsi);
        return err;
    }
    err = esp_lcd_panel_reset(p);
    if (err == ESP_OK) {
        err = esp_lcd_panel_init(p);
    }
    if (err == ESP_OK) {
        /* The driver's set-up wakes the panel but leaves display on to the
           reset; a restart turns the display off (panel_off_for_restart), and
           a panel whose reset line is not wired keeps that. */
        err = esp_lcd_panel_io_tx_param(dbi, 0x29, NULL, 0);
    }
    if (err == ESP_OK) {
        err = esp_lcd_dpi_panel_get_frame_buffer(p, 2, (void **)&s_fbs[0], (void **)&s_fbs[1]);
    }
    if (err == ESP_OK) {
        const esp_lcd_dpi_panel_event_callbacks_t cbs = {.on_frame_buf_complete = on_frame_done};
        err = esp_lcd_dpi_panel_register_event_callbacks(p, &cbs, frame_done);
    }
    if (err != ESP_OK) {
        /* Deleting a DPI panel that once ran is the crash this file keeps
           away from, so a panel that failed half way stays as it is. */
        ESP_LOGW(TAG, "panel did not come up: %s", esp_err_to_name(err));
        return err;
    }
    s_panel = p;
    s_dbi = dbi;
    ESP_LOGI(TAG, "panel up: 1024x600 RGB565 at %d MHz", DPI_MHZ);
    return ESP_OK;
}

/* The panel's DMA shares one interrupt with the capture's DMA ("dw_gdma0"),
   and a shared interrupt lives on one core: the capture took it on core 0.
   Made from the display task on core 1, the panel fails with "alloc
   interrupt failed", so it is made by a short task on core 0. */
typedef struct {
    int rst;
    SemaphoreHandle_t frame_done;
    TaskHandle_t caller;
    esp_err_t err;
} make_job_t;

static void make_task(void *arg)
{
    make_job_t *job = arg;
    job->err = panel_make(job->rst, job->frame_done);
    xTaskNotifyGive(job->caller);
    vTaskDelete(NULL);
}

static esp_err_t panel_make_core0(int rst, SemaphoreHandle_t frame_done)
{
    if (s_panel) {
        return ESP_OK;
    }
    make_job_t job = {.rst = rst, .frame_done = frame_done, .caller = xTaskGetCurrentTaskHandle(),
                      .err = ESP_FAIL};
    if (xTaskCreatePinnedToCore(make_task, "kvm_dsi_mk", 4096, &job, tskIDLE_PRIORITY + 2, NULL, 0) != pdPASS) {
        return ESP_ERR_NO_MEM;
    }
    ulTaskNotifyTake(pdTRUE, portMAX_DELAY);
    return job.err;
}

/* A panel left without a picture shows bright white, and a restart stops
   the picture at once while the backlight pin floats until the next start
   drives it. So before a restart the panel is told to stop showing anything
   (display off, then sleep): it stays dark until the next start sets it up,
   and the backlight comes on again only with the first frame drawn. */
static void panel_off_for_restart(void)
{
    const dsi_t *d = s_dsi;
    if (d && d->bl_pin >= 0) {
        if (d->bl_ready) {
            ledc_stop(LEDC_LOW_SPEED_MODE, BL_CHANNEL, 0);
        }
        gpio_set_direction(d->bl_pin, GPIO_MODE_OUTPUT);
        gpio_set_level(d->bl_pin, 0);
    }
    if (s_dbi) {
        esp_lcd_panel_io_tx_param(s_dbi, 0x28, NULL, 0); /* display off */
        esp_lcd_panel_io_tx_param(s_dbi, 0x10, NULL, 0); /* sleep in */
        vTaskDelay(pdMS_TO_TICKS(120)); /* sleep-in wants this long */
    }
}

static void backlight_set(dsi_t *d, int pct)
{
    if (d->bl_pin < 0) {
        return;
    }
    pct = pct < 0 ? 0 : pct > 100 ? 100 : pct;
    if (!d->bl_ready) {
        const ledc_timer_config_t t = {.speed_mode = LEDC_LOW_SPEED_MODE, .duty_resolution = BL_BITS,
                                       .timer_num = BL_TIMER, .freq_hz = 20000, .clk_cfg = LEDC_AUTO_CLK};
        const ledc_channel_config_t c = {.gpio_num = d->bl_pin, .speed_mode = LEDC_LOW_SPEED_MODE,
                                         .channel = BL_CHANNEL, .timer_sel = BL_TIMER, .duty = 0};
        if (ledc_timer_config(&t) != ESP_OK || ledc_channel_config(&c) != ESP_OK) {
            /* No PWM: plain on or off. */
            gpio_set_direction(d->bl_pin, GPIO_MODE_OUTPUT);
            gpio_set_level(d->bl_pin, pct > 0);
            return;
        }
        d->bl_ready = true;
    }
    ledc_set_duty(LEDC_LOW_SPEED_MODE, BL_CHANNEL, (uint32_t)(((1u << BL_BITS) - 1) * pct / 100));
    ledc_update_duty(LEDC_LOW_SPEED_MODE, BL_CHANNEL);
}

/* Show the buffer just drawn, and wait until the panel has let go of the
   other one, so the next drawing does not tear. */
static void present(dsi_t *d)
{
    esp_lcd_panel_draw_bitmap(s_panel, 0, 0, W, H, d->fb[d->back]);
    (void)xSemaphoreTake(d->frame_done, 0);
    (void)xSemaphoreTake(d->frame_done, pdMS_TO_TICKS(100));
    d->back ^= 1;
}

/* ----------------------------------------------------------- the driver */

/* The card, the recorder and Tailscale take locks of their own: ask them now
   and then, not on every frame. */
static void extras(dsi_t *d)
{
    const int64_t now = esp_timer_get_time();
    if (d->extras_at && now - d->extras_at < (int64_t)EXTRAS_MS * 1000) {
        return;
    }
    d->extras_at = now;
    kvm_storage_status(&d->sd);
    kvm_record_status(&d->rec);
    kvm_ts_status(&d->ts);
}

typedef struct {
    dsi_t *d;
} media_list_t;

static void media_add(const char *name, uint64_t size, void *ctx)
{
    dsi_t *d = ((media_list_t *)ctx)->d;
    if (d->media_n >= DSI_MEDIA_MAX) {
        return;
    }
    dsi_media_t *m = &d->media[d->media_n++];
    snprintf(m->name, sizeof(m->name), "%.*s", (int)sizeof(m->name) - 1, name);
    m->mb = (uint32_t)(size / (1024 * 1024));
    m->cdrom = kvm_storage_image_is_cdrom(name);
}

/* Eject first, then the rescue image, then the card's files. */
static void media_list(dsi_t *d)
{
    const int64_t now = esp_timer_get_time();
    if (!d->media || (!d->media_stale && now - d->media_at < (int64_t)EXTRAS_MS * 1000)) {
        return;
    }
    d->media_stale = false;
    d->media_at = now;
    d->media_n = 0;
    if (!kvm_setting_bool("msc_enable")) {
        return;
    }
    d->media[d->media_n++] = (dsi_media_t){.name = ""};
    kvm_rescue_t r;
    kvm_storage_rescue_status(&r);
    if (r.has_image) {
        d->media[d->media_n++] = (dsi_media_t){.name = "@rescue"};
    }
    media_list_t ctx = {d};
    (void)kvm_storage_list_images(media_add, &ctx);
}

static void view(dsi_t *d, const kvm_display_status_t *st, dsi_view_t *v)
{
    memset(v, 0, sizeof(*v));
    v->st = st;
    v->tab = d->tab;
    v->pressed = d->pressed;
    if (d->armed && esp_timer_get_time() >= d->armed_until) {
        d->armed = DSI_HIT_NONE;
    }
    v->armed = d->armed;

    time_t now = time(NULL);
    struct tm tm;
    localtime_r(&now, &tm);
    if (tm.tm_year >= 2024 - 1900) {
        strftime(v->clock, sizeof(v->clock), "%H:%M", &tm);
    }

    kvm_atx_status_t atx;
    kvm_atx_status(&atx);
    v->atx = atx.enabled;
    v->atx_led = atx.have_led;
    v->atx_on = atx.power_on;
    const char *mac = kvm_setting_str("pwr_wol_mac");
    v->wol = mac && mac[0];
    kvm_kvmsw_status_t sw;
    kvm_kvmsw_status(&sw);
    v->sw = sw.enabled;
    v->sw_ports = sw.ports;
    v->sw_port = sw.port;
    v->sw_busy = sw.busy;
    bool eth_up = false;
    kvm_eth_link(&eth_up, &v->eth_mbps);

    extras(d);
    v->sd = d->sd.mounted;
    v->sd_total = d->sd.total_bytes;
    v->sd_free = d->sd.free_bytes;
    v->rec = d->rec.recording;
    v->rec_s = d->rec.seconds;
    v->rec_event = d->rec.event;
    v->dashcam = d->rec.dashcam;
    v->ts_enabled = d->ts.enabled;
    snprintf(v->ts_name, sizeof(v->ts_name), "%.*s", (int)sizeof(v->ts_name) - 1, d->ts.name);
    v->usb_ready = usb_hid_ready();
    v->pointer_rel = usb_hid_pointer_relative();

    v->kbd = d->kbd;
    v->kb_fn = d->kb_fn;
    v->kb_mods = d->kb_mods;
    v->caps = (usb_hid_leds() & USB_HID_LED_CAPS_LOCK) != 0;
    v->zoom = d->zoom;
    v->locked = d->locked;
    v->paused = d->paused;
    v->alert = st->alert_seq && st->alert_seq != d->alert_closed;
    v->bright = d->bright_drag >= 0 ? d->bright_drag : (int)kvm_setting_int("disp_bright");
    v->bright_now = kvm_display_brightness();
    v->night = (int)kvm_setting_int("disp_night");
    v->night_from = (int)kvm_setting_int("disp_night_from");
    v->night_to = (int)kvm_setting_int("disp_night_to");
    v->lock_on = kvm_setting_bool("disp_lock");

    if (d->tab == DSI_TAB_MEDIA) {
        media_list(d);
        v->media = d->media;
        v->media_n = d->media_n;
        v->media_page = d->media_page;
        v->media_on = kvm_setting_bool("msc_enable");
        snprintf(v->media_in, sizeof(v->media_in), "%.*s", (int)sizeof(v->media_in) - 1,
                 kvm_setting_str("msc_image"));
    }
}

/* The backlight as it should be now: the slider while it is dragged. */
static int brightness(const dsi_t *d)
{
    return d->bright_drag >= 0 ? d->bright_drag : kvm_display_brightness();
}

static esp_err_t dsi_attach(void **ctx)
{
    dsi_t *d = s_dsi;
    if (!d) {
        d = heap_caps_calloc(1, sizeof(*d), MALLOC_CAP_SPIRAM);
        if (!d) {
            return ESP_ERR_NO_MEM;
        }
        d->frame_done = xSemaphoreCreateBinary();
        d->media = heap_caps_calloc(DSI_MEDIA_MAX, sizeof(dsi_media_t), MALLOC_CAP_SPIRAM);
        if (!d->frame_done || !d->media) {
            if (d->frame_done) {
                vSemaphoreDelete(d->frame_done);
            }
            heap_caps_free(d->media);
            heap_caps_free(d);
            return ESP_ERR_NO_MEM;
        }
        s_dsi = d;
    }
    d->bl_pin = (int)kvm_setting_int("disp_bl");
    if (d->bl_pin >= 0 && !d->bl_ready) {
        /* Dark until the first frame: the pin floats from power-on. */
        gpio_hold_dis(d->bl_pin);
        const gpio_config_t io = {.pin_bit_mask = 1ULL << d->bl_pin, .mode = GPIO_MODE_OUTPUT};
        gpio_config(&io);
        gpio_set_level(d->bl_pin, 0);
    }
    const esp_err_t err = panel_make_core0((int)kvm_setting_int("disp_rst"), d->frame_done);
    if (err != ESP_OK) {
        return err == ESP_ERR_NO_MEM ? err : ESP_FAIL; /* "not ready": NOT_FOUND reads as a missing OLED */
    }
    /* Upside down is drawn turned: the panel's own scan flags do nothing
       in video mode. A turn re-attaches, and every buffer is drawn anew. */
    const bool flip = kvm_setting_bool("disp_rotate_180");
    dsi_set_turned(flip);
    d->turned = flip;
    d->fb[0] = s_fbs[0];
    d->fb[1] = s_fbs[1];
    d->back = 1;
    d->tab = DSI_TAB_STATUS;
    d->pressed = DSI_HIT_NONE;
    d->armed = DSI_HIT_NONE;
    d->asleep = false;
    d->kbd = d->kb_fn = false;
    d->paused = false;
    d->kb_mods = 0;
    d->zoom = DSI_ZOOM_ONE;
    d->zoom_cx = d->zoom_cy = KVM_DISP_AREA_ONE / 2;
    d->bright_drag = -1;
    d->locked = kvm_setting_bool("disp_lock");
    d->touched_us = esp_timer_get_time();
    d->extras_at = 0;
    d->pic_at_us = 0;
    d->pic_box = (dsi_box_t){0, 0, 0, 0};
    memset(d->buf, 0, sizeof(d->buf));
    memset(&d->shown, 0, sizeof(d->shown));
    memset(&d->shown_st, 0, sizeof(d->shown_st));
    d->shown.st = &d->shown_st;
    d->shown_at_us = 0;
    d->gen = 1; /* neither buffer holds it */
    d->render_at_us = 0;

    if (!d->touch) {
        d->touch = touch_init();
    }
    if (d->touch) {
        /* The touch layer reads upside down on an upright panel. */
        esp_lcd_touch_set_mirror_x(d->touch, !flip);
        esp_lcd_touch_set_mirror_y(d->touch, !flip);
    }
    if (d->touch && !d->touch_task) {
        d->stop_touch = false;
        TaskHandle_t t = NULL;
        if (xTaskCreatePinnedToCore(touch_task, "kvm_touch", 5120, d, tskIDLE_PRIORITY + 3, &t, 1) == pdPASS) {
            d->touch_task = t;
        }
    }
    static bool hooked;
    if (!hooked) {
        hooked = esp_register_shutdown_handler(panel_off_for_restart) == ESP_OK;
    }
    /* The backlight comes on with the first frame, in dsi_render. */
    *ctx = d;
    return ESP_OK;
}

/* A new snapshot of what the screen shows: once a second, and at once when
   a touch or the picture's state changes what is on it. */
static bool snapshot_due(const dsi_t *d, const dsi_view_t *v, const kvm_display_status_t *st, int64_t now)
{
    const dsi_view_t *o = &d->shown;
    const kvm_display_status_t *os = &d->shown_st;
    return !d->shown_at_us || now - d->shown_at_us >= (int64_t)SHEET_MS * 1000 || v->tab != o->tab ||
           d->touch_gen != d->shown_touch_gen || strcmp(st->update_to, os->update_to) ||
           st->alert_seq != os->alert_seq ||
           v->pressed != o->pressed || v->armed != o->armed || strcmp(st->notice, os->notice) ||
           strcmp(st->notice_detail, os->notice_detail) || st->notice_pct != os->notice_pct ||
           st->ap_mode != os->ap_mode || st->video_signal != os->video_signal || st->hres != os->hres ||
           st->vres != os->vres || v->caps != o->caps;
}

typedef struct {
    dsi_t *d;
    dsi_view_t *v;
    bool whole; /* the buffer is behind: draw all of it */
    bool done;
    dsi_box_t box; /* where the picture went */
} draw_job_t;

/* Draws with the picture where the capture left it: the full-size one is a
   megabyte, and a copy of it would not fit beside the frame buffers. */
static void draw_with(const uint16_t *px, int w, int h, void *ctx)
{
    draw_job_t *j = ctx;
    uint16_t *fb = j->d->fb[j->d->back];
    j->v->zoom = j->d->zoom; /* the label follows a pinch between snapshots */
    if (!px) {
        /* Already in place: asked for ahead, into this buffer at j->box. */
        if (dsi_screen(j->v) == DSI_TAB_PICTURE) {
            dsi_overlay(fb, j->v, &j->box);
        }
    } else if (!j->whole && w == j->box.w && h == j->box.h) {
        dsi_blit(fb, &j->box, px, w);
        if (dsi_screen(j->v) == DSI_TAB_PICTURE) {
            dsi_overlay(fb, j->v, &j->box);
        }
    } else {
        j->v->pic = px;
        j->v->pic_w = w;
        j->v->pic_h = h;
        j->v->pic_stride = w;
        j->v->pic_age_s = 0;
        dsi_draw(fb, j->v, &j->box);
        j->whole = true;
    }
    j->done = true;
}

/* How often the picture on @p screen is drawn again, in ms. */
static int64_t picture_ms(const dsi_t *d, int screen)
{
    const bool watched = d->shown_st.viewers > 0;
    return screen == DSI_TAB_PICTURE ? (watched ? PICTURE_WATCHED_MS : PICTURE_MS)
                                     : (watched ? THUMB_WATCHED_MS : THUMB_MS);
}

/* Give the picture asked for ahead back unused. Before anything draws into
   its buffer: the PPA may be writing there. */
static void pre_drop(dsi_t *d)
{
    if (d->pre_out) {
        (void)kvm_display_picture_take(0, NULL, NULL);
        d->pre_out = false;
    }
}

/* Right after a frame is shown: ask for the next picture, into the buffer
   that will be drawn next, where the picture sits in it now. The wait for a
   captured frame and the PPA then run while this task sleeps, and the next
   frame only has to show it. A buffer that is behind gets the shown one
   first: the copy is made now rather than at the next frame. */
static void pre_ask(dsi_t *d, int screen, int rw, int rh, const kvm_disp_area_t *area)
{
    const int back = d->back, front = back ^ 1;
    if (picture_ms(d, screen) > PICTURE_WATCHED_MS) {
        return; /* a picture asked for a second ahead would be a second old */
    }
    if (d->buf[back].gen != d->gen || d->buf[back].screen != screen) {
        if (d->buf[front].gen != d->gen || d->buf[front].screen != screen) {
            return;
        }
        memcpy(d->fb[back], d->fb[front], (size_t)W * H * 2u);
        d->buf[back] = d->buf[front];
    }
    const dsi_box_t b = d->buf[back].pic;
    if (!b.w || !b.h) {
        return;
    }
    const kvm_disp_dst_t dst = {.buf = d->fb[back], .len = (size_t)W * H * 2u, .stride = W, .rows = H,
                                .x = b.x, .y = b.y, .w = b.w, .h = b.h, .turned = d->turned};
    if (kvm_display_picture_ask(rw, rh, area, &dst) == ESP_OK) {
        d->pre_out = true;
        d->pre_back = back;
        d->pre_screen = screen;
        d->pre_gen = d->gen;
        d->pre_box = b;
        d->pre_area = *area;
    }
}

static esp_err_t dsi_render(void *ctx, const kvm_display_status_t *st)
{
    dsi_t *d = ctx;
    const int64_t now = esp_timer_get_time();
    d->render_at_us = now;
    dsi_view_t cur;
    view(d, st, &cur);
    if (snapshot_due(d, &cur, st, now)) {
        d->shown_st = *st;
        cur.st = &d->shown_st;
        d->shown = cur;
        d->shown_at_us = now;
        d->shown_touch_gen = d->touch_gen;
        d->gen++;
    }
    dsi_view_t v = d->shown;
    const int screen = dsi_screen(&v);
    const int back = d->back, front = back ^ 1;
    const bool pic_screen = v.st->video_signal && (screen == DSI_TAB_STATUS || screen == DSI_TAB_PICTURE);
    const dsi_box_t held = d->buf[back].pic;
    const bool use_pre = d->pre_out && pic_screen && !d->paused && d->pre_back == back &&
                         d->pre_screen == screen && d->pre_gen == d->gen && d->buf[back].gen == d->gen &&
                         d->buf[back].screen == screen && held.x == d->pre_box.x && held.y == d->pre_box.y &&
                         held.w == d->pre_box.w && held.h == d->pre_box.h;
    if (!use_pre) {
        pre_drop(d);
    }
    if ((d->buf[back].gen != d->gen || d->buf[back].screen != screen) && d->buf[front].gen == d->gen &&
        d->buf[front].screen == screen) {
        /* The other buffer has this snapshot already: a copy is a fifth of
           the time of drawing it again. */
        memcpy(d->fb[back], d->fb[front], (size_t)W * H * 2u);
        d->buf[back] = d->buf[front];
    }
    draw_job_t j = {.d = d, .v = &v, .whole = d->buf[back].gen != d->gen || d->buf[back].screen != screen,
                    .box = d->buf[back].pic};

    const bool full = screen == DSI_TAB_PICTURE;
    int rw = DSI_THUMB_W, rh = DSI_THUMB_H;
    kvm_disp_area_t area = {0, 0, KVM_DISP_AREA_ONE, KVM_DISP_AREA_ONE};
    if (pic_screen && full) {
        dsi_pic_room(&v, &rw, &rh);
        d->room_w = rw;
        d->room_h = rh;
        area = zoom_area(d);
    }
    if (pic_screen) {
        /* Paused: no capture read at all, the picture on the glass stays.
           Only a frame that is drawn again for something else takes the old
           picture along, and one that fits nowhere says paused. */
        esp_err_t err;
        if (d->paused) {
            err = ESP_ERR_INVALID_STATE;
        } else if (use_pre) {
            d->pre_out = false;
            err = kvm_display_picture_take(120, draw_with, &j);
            if (err == ESP_OK) {
                area = d->pre_area; /* the zoom it was taken at */
            }
        } else {
            err = kvm_display_picture_use(rw, rh, &area, draw_with, &j);
        }
        if (!d->paused) {
            d->pic_err = err;
        }
        if (err == ESP_OK) {
            d->pic_area = area;
            d->pic_at_us = esp_timer_get_time();
        } else if (d->paused && !j.whole) {
            /* nothing new to show */
        } else if (d->buf[front].screen == screen && d->buf[front].pic.w && d->buf[front].pic.w <= rw &&
                   d->buf[front].pic.h <= rh) {
            /* No new frame in time: the last one is still on the glass, in
               the other buffer. */
            const dsi_box_t f = d->buf[front].pic;
            int stride;
            const uint16_t *old = dsi_at(d->fb[front], f.x, f.y, &stride);
            if (!j.whole && f.w == j.box.w && f.h == j.box.h) {
                dsi_blit(d->fb[back], &j.box, old, stride);
                if (screen == DSI_TAB_PICTURE) {
                    v.zoom = d->zoom;
                    dsi_overlay(d->fb[back], &v, &j.box);
                }
            } else {
                v.pic = old;
                v.pic_w = f.w;
                v.pic_h = f.h;
                v.pic_stride = stride;
                v.pic_age_s = d->pic_at_us ? (int)((esp_timer_get_time() - d->pic_at_us) / 1000000) : 0;
                v.pic_err = d->pic_err;
                dsi_draw(d->fb[back], &v, &j.box);
                j.whole = true;
            }
            j.done = true;
        }
    } else {
        d->pic_at_us = 0;
    }
    if (!j.done && j.whole) {
        v.pic_err = d->pic_err;
        dsi_draw(d->fb[back], &v, &j.box);
    }
    if (!j.whole && !j.done) {
        return ESP_OK; /* nothing new: the other buffer may hold an older picture */
    }
    if (j.whole) {
        d->buf[back].gen = d->gen;
        d->buf[back].screen = screen;
        d->buf[back].pic = j.box;
    }
    present(d);
    d->pic_box = j.box;
    if (pic_screen && !d->paused) {
        pre_ask(d, screen, rw, rh, &area);
    }
    backlight_set(d, brightness(d));
    return ESP_OK;
}

static uint32_t dsi_next_render_ms(void *ctx)
{
    dsi_t *d = ctx;
    /* From the start of the last render: drawing takes a good part of it. */
    const int screen = dsi_screen(&d->shown);
    const bool pic = d->shown_st.video_signal && !d->paused &&
                     (screen == DSI_TAB_STATUS || screen == DSI_TAB_PICTURE);
    uint32_t ms = 0;
    if (pic) {
        const int64_t spent = (esp_timer_get_time() - d->render_at_us) / 1000;
        const int64_t left = picture_ms(d, screen) - spent;
        ms = left < 1 ? 1 : (uint32_t)left;
    }
    /* "Tap again" goes back by itself. */
    if (d->armed) {
        const int64_t left = (d->armed_until - esp_timer_get_time()) / 1000;
        const uint32_t a = left <= 0 ? 10 : (uint32_t)left;
        ms = ms && ms < a ? ms : a;
    }
    return ms;
}

static void dsi_sleep(void *ctx, bool asleep)
{
    dsi_t *d = ctx;
    if (asleep) {
        pre_drop(d);
    }
    d->asleep = asleep;
    if (asleep && kvm_setting_bool("disp_lock")) {
        d->locked = true;
        d->touch_gen++;
    }
    backlight_set(d, asleep ? 0 : brightness(d));
}

static void dsi_detach(void *ctx)
{
    dsi_t *d = ctx;
    pre_drop(d);
    /* The panel and the touch stay (see the file header): stop the touch
       task, go dark and blank. */
    d->stop_touch = true;
    /* Up to 10 s: a tap may be in the middle of an action, such as a power
       button press. A task still running here would block the next attach
       from starting a new one. */
    for (int i = 0; i < 10000 / TOUCH_POLL_MS && d->touch_task; i++) {
        vTaskDelay(pdMS_TO_TICKS(TOUCH_POLL_MS));
    }
    backlight_set(d, 0);
    for (int i = 0; i < 2; i++) {
        memset(d->fb[d->back], 0, (size_t)W * H * 2);
        present(d);
    }
}

const kvm_display_driver_t kvm_display_dsi_ek79007 = {
    .name = "ek79007",
    .label = "EK79007 1024x600 DSI",
    .attach = dsi_attach,
    .render = dsi_render,
    .detach = dsi_detach,
    .next_render_ms = dsi_next_render_ms,
    .sleep = dsi_sleep,
    .offers_updates = true,
};
