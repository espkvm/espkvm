/*
 * SPDX-FileCopyrightText: 2026 Evgenij Spitsyn and ESP-KVM contributors
 * SPDX-License-Identifier: Apache-2.0
 *
 * Draws the large status screen in the house style of the site's drawing
 * sheets: a dark sheet with a grid, a title block, orange for what matters.
 * See dsi_view.h.
 */
#include "dsi_view.h"

#include <stdio.h>
#include <string.h>

#include "fonts.h"
#include "qrcode.h"

#define W DSI_W
#define H DSI_H

#define RGB(r, g, b) ((uint16_t)((((r) & 0xf8) << 8) | (((g) & 0xfc) << 3) | ((b) >> 3)))
#define C_BG RGB(0x0e, 0x11, 0x16)
#define C_G1 RGB(0x14, 0x1a, 0x21)
#define C_G2 RGB(0x1c, 0x23, 0x2c)
#define C_LINE RGB(0x2a, 0x31, 0x3c)
#define C_FG RGB(0xe6, 0xed, 0xf3)
#define C_MUT RGB(0x9a, 0xa7, 0xb4)
#define C_DIM RGB(0x4a, 0x55, 0x62)
#define C_ACC RGB(0xff, 0x8c, 0x1a)
#define C_ACC_BG RGB(0x2a, 0x1a, 0x08)
#define C_OK RGB(0x46, 0xc1, 0x7c)
#define C_BAD RGB(0xe5, 0x53, 0x4b)
#define C_CARD RGB(0x0a, 0x0d, 0x12)
#define C_WHITE RGB(0xff, 0xff, 0xff)

static const char *const k_tab_names[DSI_TAB_COUNT] = {"Status", "Picture", "QR code", "Device"};

/* The layout, fixed. */
static const dsi_box_t k_thumb = {24, 70, DSI_THUMB_W, DSI_THUMB_H};
#define PORT_X 568
#define CTRL_Y 444 /* the target's buttons and the switch */
#define PORT_W 100
#define PORT_GAP 10
/* The bar along the bottom, the same on every tab: the tabs, then keys for
   the target on the picture tab, the sheet's title on the others. */
#define BAR_Y (DSI_PIC_H + 4)
#define BAR_H 36
#define PIC_TAB_Y BAR_Y
#define PIC_TAB_H BAR_H
#define PIC_TAB_W 88
#define STRIP_X 400
#define STRIP_GAP 4
/* The keyboard: rows of 60 quarter keys, a quarter 16 px. */
#define KB_Y (DSI_PIC_H - DSI_KB_H)
#define KB_X 32
#define KB_Q 16
#define KB_ROW 48
#define KB_KEY_H 44
/* The device tab's slider. */
#define SLIDER_X 24
#define SLIDER_W 520
#define SLIDER_Y 112
#define SLIDER_H 56

static uint16_t *s_fb;
/* Upside down: x and y run from the far corner of the buffer. */
static bool s_turned;

/* ------------------------------------------------------------- primitives */

static void fill(int x, int y, int w, int h, uint16_t c)
{
    if (x < 0) {
        w += x;
        x = 0;
    }
    if (y < 0) {
        h += y;
        y = 0;
    }
    if (x + w > W) {
        w = W - x;
    }
    if (y + h > H) {
        h = H - y;
    }
    if (w <= 0 || h <= 0) {
        return;
    }
    if (s_turned) {
        x = W - x - w;
        y = H - y - h;
    }
    for (int r = 0; r < h; r++) {
        uint16_t *p = s_fb + (y + r) * W + x;
        for (int i = 0; i < w; i++) {
            p[i] = c;
        }
    }
}

/* @p a is 0..16 of @p fg over @p bg. */
static inline uint16_t blend(uint16_t bg, uint16_t fg, int a)
{
    if (a >= 16) {
        return fg;
    }
    if (a <= 0) {
        return bg;
    }
    const int r = (bg >> 11) + ((((fg >> 11) - (bg >> 11)) * a) >> 4);
    const int g = ((bg >> 5) & 0x3f) + (((((fg >> 5) & 0x3f) - ((bg >> 5) & 0x3f)) * a) >> 4);
    const int b = (bg & 0x1f) + ((((fg & 0x1f) - (bg & 0x1f)) * a) >> 4);
    return (uint16_t)((r << 11) | (g << 5) | b);
}

/* How far in row @p row of a box @p h tall starts, with corners of radius r. */
static int corner_inset(int row, int h, int r)
{
    int d = -1;
    if (row < r) {
        d = r - 1 - row;
    } else if (row >= h - r) {
        d = row - (h - r);
    }
    if (d < 0) {
        return 0;
    }
    int i = 0;
    while (i < r && (r - i) * (r - i) + d * d > r * r) {
        i++;
    }
    return i;
}

static void rrect_fill(int x, int y, int w, int h, int r, uint16_t c)
{
    for (int row = 0; row < h; row++) {
        const int in = corner_inset(row, h, r);
        fill(x + in, y + row, w - 2 * in, 1, c);
    }
}

/* A rounded box with an edge @p t thick. */
static void rrect(int x, int y, int w, int h, int r, int t, uint16_t edge, uint16_t inside)
{
    rrect_fill(x, y, w, h, r, edge);
    rrect_fill(x + t, y + t, w - 2 * t, h - 2 * t, r > t ? r - t : 0, inside);
}

static void frame(int x, int y, int w, int h, int t, uint16_t c)
{
    fill(x, y, w, t, c);
    fill(x, y + h - t, w, t, c);
    fill(x, y, t, h, c);
    fill(x + w - t, y, t, h, c);
}

static void dot(int cx, int cy, int r, uint16_t c)
{
    for (int dy = -r; dy <= r; dy++) {
        int dx = 0;
        while ((dx + 1) * (dx + 1) + dy * dy <= r * r) {
            dx++;
        }
        fill(cx - dx, cy + dy, 2 * dx + 1, 1, c);
    }
}

/* An arrow head pointing @p dir (0 left, 1 up, 2 down, 3 right), @p r from its
   middle to the tip. */
static void arrow(int cx, int cy, int r, int dir, uint16_t c)
{
    for (int i = 0; i <= r; i++) {
        const int len = 2 * i + 1;
        if (dir == 0) {
            fill(cx - r / 2 + i, cy - i, 1, len, c);
        } else if (dir == 3) {
            fill(cx + r / 2 - i, cy - i, 1, len, c);
        } else if (dir == 1) {
            fill(cx - i, cy - r / 2 + i, len, 1, c);
        } else {
            fill(cx - i, cy + r / 2 - i, len, 1, c);
        }
    }
}

/* The glyph for the next character of @p s, moving @p s on: UTF-8 for the
   degree sign, '?' for anything else outside ASCII. */
static const dsi_glyph_t *next_glyph(const dsi_font_t *f, const char **s)
{
    const unsigned char c = (unsigned char)**s;
    (*s)++;
    if (c == 0xc2 && (unsigned char)**s == 0xb0) {
        (*s)++;
        return &f->g[DSI_FONT_DEGREE];
    }
    if (c >= 0x80) {
        while (((unsigned char)**s & 0xc0) == 0x80) {
            (*s)++;
        }
        return &f->g['?' - 32];
    }
    return &f->g[(c >= 32 && c < 127 ? c : '?') - 32];
}

static int text_w(const dsi_font_t *f, const char *s)
{
    int w = 0;
    while (*s) {
        w += next_glyph(f, &s)->adv;
    }
    return w;
}

enum { AL_LEFT, AL_CENTRE, AL_RIGHT };

/* Text on the baseline @p y; returns where the pen stopped. A glyph that
   would cross @p max_x and the rest after it are left out. */
static int text_clip(const dsi_font_t *f, int x, int y, const char *s, uint16_t c, int align, int max_x)
{
    if (align == AL_CENTRE) {
        x -= text_w(f, s) / 2;
    } else if (align == AL_RIGHT) {
        x -= text_w(f, s);
    }
    while (*s) {
        const dsi_glyph_t *g = next_glyph(f, &s);
        if (x + g->adv > max_x) {
            break;
        }
        const uint8_t *bits = f->bits + g->off;
        const int stride = (g->w + 1) / 2;
        for (int r = 0; r < g->h; r++) {
            const int py = y - g->top + r;
            if (py < 0 || py >= H) {
                continue;
            }
            uint16_t *row = s_fb + (s_turned ? H - 1 - py : py) * W;
            for (int i = 0; i < g->w; i++) {
                int px = x + g->left + i;
                if (px < 0 || px >= W) {
                    continue;
                }
                if (s_turned) {
                    px = W - 1 - px;
                }
                const uint8_t b = bits[r * stride + i / 2];
                const int a = (i & 1) ? (b & 0x0f) : (b >> 4);
                if (a) {
                    row[px] = blend(row[px], c, a + (a >> 3)); /* 15 reads as 16 */
                }
            }
        }
        x += g->adv;
    }
    return x;
}

static int text(const dsi_font_t *f, int x, int y, const char *s, uint16_t c, int align)
{
    return text_clip(f, x, y, s, c, align, W);
}

/* A negative @p stride: @p src runs backwards (see dsi_at). */
static void blit(int x, int y, const uint16_t *src, int w, int h, int stride)
{
    for (int r = 0; r < h; r++) {
        if (y + r < 0 || y + r >= H) {
            continue;
        }
        const uint16_t *from = src + r * stride;
        if (!s_turned) {
            memcpy(s_fb + (y + r) * W + x, from, (size_t)w * 2);
        } else if (stride < 0) {
            /* From one turned buffer to another: the row is already turned. */
            memcpy(s_fb + (H - 1 - y - r) * W + (W - x - w), from - (w - 1), (size_t)w * 2);
        } else {
            uint16_t *to = s_fb + (H - 1 - y - r) * W + (W - 1 - x);
            for (int i = 0; i < w; i++) {
                to[-i] = from[i];
            }
        }
    }
}

/* The sheet: dark, a fine and a coarse grid, a frame. */
static void sheet(void)
{
    /* Row by row from rows made once: the frame buffer is in PSRAM, where
       a line drawn down the screen costs a cache miss for every pixel. */
    static uint16_t plain[W], turned[W], fine[W], coarse[W];
    if (!plain[0]) {
        /* The rows across are drawn over the lines down. x 0 is no line,
           and C_BG there marks the rows made. */
        for (int x = 0; x < W; x++) {
            plain[x] = x == 0 ? C_BG : x % 100 == 0 ? C_G2 : x % 20 == 0 ? C_G1 : C_BG;
            fine[x] = C_G1;
            coarse[x] = C_G2;
        }
        for (int x = 0; x < W; x++) {
            turned[x] = plain[W - 1 - x];
        }
    }
    for (int y = 0; y < H; y++) {
        const uint16_t *row = y == 0 || y % 20 ? (s_turned ? turned : plain) : y % 100 == 0 ? coarse : fine;
        memcpy(s_fb + (s_turned ? H - 1 - y : y) * W, row, sizeof(plain));
    }
    frame(8, 8, W - 16, H - 16, 1, C_LINE);
}

/* -------------------------------------------------------------- the parts */

/* What the second tap on an armed button does, said plainly: the button
   alone ("Tap again", or an orange "2") does not tell what will happen. */
static bool armed_hint(const dsi_view_t *v, char *buf, size_t cap)
{
    const int a = v->armed;
    if (a == DSI_HIT_NONE) {
        return false;
    }
    if (a == DSI_HIT_POWER) {
        snprintf(buf, cap, "Tap Power again to press it");
    } else if (a == DSI_HIT_RESET) {
        snprintf(buf, cap, "Tap Reset again to reset the machine");
    } else if (a == DSI_HIT_INSTALL) {
        snprintf(buf, cap, "Tap again to install %.31s", v->st->update_to);
    } else if (a == DSI_HIT_REC) {
        snprintf(buf, cap, "Tap again to stop the recording");
    } else if (a >= DSI_HIT_PORT0 && a < DSI_HIT_PORT0 + DSI_MAX_PORTS) {
        snprintf(buf, cap, "Tap %d again to switch to that machine", a - DSI_HIT_PORT0 + 1);
    } else if (a >= DSI_HIT_MEDIA0 && a < DSI_HIT_MEDIA0 + DSI_MEDIA_PAGE) {
        const int i = dsi_media_first(v) + a - DSI_HIT_MEDIA0;
        const char *n = i < v->media_n ? v->media[i].name : "";
        if (!n[0]) {
            snprintf(buf, cap, "Tap Eject again to empty the drive");
        } else {
            snprintf(buf, cap, "Tap again to put in %.48s",
                     strcmp(n, "@rescue") == 0 ? "the rescue image" : n);
        }
    } else if (a >= DSI_HIT_KEY0 && a < DSI_HIT_KEY0 + 16) {
        snprintf(buf, cap, "Tap Ctrl+Alt+Del again to send it");
    } else {
        snprintf(buf, cap, "Tap again to confirm");
    }
    return true;
}

/* In the header between the name and the address: a button waiting for its
   second tap, the lock, or an alert. */
static const dsi_box_t k_pill = {236, 6, 352, 40};

static void header_pill(const dsi_view_t *v)
{
    const dsi_box_t *b = &k_pill;
    char hint[96];
    if (armed_hint(v, hint, sizeof(hint))) {
        rrect(b->x, b->y, b->w, b->h, 8, 2, C_ACC, C_ACC);
        text_clip(&font_m13, b->x + 12, b->y + 25, hint, C_BG, AL_LEFT, b->x + b->w - 12);
        return;
    }
    if (v->locked) {
        rrect(b->x, b->y, b->w, b->h, 8, 2, C_ACC, C_ACC_BG);
        text(&font_m16, b->x + b->w / 2, b->y + 26, "Locked: hold a finger 1 s", C_ACC, AL_CENTRE);
        return;
    }
    if (!v->alert) {
        return;
    }
    const kvm_display_status_t *st = v->st;
    char top[48];
    snprintf(top, sizeof(top), "%s%s%.23s", st->alert_at, st->alert_at[0] ? "  " : "", st->alert_title);
    rrect(b->x, b->y, b->w, b->h, 8, 2, C_ACC, C_ACC_BG);
    text_clip(&font_m13, b->x + 12, b->y + 16, top, C_MUT, AL_LEFT, b->x + b->w - 30);
    text_clip(&font_m13, b->x + 12, b->y + 33, st->alert_body, C_ACC, AL_LEFT, b->x + b->w - 30);
    text(&font_m16, b->x + b->w - 12, b->y + 26, "x", C_ACC, AL_RIGHT); /* tap to close */
}

static void header(const dsi_view_t *v)
{
    const kvm_display_status_t *st = v->st;
    const int y = 20, base = y + 13;
    fill(24, y, 14, 14, C_ACC);
    fill(42, y, 14, 14, blend(C_BG, C_ACC, 9));
    const int x = text(&font_mb18, 66, y + 14, "ESP-KVM", C_FG, AL_LEFT);
    text_clip(&font_m16, x + 16, base, st->hostname, C_MUT, AL_LEFT,
              v->locked || v->alert || v->armed ? k_pill.x - 8 : 480);
    header_pill(v);

    /* From the right edge in: the clock, Tailscale, the link, the address. */
    int r = W - 24;
    if (v->clock[0]) {
        text(&font_m16, r, base, v->clock, C_MUT, AL_RIGHT);
        r -= text_w(&font_m16, v->clock) + 28;
    }
    if (st->ts_ip[0]) {
        r -= text_w(&font_m16, "Tailscale");
        text(&font_m16, r, base, "Tailscale", C_MUT, AL_LEFT);
        dot(r - 12, base - 5, 5, C_OK);
        r -= 32;
    }
    r -= text_w(&font_m16, st->link);
    text(&font_m16, r, base, st->link, C_MUT, AL_LEFT);
    dot(r - 12, base - 5, 5, st->ap_mode ? C_ACC : st->ip[0] ? C_OK : C_BAD);
    r -= 32;
    if (st->ip[0]) {
        text(&font_m16, r, base, st->ip, C_MUT, AL_RIGHT);
    }
    fill(24, y + 28, W - 48, 2, C_LINE);
}

/* The bar along the bottom: the tabs on the left, in the same place on every
   tab, and the sheet's title on the right (on the picture tab, keys). */
static void title_block(const dsi_view_t *v, const char *name)
{
    const kvm_display_status_t *st = v->st;
    fill(24, BAR_Y - 8, W - 48, 1, C_LINE);
    char up[24], buf[96];
    const unsigned s = st->uptime_s;
    if (s >= 86400) {
        snprintf(up, sizeof(up), "%u d %u h", s / 86400, s % 86400 / 3600);
    } else if (s >= 3600) {
        snprintf(up, sizeof(up), "%u h %u m", s / 3600, s % 3600 / 60);
    } else {
        snprintf(up, sizeof(up), "%u m", s / 60);
    }
    const char *ver = st->version[0] == 'v' && st->version[1] == '.' ? st->version + 2 : st->version;
    snprintf(buf, sizeof(buf), "SHEET %s   VER %s   UP %s", name, ver, up);
    text(&font_m13, W - 24, BAR_Y + BAR_H / 2 + 5, buf, C_MUT, AL_RIGHT);
}

static dsi_box_t tab_box(const dsi_view_t *v, int i)
{
    (void)v;
    return (dsi_box_t){(int16_t)(24 + i * (PIC_TAB_W + 6)), BAR_Y, PIC_TAB_W, BAR_H};
}

static void tabs(const dsi_view_t *v)
{
    for (int i = 0; i < DSI_TAB_COUNT; i++) {
        const dsi_box_t b = tab_box(v, i);
        const bool on = v->tab == i || (v->tab == DSI_TAB_MEDIA && i == DSI_TAB_STATUS);
        const bool down = v->pressed == DSI_HIT_TAB0 + i;
        rrect(b.x, b.y, b.w, b.h, 6, 2, on ? C_ACC : C_LINE, on || down ? C_G2 : C_BG);
        text(&font_m16, b.x + b.w / 2, b.y + b.h / 2 + 6, k_tab_names[i], on ? C_FG : C_MUT, AL_CENTRE);
        if (i == DSI_TAB_DEVICE && v->st->update_to[0]) {
            dot(b.x + b.w - 10, b.y + 10, 4, C_ACC); /* a release to install */
        }
    }
}

/* Locked (disp_lock): says how to get in. */

static void card(int x, int y, int w, int h, const char *label, const char *value, const char *sub,
                 uint16_t vc)
{
    rrect(x, y, w, h, 4, 2, C_LINE, C_CARD);
    text(&font_m13, x + 14, y + 24, label, C_MUT, AL_LEFT);
    text_clip(&font_sb26, x + 14, y + 56, value, vc, AL_LEFT, x + w - 8);
    text_clip(&font_m13, x + 14, y + h - 12, sub, C_MUT, AL_LEFT, x + w - 8);
}

/* @p hot is orange: the one that matters, or the one selected. @p off is
   greyed out and does nothing. */
static void button(const dsi_view_t *v, const dsi_box_t *b, int hit, const char *label, bool hot, bool off)
{
    const bool down = v->pressed == hit && !off;
    const uint16_t edge = off ? C_LINE : hot ? C_ACC : C_MUT;
    const uint16_t in = down ? C_G2 : hot && !off ? C_ACC_BG : C_CARD;
    rrect(b->x, b->y, b->w, b->h, 6, 2, edge, in);
    text_clip(&font_sb19, b->x + b->w / 2, b->y + b->h / 2 + 7, label, off ? C_DIM : edge, AL_CENTRE,
              b->x + b->w);
}

static dsi_box_t port_box(int i)
{
    return (dsi_box_t){(int16_t)(PORT_X + i * (PORT_W + PORT_GAP)), CTRL_Y, PORT_W, 64};
}

typedef struct {
    dsi_box_t box;
    int hit;
} button_t;

/* The target's buttons, from the left: Power and Reset only when the power
   wires are set up. Wake on LAN stays, greyed out without a MAC. */
static int target_buttons(const dsi_view_t *v, button_t out[3])
{
    int n = 0, x = 24;
    if (v->atx) {
        out[n++] = (button_t){{(int16_t)x, CTRL_Y, 150, 64}, DSI_HIT_POWER};
        x += 162;
        out[n++] = (button_t){{(int16_t)x, CTRL_Y, 150, 64}, DSI_HIT_RESET};
        x += 162;
    }
    out[n++] = (button_t){{(int16_t)x, CTRL_Y, 196, 64}, DSI_HIT_WOL};
    return n;
}

/* The KVM switch's ports, none when it is not set up. */
static int port_count(const dsi_view_t *v)
{
    if (!v->sw) {
        return 0;
    }
    return v->sw_ports < DSI_MAX_PORTS ? v->sw_ports : DSI_MAX_PORTS;
}

/* In whole numbers: a float in printf wants more stack than this task has. */
static void gb(char *out, size_t cap, uint64_t bytes)
{
    const unsigned tenths = (unsigned)((bytes + 50000000u) / 100000000u);
    if (tenths >= 1000) {
        snprintf(out, cap, "%u GB", (tenths + 5) / 10);
    } else {
        snprintf(out, cap, "%u.%u GB", tenths / 10, tenths % 10);
    }
}

/* Under the small picture, right-aligned icons: Record and Screenshot while
   a card takes them (or a recording runs), and Pause. */
#define PB_W 64
#define PB_GAP 8
static int picture_buttons(const dsi_view_t *v, button_t out[3])
{
    if (!v->st->video_signal) {
        return 0;
    }
    const int y = k_thumb.y + k_thumb.h + 10, h = 40;
    int r = k_thumb.x + k_thumb.w, n = 0;
    const int hits[3] = {v->sd || v->rec ? DSI_HIT_REC : DSI_HIT_NONE, v->sd ? DSI_HIT_SD : DSI_HIT_NONE,
                         DSI_HIT_THUMB};
    for (int i = 0; i < 3; i++) {
        if (hits[i] != DSI_HIT_NONE) {
            out[n++] = (button_t){{(int16_t)(r - PB_W), (int16_t)y, PB_W, (int16_t)h}, hits[i]};
            r -= PB_W + PB_GAP;
        }
    }
    return n;
}

/* A button with a drawn sign on it in place of a word. */
static void icon_button(const dsi_view_t *v, const dsi_box_t *b, int hit)
{
    const bool hot = (hit == DSI_HIT_THUMB && v->paused) || (hit == DSI_HIT_REC && v->rec) ||
                     v->armed == hit;
    button(v, b, hit, "", hot, false);
    const uint16_t c = hot ? C_ACC : C_MUT;
    const uint16_t in = v->pressed == hit ? C_G2 : hot ? C_ACC_BG : C_CARD;
    const int cx = b->x + b->w / 2, cy = b->y + b->h / 2;
    if (hit == DSI_HIT_THUMB) {
        if (v->paused) {
            arrow(cx + 2, cy, 10, 3, c); /* play: go on */
        } else {
            fill(cx - 8, cy - 9, 6, 18, c);
            fill(cx + 2, cy - 9, 6, 18, c);
        }
    } else if (hit == DSI_HIT_SD) {
        /* a camera */
        rrect_fill(cx - 15, cy - 8, 30, 20, 4, c);
        fill(cx - 6, cy - 12, 12, 5, c);
        dot(cx, cy + 2, 7, in);
        dot(cx, cy + 2, 4, c);
    } else if (hit == DSI_HIT_REC) {
        if (v->rec) {
            fill(cx - 8, cy - 8, 16, 16, C_BAD); /* stop */
        } else {
            dot(cx, cy, 9, C_BAD);
        }
    }
}

static void thumbnail(const dsi_view_t *v, dsi_box_t *pic_box)
{
    const kvm_display_status_t *st = v->st;
    const dsi_box_t *b = &k_thumb;
    fill(b->x, b->y, b->w, b->h, C_CARD);
    frame(b->x - 2, b->y - 2, b->w + 4, b->h + 4, 2, C_LINE);
    const int cx = b->x + b->w / 2, cy = b->y + b->h / 2;
    if (!st->video_signal) {
        text(&font_sb26, cx, cy, "No signal", C_MUT, AL_CENTRE);
        text(&font_m13, cx, cy + 26, "nothing on the HDMI input", C_MUT, AL_CENTRE);
    } else if (v->pic_w && v->pic_w <= b->w && v->pic_h <= b->h) {
        const int x = b->x + (b->w - v->pic_w) / 2, y = b->y + (b->h - v->pic_h) / 2;
        blit(x, y, v->pic, v->pic_w, v->pic_h, v->pic_stride);
        *pic_box = (dsi_box_t){(int16_t)x, (int16_t)y, (int16_t)v->pic_w, (int16_t)v->pic_h};
    } else if (v->pic_err == ESP_ERR_NOT_SUPPORTED) {
        text(&font_s19, cx, cy, "No picture on this board", C_MUT, AL_CENTRE);
    } else if (v->paused) {
        text(&font_sb26, cx, cy, "Paused", C_MUT, AL_CENTRE);
    }

    char buf[64];
    const int y = b->y + b->h + 30;
    if (st->video_signal && st->hres) {
        snprintf(buf, sizeof(buf), "%ux%u %s %u fps", st->hres, st->vres, st->codec, st->fps);
    } else {
        snprintf(buf, sizeof(buf), "HDMI -   %s", st->codec);
    }
    text(&font_m16, b->x, y, buf, C_MUT, AL_LEFT);
    if (st->video_signal && v->pic_w && v->pic_age_s >= 2 && !v->paused) {
        snprintf(buf, sizeof(buf), "%d s ago", v->pic_age_s);
        text(&font_m13, b->x, y + 20, buf, C_MUT, AL_LEFT);
    }
    button_t pb[3];
    const int n = picture_buttons(v, pb);
    for (int i = 0; i < n; i++) {
        icon_button(v, &pb[i].box, pb[i].hit);
    }
}

static dsi_box_t card_box(int i)
{
    return (dsi_box_t){(int16_t)(568 + (i % 2) * 221), (int16_t)(70 + (i / 2) * 102), 211, 92};
}

static void cards(const dsi_view_t *v)
{
    const kvm_display_status_t *st = v->st;
    const int cx = 568, cy = 70, cw = 211, ch = 92, g = 10;
    char val[40], sub[48];
#define CARD(i, l, vv, ss, col) card(cx + ((i) % 2) * (cw + g), cy + ((i) / 2) * (ch + g), cw, ch, l, vv, ss, col)

    if (!st->ip[0] && !st->ap_mode) {
        snprintf(sub, sizeof(sub), "no address yet");
    } else if (strcmp(st->link, "Ethernet") == 0 && v->eth_mbps) {
        snprintf(sub, sizeof(sub), "%dM, %s", v->eth_mbps, st->ip);
    } else if (st->ssid[0]) {
        snprintf(sub, sizeof(sub), "%s", st->ssid);
    } else {
        snprintf(sub, sizeof(sub), "%s", st->ip);
    }
    CARD(0, "NETWORK", st->link, sub, st->ip[0] || st->ap_mode ? C_FG : C_BAD);

    if (st->ts_ip[0]) {
        const char *name = v->ts_name[0] ? v->ts_name : st->hostname;
        snprintf(val, sizeof(val), "%.*s", (int)strcspn(name, "."), name);
        CARD(1, "TAILSCALE", val, st->ts_ip, C_FG);
    } else {
        CARD(1, "TAILSCALE", v->ts_enabled ? "connecting" : "off", v->ts_enabled ? "" : "not set up", C_MUT);
    }

    const unsigned people = st->watch_browser + st->watch_webrtc + st->watch_vnc;
    snprintf(val, sizeof(val), "%u", people);
    sub[0] = '\0';
    {
        static const char *const kinds[] = {"browser", "WebRTC", "VNC"};
        const unsigned n[] = {st->watch_browser, st->watch_webrtc, st->watch_vnc};
        size_t o = 0;
        for (int i = 0; i < 3; i++) {
            if (n[i] && o < sizeof(sub)) {
                o += (size_t)snprintf(sub + o, sizeof(sub) - o, "%s%u %s", o ? ", " : "", n[i], kinds[i]);
            }
        }
    }
    CARD(2, "VIEWERS", val, people ? sub : "nobody watching", people ? C_ACC : C_FG);

    snprintf(val, sizeof(val), "%d \xc2\xb0" "C", st->temp_c);
    snprintf(sub, sizeof(sub), "RAM %u KB free", (unsigned)st->heap_kb);
    CARD(3, "CHIP", val, sub, st->temp_c >= 80 ? C_ACC : C_FG);

    if (v->sd) {
        char total[16];
        gb(val, sizeof(val), v->sd_free);
        gb(total, sizeof(total), v->sd_total);
        snprintf(sub, sizeof(sub), "of %s, tap: images", total);
        CARD(4, "microSD", val, sub, v->pressed == DSI_HIT_SDCARD ? C_ACC : C_FG);
    } else {
        CARD(4, "microSD", "no card", "", C_MUT);
    }

    if (v->rec) {
        snprintf(val, sizeof(val), "%u:%02u", (unsigned)(v->rec_s / 60), (unsigned)(v->rec_s % 60));
        CARD(5, "RECORDING", val, v->rec_event ? "dashcam clip" : "to the card", C_ACC);
    } else {
        CARD(5, "RECORDING", "off", v->dashcam ? "dashcam on" : "dashcam off", C_MUT);
    }
#undef CARD
}

static void controls(const dsi_view_t *v)
{
    button_t btn[3];
    const int n = target_buttons(v, btn);
    text(&font_m13, 24, CTRL_Y - 10, "TARGET", C_MUT, AL_LEFT);
    if (v->atx && v->atx_led) {
        dot(90, CTRL_Y - 15, 4, v->atx_on ? C_OK : C_DIM);
        text(&font_m13, 100, CTRL_Y - 10, v->atx_on ? "on" : "off", C_MUT, AL_LEFT);
    }
    for (int i = 0; i < n; i++) {
        const int hit = btn[i].hit;
        const bool armed = v->armed == hit;
        const char *label = hit == DSI_HIT_WOL ? "Wake on LAN" : armed ? "Tap again" : hit == DSI_HIT_POWER ? "Power" : "Reset";
        button(v, &btn[i].box, hit, label, hit == DSI_HIT_POWER || armed,
               hit == DSI_HIT_WOL && !v->wol);
    }

    const int ports = port_count(v);
    if (!ports) {
        return;
    }
    text(&font_m13, PORT_X, CTRL_Y - 10, "KVM SWITCH", C_MUT, AL_LEFT);
    for (int i = 0; i < ports; i++) {
        char label[4];
        snprintf(label, sizeof(label), "%d", i + 1);
        const dsi_box_t b = port_box(i);
        button(v, &b, DSI_HIT_PORT0 + i, label, v->sw_port == i || v->armed == DSI_HIT_PORT0 + i, false);
    }
    if (v->sw_busy) {
        text(&font_m13, PORT_X + 4 * (PORT_W + PORT_GAP) - PORT_GAP, CTRL_Y - 10, "switching", C_ACC, AL_RIGHT);
    }
}

static void draw_status(const dsi_view_t *v, dsi_box_t *pic_box)
{
    sheet();
    header(v);
    thumbnail(v, pic_box);
    cards(v);
    controls(v);
    tabs(v);
    title_block(v, "Status");
}

/* ---------------------------------------------------- keys for the target */

/* HID usages. */
enum {
    K_ENTER = 40, K_ESC = 41, K_BKSP = 42, K_TAB = 43, K_SPACE = 44, K_CAPS = 57, K_F1 = 58, K_DEL = 76,
    K_RIGHT = 79, K_LEFT = 80, K_DOWN = 81, K_UP = 82,
};
enum { M_CTRL = 0x01, M_SHIFT = 0x02, M_ALT = 0x04, M_WIN = 0x08 };

/* Labels starting with a byte below 8 are drawn: 1-4 an arrow, 5 pause (or
   play while paused), 6 a keyboard. */
typedef struct {
    const char *label;
    uint8_t w; /* in pixels */
    dsi_key_t key;
} strip_key_t;

static const strip_key_t k_strip[] = {
    {"Esc", 44, {DSI_KEY_PRESS, K_ESC, 0}},
    {"F2", 44, {DSI_KEY_PRESS, K_F1 + 1, 0}},
    {"F12", 44, {DSI_KEY_PRESS, K_F1 + 11, 0}},
    {"Del", 44, {DSI_KEY_PRESS, K_DEL, 0}},
    {"Enter", 56, {DSI_KEY_PRESS, K_ENTER, 0}},
    {"\x01", 36, {DSI_KEY_PRESS, K_LEFT, 0}},
    {"\x02", 36, {DSI_KEY_PRESS, K_UP, 0}},
    {"\x03", 36, {DSI_KEY_PRESS, K_DOWN, 0}},
    {"\x04", 36, {DSI_KEY_PRESS, K_RIGHT, 0}},
    {"Ctrl+Alt+Del", 100, {DSI_KEY_SAFE, K_DEL, M_CTRL | M_ALT}},
    {"\x05", 40, {DSI_KEY_PAUSE, 0, 0}},
    {"\x06", 52, {DSI_KEY_KBD, 0, 0}},
};
#define STRIP_KEYS (int)(sizeof(k_strip) / sizeof(k_strip[0]))

static dsi_box_t strip_box(int i)
{
    int x = STRIP_X;
    for (int k = 0; k < i; k++) {
        x += k_strip[k].w + STRIP_GAP;
    }
    return (dsi_box_t){(int16_t)x, PIC_TAB_Y, k_strip[i].w, PIC_TAB_H};
}

/* The keyboard, US layout, in quarter keys. A letter's capital comes from the
   label; the other keys carry their shifted label. */
typedef struct {
    const char *label, *shifted;
    uint8_t q; /* width in quarters */
    dsi_key_t key;
} kb_key_t;

#define KP(l, s, c) {l, s, 4, {DSI_KEY_PRESS, c, 0}}
static const kb_key_t k_kb[] = {
    /* row 0: 14 keys, the first 13 turn into Esc and F1-F12 */
    KP("`", "~", 53), KP("1", "!", 30), KP("2", "@", 31), KP("3", "#", 32), KP("4", "$", 33),
    KP("5", "%", 34), KP("6", "^", 35), KP("7", "&", 36), KP("8", "*", 37), KP("9", "(", 38),
    KP("0", ")", 39), KP("-", "_", 45), KP("=", "+", 46), {"Bksp", NULL, 8, {DSI_KEY_PRESS, K_BKSP, 0}},
    /* row 1 */
    {"Tab", NULL, 6, {DSI_KEY_PRESS, K_TAB, 0}}, KP("q", NULL, 20), KP("w", NULL, 26), KP("e", NULL, 8),
    KP("r", NULL, 21), KP("t", NULL, 23), KP("y", NULL, 28), KP("u", NULL, 24), KP("i", NULL, 12),
    KP("o", NULL, 18), KP("p", NULL, 19), KP("[", "{", 47), KP("]", "}", 48),
    {"\\", "|", 6, {DSI_KEY_PRESS, 49, 0}},
    /* row 2 */
    {"Caps", NULL, 7, {DSI_KEY_PRESS, K_CAPS, 0}}, KP("a", NULL, 4), KP("s", NULL, 22), KP("d", NULL, 7),
    KP("f", NULL, 9), KP("g", NULL, 10), KP("h", NULL, 11), KP("j", NULL, 13), KP("k", NULL, 14),
    KP("l", NULL, 15), KP(";", ":", 51), KP("'", "\"", 52), {"Enter", NULL, 9, {DSI_KEY_PRESS, K_ENTER, 0}},
    /* row 3 */
    {"Shift", NULL, 9, {DSI_KEY_MOD, 0, M_SHIFT}}, KP("z", NULL, 29), KP("x", NULL, 27), KP("c", NULL, 6),
    KP("v", NULL, 25), KP("b", NULL, 5), KP("n", NULL, 17), KP("m", NULL, 16), KP(",", "<", 54),
    KP(".", ">", 55), KP("/", "?", 56), {"Shift", NULL, 11, {DSI_KEY_MOD, 0, M_SHIFT}},
    /* row 4 */
    {"Fn", NULL, 6, {DSI_KEY_FN, 0, 0}}, {"Ctrl", NULL, 6, {DSI_KEY_MOD, 0, M_CTRL}}, {"Win", NULL, 6, {DSI_KEY_MOD, 0, M_WIN}},
    {"Alt", NULL, 6, {DSI_KEY_MOD, 0, M_ALT}}, {"Space", NULL, 20, {DSI_KEY_PRESS, K_SPACE, 0}},
    {"Del", NULL, 6, {DSI_KEY_PRESS, K_DEL, 0}}, {"Hide", NULL, 10, {DSI_KEY_KBD, 0, 0}},
};
#undef KP
#define KB_KEYS (int)(sizeof(k_kb) / sizeof(k_kb[0]))
#define KB_FN_KEYS 13 /* row 0 with Fn: Esc, F1-F12 */

static dsi_box_t kb_box(int i)
{
    static const uint8_t row_start[] = {0, 14, 28, 41, 53, KB_KEYS};
    int row = 0;
    while (i >= row_start[row + 1]) {
        row++;
    }
    int x = KB_X;
    for (int k = row_start[row]; k < i; k++) {
        x += k_kb[k].q * KB_Q;
    }
    return (dsi_box_t){(int16_t)(x + 2), (int16_t)(KB_Y + 4 + row * KB_ROW), (int16_t)(k_kb[i].q * KB_Q - 4),
                       KB_KEY_H};
}

static const char *kb_label(const dsi_view_t *v, int i, char *buf, size_t cap)
{
    const kb_key_t *k = &k_kb[i];
    if (v->kb_fn && i < KB_FN_KEYS) {
        if (i == 0) {
            return "Esc";
        }
        snprintf(buf, cap, "F%d", i);
        return buf;
    }
    if (!(v->kb_mods & M_SHIFT)) {
        return k->label;
    }
    if (k->shifted) {
        return k->shifted;
    }
    if (k->label[0] >= 'a' && k->label[0] <= 'z' && !k->label[1]) {
        snprintf(buf, cap, "%c", k->label[0] - 'a' + 'A');
        return buf;
    }
    return k->label;
}

bool dsi_key(const dsi_view_t *v, int hit, dsi_key_t *out)
{
    if (hit >= DSI_HIT_KEY0 && hit < DSI_HIT_KEY0 + STRIP_KEYS) {
        *out = k_strip[hit - DSI_HIT_KEY0].key;
        return true;
    }
    if (hit >= DSI_HIT_KB0 && hit < DSI_HIT_KB0 + KB_KEYS) {
        const int i = hit - DSI_HIT_KB0;
        *out = k_kb[i].key;
        if (v->kb_fn && i < KB_FN_KEYS) {
            out->code = i == 0 ? K_ESC : (uint8_t)(K_F1 + i - 1);
        }
        return true;
    }
    return false;
}

static void key_cap(const dsi_view_t *v, const dsi_box_t *b, int hit, const char *label, bool hot,
                    const dsi_font_t *f)
{
    const bool down = v->pressed == hit;
    rrect(b->x, b->y, b->w, b->h, 5, 2, hot ? C_ACC : C_LINE, down ? C_G2 : hot ? C_ACC_BG : C_CARD);
    const bool pause = (unsigned char)label[0] == 5; /* not a key for the target */
    const uint16_t c = !v->usb_ready && !pause ? C_DIM : hot ? C_ACC : C_FG;
    const uint16_t in = down ? C_G2 : hot ? C_ACC_BG : C_CARD;
    if (pause) {
        const int cx = b->x + b->w / 2, cy = b->y + b->h / 2;
        if (v->paused) {
            arrow(cx, cy, 7, 3, c);
        } else {
            fill(cx - 6, cy - 7, 4, 15, c);
            fill(cx + 2, cy - 7, 4, 15, c);
        }
    } else if ((unsigned char)label[0] == 6) {
        /* a keyboard: the case, two rows of keys and the space bar */
        const int cx = b->x + b->w / 2, cy = b->y + b->h / 2;
        rrect(cx - 15, cy - 10, 30, 20, 3, 2, c, in);
        for (int r = 0; r < 2; r++) {
            for (int k = 0; k < 5; k++) {
                fill(cx - 10 + k * 4 + (r ? 1 : 0), cy - 6 + r * 4, 3, 3, c);
            }
        }
        fill(cx - 6, cy + 3, 12, 3, c);
    } else if ((unsigned char)label[0] < 8) {
        static const int dir[] = {0, 0, 1, 2, 3};
        arrow(b->x + b->w / 2, b->y + b->h / 2, 7, dir[(unsigned char)label[0]], c);
    } else {
        text_clip(f, b->x + b->w / 2, b->y + b->h / 2 + 5, label, c, AL_CENTRE, b->x + b->w);
    }
}

static void keyboard(const dsi_view_t *v)
{
    fill(0, KB_Y, W, DSI_KB_H, C_BG);
    fill(0, KB_Y, W, 1, C_LINE);
    char buf[8];
    for (int i = 0; i < KB_KEYS; i++) {
        const dsi_box_t b = kb_box(i);
        const dsi_key_t *k = &k_kb[i].key;
        const bool hot = (k->kind == DSI_KEY_MOD && (v->kb_mods & k->mod)) || (k->kind == DSI_KEY_FN && v->kb_fn) ||
                         (k->kind == DSI_KEY_PRESS && k->code == K_CAPS && v->caps);
        key_cap(v, &b, DSI_HIT_KB0 + i, kb_label(v, i, buf, sizeof(buf)), hot, &font_m16);
    }
}

void dsi_pic_room(const dsi_view_t *v, int *w, int *h)
{
    *w = DSI_PIC_W;
    *h = v->kbd ? DSI_PIC_H - DSI_KB_H : DSI_PIC_H;
}

void dsi_overlay(uint16_t *fb, const dsi_view_t *v, const dsi_box_t *pic_box)
{
    s_fb = fb;
    char buf[96];
    const char *msg = NULL;
    if (armed_hint(v, buf, sizeof(buf))) {
        msg = buf;
    } else if (v->locked) {
        msg = "Locked: hold a finger for a second";
    } else if (v->alert) {
        snprintf(buf, sizeof(buf), "%.23s: %.64s", v->st->alert_title, v->st->alert_body);
        msg = buf;
    } else if (v->paused) {
        msg = "Paused";
    } else if (!v->usb_ready) {
        msg = "USB to the target is not up";
    } else if (v->zoom > DSI_ZOOM_ONE) {
        snprintf(buf, sizeof(buf), "%d.%dx  pinch to zoom out", v->zoom / DSI_ZOOM_ONE,
                 v->zoom % DSI_ZOOM_ONE * 10 / DSI_ZOOM_ONE);
        msg = buf;
    }
    if (!msg) {
        return;
    }
    const int w = text_w(&font_m13, msg) + 20;
    const int x = pic_box->w ? pic_box->x + pic_box->w - w - 8 : W - w - 8;
    const int y = pic_box->w ? pic_box->y + 8 : 8;
    const bool hot = v->locked || v->alert || v->armed;
    rrect(x, y, w, 26, 6, 1, hot ? C_ACC : C_LINE, RGB(0, 0, 0));
    text(&font_m13, x + 10, y + 18, msg, hot ? C_ACC : C_FG, AL_LEFT);
}

static void draw_picture(const dsi_view_t *v, dsi_box_t *pic_box)
{
    const kvm_display_status_t *st = v->st;
    int rw, rh;
    dsi_pic_room(v, &rw, &rh);
    fill(0, 0, W, H, RGB(0, 0, 0));
    if (!st->video_signal) {
        text(&font_sb38, W / 2, rh / 2, "No signal", C_MUT, AL_CENTRE);
    } else if (v->pic_w && v->pic_w <= rw && v->pic_h <= rh) {
        const int x = (W - v->pic_w) / 2, y = (rh - v->pic_h) / 2;
        blit(x, y, v->pic, v->pic_w, v->pic_h, v->pic_stride);
        *pic_box = (dsi_box_t){(int16_t)x, (int16_t)y, (int16_t)v->pic_w, (int16_t)v->pic_h};
    } else if (v->pic_err == ESP_ERR_NOT_SUPPORTED) {
        text(&font_s19, W / 2, rh / 2, "No picture on this board", C_MUT, AL_CENTRE);
    } else if (v->paused) {
        text(&font_sb38, W / 2, rh / 2, "Paused", C_MUT, AL_CENTRE);
    }
    if (v->kbd) {
        keyboard(v);
    }
    tabs(v);
    for (int i = 0; i < STRIP_KEYS; i++) {
        const dsi_box_t b = strip_box(i);
        const uint8_t kind = k_strip[i].key.kind;
        key_cap(v, &b, DSI_HIT_KEY0 + i, k_strip[i].label,
                (kind == DSI_KEY_KBD && v->kbd) || (kind == DSI_KEY_PAUSE && v->paused) ||
                    v->armed == DSI_HIT_KEY0 + i,
                &font_m13);
    }
    dsi_overlay(s_fb, v, pic_box);
}

/* ------------------------------------------------------------ the media page */

static dsi_box_t media_row(int i)
{
    return (dsi_box_t){24, (int16_t)(96 + i * 54), W - 48, 48};
}

static const dsi_box_t k_media_more = {W - 24 - 160, 96 + DSI_MEDIA_PAGE * 54 - 54, 160, 48};

/* With more than a page, each page has one row less: More takes the last. */
int dsi_media_first(const dsi_view_t *v)
{
    return v->media_page * (v->media_n > DSI_MEDIA_PAGE ? DSI_MEDIA_PAGE - 1 : DSI_MEDIA_PAGE);
}

static int media_rows(const dsi_view_t *v, bool *more)
{
    *more = v->media_n > DSI_MEDIA_PAGE;
    int n = v->media_n - dsi_media_first(v);
    const int page = *more ? DSI_MEDIA_PAGE - 1 : DSI_MEDIA_PAGE;
    n = n > page ? page : n;
    return n < 0 ? 0 : n;
}

static void draw_media(const dsi_view_t *v)
{
    sheet();
    header(v);
    text(&font_sb26, 24, 84, "Virtual media", C_FG, AL_LEFT);
    if (!v->media_on) {
        text(&font_s19, 24, 140, "Virtual media is off. Turn it on in the console, Settings, USB.", C_MUT, AL_LEFT);
    } else if (!v->media_n) {
        text(&font_s19, 24, 140, "No card, or nothing on it to offer.", C_MUT, AL_LEFT);
    }
    text(&font_m13, W - 24, 80, "tap one to give it to the target", C_MUT, AL_RIGHT);
    bool more;
    const int n = media_rows(v, &more);
    const int first = dsi_media_first(v);
    char buf[48];
    for (int i = 0; i < n; i++) {
        const dsi_media_t *m = &v->media[first + i];
        const dsi_box_t b = media_row(i);
        const bool in = strcmp(m->name, v->media_in) == 0;
        const bool down = v->pressed == DSI_HIT_MEDIA0 + i;
        const bool armed = v->armed == DSI_HIT_MEDIA0 + i;
        rrect(b.x, b.y, b.w, b.h, 6, 2, in || armed ? C_ACC : C_LINE, down ? C_G2 : in ? C_ACC_BG : C_CARD);
        const char *name = !m->name[0] ? (v->media_in[0] ? "Eject" : "Empty drive")
                           : strcmp(m->name, "@rescue") == 0 ? "Rescue image"
                                                              : m->name;
        if (m->name[0] && strcmp(m->name, "@rescue") != 0) {
            snprintf(buf, sizeof(buf), "%s  %u.%u GB", m->cdrom ? "CD-ROM" : "disk", (unsigned)(m->mb / 1024),
                     (unsigned)(m->mb % 1024 * 10 / 1024));
        } else {
            snprintf(buf, sizeof(buf), "%s", in ? "in the drive" : "");
        }
        const int right = text_w(&font_m13, buf);
        text_clip(&font_s19, b.x + 16, b.y + b.h / 2 + 7, name, in ? C_ACC : C_FG, AL_LEFT, b.x + b.w - right - 32);
        text(&font_m13, b.x + b.w - 16, b.y + b.h / 2 + 5, buf, C_MUT, AL_RIGHT);
    }
    if (more) {
        const int pages = (v->media_n + DSI_MEDIA_PAGE - 2) / (DSI_MEDIA_PAGE - 1);
        snprintf(buf, sizeof(buf), "More %d/%d", v->media_page + 1, pages);
        button(v, &k_media_more, DSI_HIT_MEDIA_MORE, buf, false, false);
    }
    tabs(v);
    title_block(v, "Media");
}

/* ------------------------------------------------------------ the device tab */

int dsi_bright_at(int x)
{
    const int pct = 5 + (x - SLIDER_X - 16) * 95 / (SLIDER_W - 32);
    return pct < 5 ? 5 : pct > 100 ? 100 : pct;
}

static void draw_device(const dsi_view_t *v)
{
    const kvm_display_status_t *st = v->st;
    char buf[96];
    sheet();
    header(v);

    /* Brightness: a slider to drag. */
    text(&font_m13, SLIDER_X, SLIDER_Y - 14, "BRIGHTNESS", C_MUT, AL_LEFT);
    rrect(SLIDER_X, SLIDER_Y, SLIDER_W, SLIDER_H, 8, 2, v->pressed == DSI_HIT_BRIGHT ? C_ACC : C_LINE, C_CARD);
    const int span = SLIDER_W - 32;
    const int kx = SLIDER_X + 16 + (v->bright - 5) * span / 95;
    rrect_fill(SLIDER_X + 16, SLIDER_Y + SLIDER_H / 2 - 3, span, 6, 3, C_LINE);
    rrect_fill(SLIDER_X + 16, SLIDER_Y + SLIDER_H / 2 - 3, kx - SLIDER_X - 16, 6, 3, C_ACC);
    dot(kx, SLIDER_Y + SLIDER_H / 2, 14, C_ACC);
    snprintf(buf, sizeof(buf), "%d %%", v->bright);
    text(&font_sb26, SLIDER_X + SLIDER_W + 20, SLIDER_Y + 38, buf, C_FG, AL_LEFT);

    /* Night and the lock: on/off. */
    const dsi_box_t night = {24, 230, 290, 64}, lock = {334, 230, 290, 64};
    text(&font_m13, night.x, night.y - 14, "AT NIGHT", C_MUT, AL_LEFT);
    button(v, &night, DSI_HIT_NIGHT, v->night ? "Dimmer: on" : "Dimmer: off", v->night > 0, false);
    if (v->night) {
        snprintf(buf, sizeof(buf), "%02d:00 to %02d:00 at %d %%%s", v->night_from, v->night_to, v->night,
                 v->bright_now == v->night && v->night != v->bright ? ", now" : "");
    } else {
        snprintf(buf, sizeof(buf), "hours and level in the console");
    }
    text_clip(&font_m13, night.x, night.y + night.h + 22, buf, C_MUT, AL_LEFT, night.x + night.w + 10);
    text(&font_m13, lock.x, lock.y - 14, "TOUCH", C_MUT, AL_LEFT);
    button(v, &lock, DSI_HIT_LOCK, v->lock_on ? "Lock: on" : "Lock: off", v->lock_on, false);
    text_clip(&font_m13, lock.x, lock.y + lock.h + 22, "hold a finger 1 s to use the screen", C_MUT, AL_LEFT,
              lock.x + lock.w + 10);

    /* Firmware. */
    const int fx = 700;
    text(&font_m13, fx, SLIDER_Y - 14, "FIRMWARE", C_MUT, AL_LEFT);
    const char *ver = st->version[0] == 'v' && st->version[1] == '.' ? st->version + 2 : st->version;
    snprintf(buf, sizeof(buf), "running %s", ver);
    text_clip(&font_s19, fx, SLIDER_Y + 20, buf, C_FG, AL_LEFT, W - 24);
    if (st->update_to[0]) {
        const char *nv = st->update_to[0] == 'v' && st->update_to[1] == '.' ? st->update_to + 2 : st->update_to;
        snprintf(buf, sizeof(buf), "%s is out", nv);
        text_clip(&font_sb26, fx, SLIDER_Y + 62, buf, C_ACC, AL_LEFT, W - 24);
        if (st->update_here) {
            const dsi_box_t b = {fx, 230, 300, 64};
            button(v, &b, DSI_HIT_INSTALL, v->armed == DSI_HIT_INSTALL ? "Tap again to install" : "Install",
                   true, false);
            text_clip(&font_m13, fx, b.y + b.h + 22, "the device restarts when it is done", C_MUT, AL_LEFT,
                      W - 24);
        } else {
            text(&font_m13, fx, 250, "Install it from the console, or let", C_MUT, AL_LEFT);
            text(&font_m13, fx, 270, "the device fetch releases itself", C_MUT, AL_LEFT);
            text(&font_m13, fx, 290, "(Settings, System, Updates).", C_MUT, AL_LEFT);
        }
    } else {
        text(&font_m13, fx, SLIDER_Y + 56, "no newer release seen", C_MUT, AL_LEFT);
    }

    tabs(v);
    title_block(v, "Device");
}

typedef struct {
    int x, y, box, side;
} qr_paint_t;

static void qr_paint(esp_qrcode_handle_t qr, void *user)
{
    qr_paint_t *p = user;
    const int n = esp_qrcode_get_size(qr);
    const int scale = p->box / (n + 8);
    if (scale < 1) {
        return;
    }
    const int side = (n + 8) * scale;
    rrect_fill(p->x, p->y, side, side, 6, C_WHITE);
    for (int y = 0; y < n; y++) {
        for (int x = 0; x < n; x++) {
            if (esp_qrcode_get_module(qr, x, y)) {
                fill(p->x + (4 + x) * scale, p->y + (4 + y) * scale, scale, scale, RGB(0, 0, 0));
            }
        }
    }
    p->side = side;
}

/* @p payload as a QR code at most @p box across; the side drawn, 0 if none. */
static int qr(int x, int y, int box, const char *payload)
{
    qr_paint_t p = {x, y, box, 0};
    esp_qrcode_config_t cfg = ESP_QRCODE_CONFIG_DEFAULT();
    cfg.display_func_with_cb = qr_paint;
    cfg.user_data = &p;
    cfg.max_qrcode_version = 10;
    cfg.qrcode_ecc_level = ESP_QRCODE_ECC_MED;
    return esp_qrcode_generate(&cfg, payload) == ESP_OK ? p.side : 0;
}

/* The hotspot is the way in: how to join it, with the code to scan. */
static void draw_setup(const dsi_view_t *v)
{
    const kvm_display_status_t *st = v->st;
    sheet();
    header(v);
    text(&font_sb38, 24, 130, "Set me up", C_FG, AL_LEFT);
    text(&font_s19, 24, 180,
         st->join_qr[0] ? "1. Scan the code with your phone, or join" : "1. Join the Wi-Fi network", C_MUT,
         AL_LEFT);
    text_clip(&font_m22, 48, 214, st->ssid, C_FG, AL_LEFT, 560);
    int y = 214;
    if (st->ap_pass[0]) {
        char buf[80];
        snprintf(buf, sizeof(buf), "password  %s", st->ap_pass);
        text_clip(&font_m16, 48, 244, buf, C_MUT, AL_LEFT, 560);
        y = 244;
    }
    text(&font_s19, 24, y + 48, "2. The setup page opens by itself. If not, go to", C_MUT, AL_LEFT);
    char url[64];
    snprintf(url, sizeof(url), "https://%s", st->ip[0] ? st->ip : "192.168.4.1");
    text(&font_m22, 48, y + 82, url, C_FG, AL_LEFT);
    text(&font_s19, 24, y + 130, "3. Pick your Wi-Fi and set a password.", C_MUT, AL_LEFT);
    text(&font_m13, 24, y + 186, "Ethernet plugged in? It is used as well, no setup needed.", C_MUT, AL_LEFT);
    if (st->join_qr[0]) {
        const int side = qr(600, 90, 380, st->join_qr);
        if (side) {
            text_clip(&font_m16, 600 + side / 2, 90 + side + 30, st->ssid, C_MUT, AL_CENTRE, W - 24);
        }
    }
    title_block(v, "Setup");
}

static void draw_qr(const dsi_view_t *v)
{
    const kvm_display_status_t *st = v->st;
    sheet();
    header(v);
    if (st->ip[0]) {
        char url[64], line[80];
        snprintf(url, sizeof(url), "https://%s/", st->ip);
        text(&font_sb38, 24, 130, "Open the console", C_FG, AL_LEFT);
        text(&font_s19, 24, 180, "Scan the code, or type the address:", C_MUT, AL_LEFT);
        text_clip(&font_m22, 24, 220, url, C_FG, AL_LEFT, 580);
        snprintf(line, sizeof(line), "https://%s.local/", st->hostname);
        text_clip(&font_m16, 24, 256, line, C_MUT, AL_LEFT, 580);
        if (st->ts_ip[0]) {
            snprintf(line, sizeof(line), "https://%s/  over Tailscale", st->ts_ip);
            text_clip(&font_m16, 24, 284, line, C_MUT, AL_LEFT, 580);
        }
        text(&font_m13, 24, 340, "The certificate is the device's own, so the browser", C_MUT, AL_LEFT);
        text(&font_m13, 24, 360, "asks once whether to trust it.", C_MUT, AL_LEFT);
        qr(640, 70, 340, url);
    } else {
        text(&font_sb38, 24, 130, "No network yet", C_FG, AL_LEFT);
        text(&font_s19, 24, 180, "Plug in Ethernet, or wait for the Wi-Fi.", C_MUT, AL_LEFT);
    }
    tabs(v);
    title_block(v, "QR code");
}

/* An update, a restart, the reset button held: the whole screen says so. */
static void draw_notice(const dsi_view_t *v)
{
    const kvm_display_status_t *st = v->st;
    sheet();
    header(v);
    text_clip(&font_sb38, 64, 230, st->notice, C_FG, AL_LEFT, W - 64);
    text_clip(&font_s19, 64, 280, st->notice_detail, C_MUT, AL_LEFT, W - 64);
    if (st->notice_pic.label[0]) {
        text_clip(&font_m16, 64, 320, st->notice_pic.label, C_FG, AL_LEFT, W - 64);
    }
    if (st->notice_pct >= 0) {
        const int bw = W - 128, bx = 64, by = 360;
        rrect(bx, by, bw, 28, 6, 2, C_LINE, C_CARD);
        if (st->notice_pct > 0) {
            rrect_fill(bx + 4, by + 4, (bw - 8) * st->notice_pct / 100, 20, 4, C_ACC);
        }
        char buf[8];
        snprintf(buf, sizeof(buf), "%d%%", st->notice_pct);
        text(&font_sb26, bx + bw, by + 72, buf, C_ACC, AL_RIGHT);
    }
}

/* The screen @p v shows: a notice and the setup hotspot outrank the tabs. */
int dsi_screen(const dsi_view_t *v)
{
    if (v->st->notice[0]) {
        return -1;
    }
    if (v->st->ap_mode && v->st->ssid[0]) {
        return -2;
    }
    return v->tab;
}

void dsi_draw(uint16_t *fb, const dsi_view_t *v, dsi_box_t *pic_box)
{
    s_fb = fb;
    *pic_box = (dsi_box_t){0, 0, 0, 0};
    switch (dsi_screen(v)) {
    case -1:
        draw_notice(v);
        break;
    case -2:
        draw_setup(v);
        break;
    case DSI_TAB_PICTURE:
        draw_picture(v, pic_box);
        break;
    case DSI_TAB_QR:
        draw_qr(v);
        break;
    case DSI_TAB_DEVICE:
        draw_device(v);
        break;
    case DSI_TAB_MEDIA:
        draw_media(v);
        break;
    default:
        draw_status(v, pic_box);
        break;
    }
}

void dsi_blit(uint16_t *fb, const dsi_box_t *at, const uint16_t *px, int stride)
{
    s_fb = fb;
    blit(at->x, at->y, px, at->w, at->h, stride);
}

void dsi_set_turned(bool turned)
{
    s_turned = turned;
}

const uint16_t *dsi_at(const uint16_t *fb, int x, int y, int *stride)
{
    if (s_turned) {
        *stride = -W;
        return fb + (H - 1 - y) * W + (W - 1 - x);
    }
    *stride = W;
    return fb + y * W + x;
}

static bool in_box(const dsi_box_t *b, int x, int y)
{
    return x >= b->x && x < b->x + b->w && y >= b->y && y < b->y + b->h;
}

int dsi_hit(const dsi_view_t *v, const dsi_box_t *pic_box, int x, int y)
{
    const int s = dsi_screen(v);
    if (s < 0) {
        return DSI_HIT_NONE;
    }
    for (int i = 0; i < DSI_TAB_COUNT; i++) {
        const dsi_box_t b = tab_box(v, i);
        if (in_box(&b, x, y)) {
            return DSI_HIT_TAB0 + i;
        }
    }
    if (v->alert && s != DSI_TAB_PICTURE && in_box(&k_pill, x, y)) {
        return DSI_HIT_ALERT;
    }
    if (s == DSI_TAB_PICTURE) {
        for (int i = 0; i < STRIP_KEYS; i++) {
            const dsi_box_t b = strip_box(i);
            if (in_box(&b, x, y)) {
                return DSI_HIT_KEY0 + i;
            }
        }
        if (v->kbd && y >= KB_Y) {
            for (int i = 0; i < KB_KEYS; i++) {
                const dsi_box_t b = kb_box(i);
                if (in_box(&b, x, y)) {
                    return DSI_HIT_KB0 + i;
                }
            }
            return DSI_HIT_NONE;
        }
        return pic_box->w && in_box(pic_box, x, y) ? DSI_HIT_PICTURE : DSI_HIT_NONE;
    }
    if (s == DSI_TAB_DEVICE) {
        const dsi_box_t slider = {SLIDER_X, SLIDER_Y - 8, SLIDER_W, SLIDER_H + 16};
        const dsi_box_t night = {24, 230, 290, 64}, lock = {334, 230, 290, 64}, inst = {700, 230, 300, 64};
        if (in_box(&slider, x, y)) {
            return DSI_HIT_BRIGHT;
        }
        if (in_box(&night, x, y)) {
            return DSI_HIT_NIGHT;
        }
        if (in_box(&lock, x, y)) {
            return DSI_HIT_LOCK;
        }
        if (v->st->update_here && in_box(&inst, x, y)) {
            return DSI_HIT_INSTALL;
        }
        return DSI_HIT_NONE;
    }
    if (s == DSI_TAB_MEDIA) {
        bool more;
        const int n = media_rows(v, &more);
        if (more && in_box(&k_media_more, x, y)) {
            return DSI_HIT_MEDIA_MORE;
        }
        for (int i = 0; i < n; i++) {
            const dsi_box_t b = media_row(i);
            if (in_box(&b, x, y)) {
                return DSI_HIT_MEDIA0 + i;
            }
        }
        return DSI_HIT_NONE;
    }
    if (s != DSI_TAB_STATUS) {
        return DSI_HIT_NONE;
    }
    if (v->st->video_signal && in_box(&k_thumb, x, y)) {
        return DSI_HIT_THUMB; /* the picture itself pauses too */
    }
    button_t pb[3];
    const int npb = picture_buttons(v, pb);
    for (int i = 0; i < npb; i++) {
        if (in_box(&pb[i].box, x, y)) {
            return pb[i].hit;
        }
    }
    const dsi_box_t sdc = card_box(4);
    if (v->sd && in_box(&sdc, x, y)) {
        return DSI_HIT_SDCARD;
    }
    button_t btn[3];
    const int n = target_buttons(v, btn);
    for (int i = 0; i < n; i++) {
        if (in_box(&btn[i].box, x, y)) {
            return btn[i].hit;
        }
    }
    const int ports = port_count(v);
    for (int i = 0; i < ports; i++) {
        const dsi_box_t b = port_box(i);
        if (in_box(&b, x, y)) {
            return DSI_HIT_PORT0 + i;
        }
    }
    return DSI_HIT_NONE;
}
