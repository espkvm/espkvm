/*
 * SPDX-FileCopyrightText: 2026 Evgenij Spitsyn and ESP-KVM contributors
 * SPDX-License-Identifier: Apache-2.0
 */
#pragma once

#include "kvm_bridge.h"

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "driver/i2c_master.h"
#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

/** Live state of the capture path, for the REST API and the status bar. */
typedef struct {
    bool signal;           /**< HDMI is locked and delivering pixels */
    uint32_t hres;         /**< active mode, 0 until the first lock */
    uint32_t vres;
    bool interlaced;
    uint32_t fps_x100;     /**< encoded frames per second, hundredths */
    uint32_t kbps;         /**< encoded bitrate, kbit/s */
    uint32_t mode_changes; /**< resolution switches handled since boot */
    uint32_t skipped_fps_x100; /**< frames dropped as unchanged, per second */
    uint32_t encode_us;        /**< mean time the encoder alone took per frame */
    uint32_t ppa_us;           /**< mean PPA colour-conversion time per frame (H.264) */
    uint32_t encoder_busy_pct; /**< share of wall clock spent in conversion + encode */
    uint8_t sys_status;    /**< raw TC358743 SYS_STATUS, for diagnostics */
    uint8_t input_hz;      /**< refresh rate the source sends, 0 when unknown */
    bool too_fast;         /**< the mode needs more than the CSI lanes carry */
    uint32_t audio_hz;     /**< HDMI audio sample rate, 0 when none comes */
    /**
     * How long the picture has been one flat colour, in ms; 0 when it is not.
     *
     * The text reader covers screens drawn from a character generator. This
     * covers the other kind of bad news - a Windows stop screen, a blanked
     * output, a desktop that died into its background - which has no grid to
     * read and is nearly all one colour. See capture_flat.c.
     */
    uint32_t flat_ms;
    /** The flat colour is black or nearly: a blanked output, not a stop screen. */
    bool flat_dark;
    /** Frames the CSI delivered since boot, whether or not anyone encoded them. */
    uint32_t frames;
    /** How long ago the last one landed, in ms; UINT32_MAX before the first. */
    uint32_t frame_age_ms;
    /** H.264 frames are rearranged on the CPU here (LT6911D below rev 3.0):
     *  fine at 720p, a few fps at 1080p. */
    bool h264_cpu;
    /** Latency through the device, averaged over the last second (ms): a
     *  frame landing until the loop takes it, publish until sent, and landing
     *  until sent; plus the worst landing-to-sent in that second. */
    uint32_t lag_wait_ms, lag_send_ms, lag_total_ms, lag_total_max_ms;
    /** Share of the configured quality in use, 25..100: lowered while a
     *  viewer's link cannot keep up. */
    uint32_t link_pct;
} kvm_video_status_t;

/**
 * Something else is holding PSRAM it could give back - the recorder's ring of
 * frames is the one that matters. `failed` is true when a codec has just failed
 * to get a buffer and will try once more; false when H.264 has simply closed.
 */
/** A viewer could not take a frame: its link is behind. */
void capture_link_miss(void);
/** Share of the configured quality to use now, 25..100. */
uint32_t capture_link_pct(void);

/** Latency samples, for the status: see kvm_video_status_t.lag_*. */
void capture_status_add_sent(uint32_t send_us, uint32_t total_us);

typedef void (*capture_memory_pressure_cb_t)(bool failed);
void capture_set_memory_pressure_cb(capture_memory_pressure_cb_t cb);

/**
 * The other way round: give back what an idle codec keeps for a quick restart
 * (MJPEG's 4.8 MB of output buffers while H.264 runs). For the recorder.
 */
void capture_release_idle_buffers(void);

/** One PSRAM block this size must stay free for screenshots (the byte-reorder
 *  buffer on pre-3.0 YUV boards, when not already held); 0 when not needed. */
size_t capture_psram_keep_block(void);

/**
 * While H.264 runs, the part of the codec region it does not use can hold the
 * recorder's ring. NULL when there is none of at least @p min bytes. Give it
 * back from the memory-pressure callback; MJPEG cannot open until it is back.
 */
void *capture_arena_borrow(size_t min, size_t *len);
void capture_arena_give_back(void *p);

/**
 * Probe the codecs and build the H.264 encoder while internal RAM is still in
 * one piece. Call early in boot, before the network starts. capture_start()
 * does it itself when this was not called.
 */
void capture_reserve_early(void);

void capture_start(void);

void capture_status_get(kvm_video_status_t *out);
bool capture_source_is_usb(void);

/** Raw form of the two counters above: frames since boot, esp_timer time of the last. */
void capture_frame_counter(uint32_t *frames, int64_t *last_us);

/**
 * Whether the bridge can see the source's +5 V, which tells a target that is
 * off from one that is on and sending nothing. The TC358743 can; the LT6911D
 * cannot, so on it "no signal" may just be a screen gone to sleep.
 */
bool capture_source_power_known(void);

/**
 * The CSI link as the receiver last saw it: whether the clock lane ran at high
 * speed (the bridge transmits), which lanes sat in stop state (LP-11), and the
 * PHY error bits. Sampled by the capture loop about once a second while frames
 * flow, and at every frame timeout, since the registers may only be read while
 * the receiver runs. @p age_ms is how long ago; false before the first sample.
 */
typedef struct {
    unsigned clk_hs, stop_d0, stop_d1, stop_clk;
    uint32_t phy_err;
} capture_csi_link_t;
bool capture_csi_link_last(capture_csi_link_t *out, uint32_t *age_ms);

/**
 * Offer the source a fresh start, asked for by a person: a hotplug cycle where
 * the bridge has one, otherwise a pulse on its reset pin. To the target either
 * looks like a monitor unplugged and plugged back in.
 */
esp_err_t capture_reconnect_source(void);

#define CAPTURE_USB_JPEG_UNAVAILABLE "Screenshots are unavailable during USB screen sharing."
#define CAPTURE_USB_LOCAL_FRAMES_UNAVAILABLE "Screen analysis and MJPEG are unavailable during USB screen sharing."

/**
 * The HDMI screen as a JPEG, on either codec. On success @p out is a PSRAM
 * buffer the caller frees. ESP_ERR_NOT_SUPPORTED during USB screen sharing,
 * ESP_ERR_NOT_FOUND with no signal, ESP_ERR_TIMEOUT when no frame came in time.
 */
esp_err_t capture_snapshot_jpeg(uint8_t **out, size_t *out_len, uint32_t timeout_ms);

/**
 * A part of the screen as a JPEG at full resolution: @p x, @p y, @p w, @p h in
 * the screen's pixels, rounded out to 16. @p w 0 is the whole screen, as
 * capture_snapshot_jpeg. Cut from the next captured frame, on either codec.
 */
esp_err_t capture_snapshot_jpeg_region(uint32_t x, uint32_t y, uint32_t w, uint32_t h, uint8_t **out,
                                       size_t *out_len, uint32_t timeout_ms);

/**
 * A small RGB565 copy of the screen, for a status display. Scaled by the PPA
 * from the next captured frame, keeping the aspect, to fit @p max_w x @p max_h
 * in steps of 1/16 (the PPA's) - so 1920x1080 into 240x240 is 240x135, and a
 * 1024 wide screen comes out 192 wide. Never scaled up.
 *
 * @param dst      at least max_w * max_h pixels; the picture is written with a
 *                 stride of *out_w
 * @param swap     write each pixel high byte first, as SPI panels take it
 * @return ESP_ERR_NOT_FOUND with no signal, ESP_ERR_NOT_SUPPORTED where the PPA
 *         cannot read the captured format (YUV422 before chip rev 3.0),
 *         ESP_ERR_TIMEOUT when no frame came in time
 */
esp_err_t capture_thumbnail(uint16_t *dst, int max_w, int max_h, bool swap, int *out_w,
                            int *out_h, uint32_t timeout_ms);

/** Called with the picture, w x h RGB565 at a stride of w, low byte first. */
typedef void (*capture_thumb_fn)(const uint16_t *px, int w, int h, void *ctx);

/** A part of the frame, in 1/4096 of its width and height. */
#define CAPTURE_AREA_ONE 4096
typedef struct {
    uint16_t x, y, w, h;
} capture_area_t;

/**
 * capture_thumbnail without the copy: @p fn gets the picture where the PPA put
 * it, and it holds still until @p fn returns. For a large panel, whose
 * picture is a megabyte: a second copy of it would not fit. @p fn runs on the
 * caller's task, and only when the result is ESP_OK.
 *
 * @p area, or NULL for the whole frame, is the part to show: a zoom. A part
 * may come out larger than it is in the frame, up to four times.
 */
esp_err_t capture_thumbnail_use(int max_w, int max_h, const capture_area_t *area, uint32_t timeout_ms,
                                capture_thumb_fn fn, void *ctx);

/** Where the PPA may put the picture itself: a box in a frame buffer of
    stride x rows pixels, turned through 180 degrees if @p turned (the box is
    then counted from the far corner). */
typedef struct {
    uint16_t *buf;
    size_t len;
    int stride, rows;
    int x, y, w, h;
    bool turned;
} capture_thumb_dst_t;

/**
 * capture_thumbnail_use in two halves, so that the wait for a frame runs
 * while the caller does something else. Ask, then take on the same task.
 *
 * With @p dst, a picture that comes out exactly dst->w x dst->h is written
 * there, and capture_thumbnail_take calls @p fn with px NULL. Any other size
 * comes in the capture's own buffer, as with capture_thumbnail_use. dst must
 * not be touched until the take.
 *
 * @p timeout_ms is how long to wait for another caller's request to finish.
 */
esp_err_t capture_thumbnail_ask(int max_w, int max_h, const capture_area_t *area, const capture_thumb_dst_t *dst,
                                uint32_t timeout_ms);

/** The answer to capture_thumbnail_ask, within @p timeout_ms. @p fn NULL
    drops it. A PPA already writing is waited for either way. */
esp_err_t capture_thumbnail_take(uint32_t timeout_ms, capture_thumb_fn fn, void *ctx);

/**
 * Open a persistent JPEG path for one VNC viewer. The returned bytes remain
 * valid until the next call; the caller must send them before asking again.
 */
esp_err_t capture_vnc_snapshot_begin(void);
esp_err_t capture_vnc_snapshot_next(const uint8_t **jpeg, size_t *jpeg_len, uint32_t timeout_ms);
void capture_vnc_snapshot_end(void);
/** Wait until the VNC frame started from the held capture buffer is encoded.
 *  The capture loop calls it before it lets the buffer go. */
void capture_vnc_snapshot_wait(void);
/** The JPEG quality (1-100) for the VNC frames that follow. */
void capture_vnc_snapshot_quality(int quality);

/**
 * The I2C master bus the capture bridge lives on (I2C_NUM_0, the board's
 * TC358743 SDA/SCL). Shared so an optional status OLED wired to the same two
 * lines can be probed and driven without any dedicated pins. NULL before the
 * capture hardware has been brought up.
 */
/**
 * Create the I2C bus the capture chip and the status OLED share, if it does not
 * exist yet. Safe to call more than once; call it early if anything other than
 * the capture path needs the bus before capture starts.
 */
esp_err_t capture_i2c_bus_init(void);

i2c_master_bus_handle_t capture_i2c_bus(void);

/** The HDMI bridge once capture has it running, NULL before (or with no chip). */
const kvm_bridge_t *capture_bridge(void);

/**
 * Hold the bridge for a few register accesses from outside capture (CEC).
 * The I2C bus lock has no priority inheritance, this mutex does: a capture
 * task waiting here lifts the holder instead of timing out behind it.
 */
bool capture_bridge_lock(uint32_t timeout_ms);
void capture_bridge_unlock(void);

#ifdef __cplusplus
}
#endif
