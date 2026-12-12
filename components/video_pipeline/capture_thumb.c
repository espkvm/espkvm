/*
 * SPDX-FileCopyrightText: 2026 Evgenij Spitsyn and ESP-KVM contributors
 * SPDX-License-Identifier: Apache-2.0
 *
 * A small RGB565 copy of the screen, for a status display's picture page.
 *
 * The PPA scales the captured frame and converts it in one pass, straight
 * from the frame the capture task is holding, so nothing is copied at full
 * size. It runs only when the display asks, which is at most a few times a
 * second, and with nobody watching it reads the newest frame the way the
 * screen readers do, so the encoder stays off.
 *
 * The output buffer belongs to this file and is kept once made: the display
 * asks again within a fraction of a second, and freeing 115 KB of PSRAM that
 * often would only cut up the heap.
 */
#include <string.h>

#include "capture.h"
#include "capture_pixfmt.h"
#include "capture_priv.h"
#include "driver/ppa.h"
#include "esp_cache.h"
#include "esp_private/esp_cache_private.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"

#if !CAPTURE_YUV_SWAP

static SemaphoreHandle_t s_one;  /* one request at a time */
static SemaphoreHandle_t s_done; /* the capture task answered */
static portMUX_TYPE s_mu = portMUX_INITIALIZER_UNLOCKED;
static bool s_wanted;
static int s_max_w, s_max_h; /* the box asked for */
static capture_area_t s_area; /* and the part of the frame */
static int s_w, s_h;         /* what came out */
static esp_err_t s_err;

static ppa_client_handle_t s_ppa;
static uint16_t *s_buf; /* the PPA's output, RGB565 */
static size_t s_buf_len;

static esp_err_t scale(capture_ctx_t *c, const void *frame, int max_w, int max_h, capture_area_t a)
{
    if (!s_ppa) {
        const ppa_client_config_t cfg = {.oper_type = PPA_OPERATION_SRM, .max_pending_trans_num = 1};
        esp_err_t err = ppa_register_client(&cfg, &s_ppa);
        if (err != ESP_OK) {
            return err;
        }
    }
    /* The part asked for, in pixels: even, as two pixels share their colour
       in YUV422. */
    const bool whole = a.w >= CAPTURE_AREA_ONE && a.h >= CAPTURE_AREA_ONE;
    int bx = (int)((uint32_t)a.x * c->hres / CAPTURE_AREA_ONE) & ~1;
    int by = (int)((uint32_t)a.y * c->vres / CAPTURE_AREA_ONE);
    int bw = (int)((uint32_t)a.w * c->hres / CAPTURE_AREA_ONE) & ~1;
    int bh = (int)((uint32_t)a.h * c->vres / CAPTURE_AREA_ONE);
    bw = bw < 16 ? 16 : bw > (int)c->hres ? (int)c->hres : bw;
    bh = bh < 16 ? 16 : bh > (int)c->vres ? (int)c->vres : bh;
    bx = bx + bw > (int)c->hres ? (int)c->hres - bw : bx;
    by = by + bh > (int)c->vres ? (int)c->vres - bh : by;
    /* The PPA scales in sixteenths. The largest that fits, at least one;
       the whole frame never larger than it is, a part up to four times. */
    int s16 = 16 * max_w / bw;
    const int sy = 16 * max_h / bh;
    s16 = sy < s16 ? sy : s16;
    s16 = s16 < 1 ? 1 : s16 > (whole ? 16 : 64) ? (whole ? 16 : 64) : s16;
    const int w = bw * s16 / 16;
    const int h = bh * s16 / 16;
    if (w < 1 || h < 1 || w > max_w || h > max_h) {
        return ESP_ERR_INVALID_SIZE;
    }

    size_t align = 64;
    (void)esp_cache_get_alignment(MALLOC_CAP_SPIRAM | MALLOC_CAP_DMA, &align);
    align = align ? align : 64;
    /* Sized to this picture, and made smaller again when a large one is no
       longer asked for: a full-screen picture on a big panel is over a
       megabyte of PSRAM. */
    const size_t need = ((size_t)w * h * 2u + align - 1) / align * align;
    if (s_buf_len < need || s_buf_len > 2 * need) {
        heap_caps_free(s_buf);
        s_buf_len = 0;
        s_buf = heap_caps_aligned_calloc(align, 1, need, MALLOC_CAP_SPIRAM | MALLOC_CAP_DMA);
        if (!s_buf) {
            return ESP_ERR_NO_MEM;
        }
        s_buf_len = need;
    }

    const capture_pixfmt_t *pf = capture_pixfmt();
    ppa_srm_oper_config_t srm = {
        .in = {.buffer = frame,
               .pic_w = c->hres,
               .pic_h = c->vres,
               .block_w = bw,
               .block_h = bh,
               .block_offset_x = bx,
               .block_offset_y = by,
               .srm_cm = pf->bpp == 16 ? PPA_SRM_COLOR_MODE_YUV422_UYVY : PPA_SRM_COLOR_MODE_RGB888,
               .yuv_range = pf->full_range ? PPA_COLOR_RANGE_FULL : PPA_COLOR_RANGE_LIMIT,
               .yuv_std = PPA_COLOR_CONV_STD_RGB_YUV_BT601},
        .out = {.buffer = s_buf,
                .buffer_size = s_buf_len,
                .pic_w = w,
                .pic_h = h,
                .srm_cm = PPA_SRM_COLOR_MODE_RGB565},
        .scale_x = s16 / 16.0f,
        .scale_y = s16 / 16.0f,
        .rotation_angle = PPA_SRM_ROTATION_ANGLE_0,
        .mode = PPA_TRANS_MODE_BLOCKING,
    };
    esp_err_t err = ppa_do_scale_rotate_mirror(s_ppa, &srm);
    if (err == ESP_OK) {
        /* Written by DMA: drop whatever the cache holds of the old picture. */
        err = esp_cache_msync(s_buf, need, ESP_CACHE_MSYNC_FLAG_DIR_M2C);
        s_w = w;
        s_h = h;
    }
    return err;
}

void capture_thumb_tick(capture_ctx_t *c, const void *frame)
{
    portENTER_CRITICAL(&s_mu);
    const bool wanted = s_wanted;
    const int max_w = s_max_w, max_h = s_max_h;
    const capture_area_t area = s_area;
    portEXIT_CRITICAL(&s_mu);
    if (!wanted) {
        return;
    }
    const esp_err_t err = scale(c, frame, max_w, max_h, area);
    if (err != ESP_OK) {
        ESP_LOGW(CAPTURE_LOG_TAG, "display picture: %s", esp_err_to_name(err));
    }
    portENTER_CRITICAL(&s_mu);
    const bool still = s_wanted; /* the caller may have given up meanwhile */
    s_wanted = false;
    s_err = err;
    portEXIT_CRITICAL(&s_mu);
    if (still) {
        xSemaphoreGive(s_done);
    }
}

bool capture_thumb_wanted(void)
{
    portENTER_CRITICAL(&s_mu);
    const bool wanted = s_wanted;
    portEXIT_CRITICAL(&s_mu);
    return wanted;
}

void capture_thumb_idle(capture_ctx_t *c)
{
    portENTER_CRITICAL(&s_mu);
    const bool wanted = s_wanted;
    portEXIT_CRITICAL(&s_mu);
    if (wanted && c->signal_present) {
        (void)capture_read_newest(c, capture_thumb_tick);
    }
}

esp_err_t capture_thumbnail_use(int max_w, int max_h, const capture_area_t *area, uint32_t timeout_ms,
                                capture_thumb_fn fn, void *ctx)
{
    static const capture_area_t k_whole = {0, 0, CAPTURE_AREA_ONE, CAPTURE_AREA_ONE};
    if (max_w < 1 || max_h < 1 || !fn) {
        return ESP_ERR_INVALID_ARG;
    }
    area = area ? area : &k_whole;
    if (area->w < 1 || area->h < 1 || area->x + area->w > CAPTURE_AREA_ONE ||
        area->y + area->h > CAPTURE_AREA_ONE) {
        return ESP_ERR_INVALID_ARG;
    }
#if CAPTURE_YUV_CODE
    /* A YUV422-only bridge on rev < 3.0 (capture_pixfmt.c): the PPA cannot
     * read YUV422 on this revision, as with the LT6911D below. */
    if (capture_pixfmt()->swap_bytes) {
        return ESP_ERR_NOT_SUPPORTED;
    }
#endif
    kvm_video_status_t vs;
    capture_status_get(&vs);
    if (!vs.signal) {
        return ESP_ERR_NOT_FOUND;
    }
    if (!s_one) {
        portENTER_CRITICAL(&s_mu);
        if (!s_one) {
            s_one = xSemaphoreCreateMutex();
            s_done = xSemaphoreCreateBinary();
        }
        portEXIT_CRITICAL(&s_mu);
    }
    if (!s_one || !s_done || xSemaphoreTake(s_one, pdMS_TO_TICKS(timeout_ms)) != pdTRUE) {
        return ESP_ERR_TIMEOUT;
    }
    (void)xSemaphoreTake(s_done, 0); /* a late answer to an abandoned request */
    portENTER_CRITICAL(&s_mu);
    s_max_w = max_w;
    s_max_h = max_h;
    s_area = *area;
    s_wanted = true;
    portEXIT_CRITICAL(&s_mu);

    esp_err_t err = ESP_ERR_TIMEOUT;
    if (xSemaphoreTake(s_done, pdMS_TO_TICKS(timeout_ms)) == pdTRUE) {
        err = s_err;
    } else {
        portENTER_CRITICAL(&s_mu);
        s_wanted = false;
        portEXIT_CRITICAL(&s_mu);
    }
    if (err == ESP_OK) {
        /* The buffer is only written while a request is out, and this one
           has been answered, so it holds still until s_one is given back. */
        fn(s_buf, s_w, s_h, ctx);
    }
    xSemaphoreGive(s_one);
    return err;
}

typedef struct {
    uint16_t *dst;
    int max_w, max_h;
    bool swap;
    int w, h;
} copy_job_t;

static void copy_out(const uint16_t *px, int w, int h, void *ctx)
{
    copy_job_t *j = ctx;
    if (w > j->max_w || h > j->max_h) {
        return; /* an answer to an older, larger request: leave dst alone */
    }
    const int n = w * h;
    if (j->swap) {
        for (int i = 0; i < n; i++) {
            j->dst[i] = (uint16_t)((px[i] >> 8) | (px[i] << 8));
        }
    } else {
        memcpy(j->dst, px, (size_t)n * 2u);
    }
    j->w = w;
    j->h = h;
}

esp_err_t capture_thumbnail(uint16_t *dst, int max_w, int max_h, bool swap, int *out_w,
                            int *out_h, uint32_t timeout_ms)
{
    if (!dst || !out_w || !out_h) {
        return ESP_ERR_INVALID_ARG;
    }
    copy_job_t j = {.dst = dst, .max_w = max_w, .max_h = max_h, .swap = swap};
    esp_err_t err = capture_thumbnail_use(max_w, max_h, NULL, timeout_ms, copy_out, &j);
    if (err == ESP_OK && j.w == 0) {
        err = ESP_ERR_TIMEOUT; /* only a stale answer came */
    }
    if (err == ESP_OK) {
        *out_w = j.w;
        *out_h = j.h;
    }
    return err;
}

#else /* CAPTURE_YUV_SWAP */

/* The LT6911D's YUV422 before chip rev 3.0: the PPA cannot read it. */
void capture_thumb_tick(capture_ctx_t *c, const void *frame)
{
    (void)c;
    (void)frame;
}

bool capture_thumb_wanted(void)
{
    return false;
}

void capture_thumb_idle(capture_ctx_t *c)
{
    (void)c;
}

esp_err_t capture_thumbnail_use(int max_w, int max_h, const capture_area_t *area, uint32_t timeout_ms,
                                capture_thumb_fn fn, void *ctx)
{
    (void)max_w;
    (void)max_h;
    (void)area;
    (void)timeout_ms;
    (void)fn;
    (void)ctx;
    return ESP_ERR_NOT_SUPPORTED;
}

esp_err_t capture_thumbnail(uint16_t *dst, int max_w, int max_h, bool swap, int *out_w,
                            int *out_h, uint32_t timeout_ms)
{
    (void)dst;
    (void)max_w;
    (void)max_h;
    (void)swap;
    (void)out_w;
    (void)out_h;
    (void)timeout_ms;
    return ESP_ERR_NOT_SUPPORTED;
}

#endif
