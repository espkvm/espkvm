/*
 * SPDX-FileCopyrightText: 2026 Jonathan Rowny
 * SPDX-FileCopyrightText: 2026 Evgenij Spitsyn and ESP-KVM contributors
 * SPDX-License-Identifier: Apache-2.0
 *
 * Derived from the p4kvm project: https://github.com/jrowny/p4kvm
 */
#include <string.h>
#include <stdlib.h>
#include <ctype.h>
#include "capture_priv.h"
#include "kvm_regions.h"

#include <inttypes.h>
#include <stdio.h>

#include "kvm_board.h"
#include "esp_cache.h"
#include "esp_check.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_private/esp_cache_private.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "sdkconfig.h"

#if !CONFIG_SPIRAM
#error "Enable CONFIG_SPIRAM (PSRAM): 1080p frame buffers need external RAM. See sdkconfig.defaults."
#endif

#include "driver/gpio.h"
#include "driver/i2c_master.h"
#include "driver/isp_core.h"
#include "esp_cam_ctlr.h"
#include "esp_cam_ctlr_csi.h"
#include "esp_ldo_regulator.h"
#include "esp_private/dw_gdma.h"
#include "hal/mipi_csi_types.h"
#include "soc/clk_tree_defs.h"
#include "soc/dw_gdma_struct.h"
#include "soc/isp_struct.h"
#include "soc/mipi_csi_bridge_struct.h"
#include "soc/mipi_csi_host_struct.h"

#include "kvm_caps.h"
#include "kvm_settings.h"
#include "kvm_bridge.h"

static esp_cam_ctlr_handle_t s_cam;
static isp_proc_handle_t s_isp_bypass;

static capture_ctx_t s_cap;
/* Frames the CSI finished since boot and when the last one landed, so a client
 * can tell a picture that is still arriving from a lock with nothing behind it.
 * Written in the ISR; never reset. Its own lock, ready before capture starts. */
static portMUX_TYPE s_frames_mu = portMUX_INITIALIZER_UNLOCKED;
static uint32_t s_frames_total;
static int64_t s_last_frame_us;
static int64_t s_fb_landed_us[CAPTURE_FB_COUNT];
/* When the DMA was handed each slot: the frame before it had just ended. */
static int64_t s_fb_started_us[CAPTURE_FB_COUNT];
static i2c_master_bus_handle_t s_i2c_bus; /* shared with an optional status OLED */

/*
 * Make the I2C bus, once, whoever asks first.
 *
 * It used to be created in the middle of bringing the capture chip up, which
 * meant the status OLED - which shares this bus and has no pins of its own -
 * could not attach until capture had started, some fourteen seconds into a
 * boot. Everything the panel exists to show before that was therefore invisible
 * on an OLED: most of all the reset-button window, which closes at nine seconds.
 *
 * Nothing about the bus itself needs the capture chip: it is two pins and a
 * peripheral. So it is made on demand and the capture path takes the same
 * handle when it gets there.
 */
esp_err_t capture_i2c_bus_init(void)
{
    if (s_i2c_bus) {
        return ESP_OK;
    }
    const i2c_master_bus_config_t cfg = {
        .i2c_port = I2C_NUM_0,
        .sda_io_num = KVM_BOARD_TC358743_I2C_SDA_GPIO,
        .scl_io_num = KVM_BOARD_TC358743_I2C_SCL_GPIO,
        .clk_source = I2C_CLK_SRC_DEFAULT,
        .glitch_ignore_cnt = 7,
        .intr_priority = 0,
        .trans_queue_depth = 0,
        .flags = {.enable_internal_pullup = 1},
    };
    return i2c_new_master_bus(&cfg, &s_i2c_bus);
}

i2c_master_bus_handle_t capture_i2c_bus(void)
{
    return s_i2c_bus;
}

const kvm_bridge_t *capture_bridge(void)
{
    return (s_cap.bridge.ops && kvm_cap_available(KVM_CAP_VIDEO)) ? &s_cap.bridge : NULL;
}


/*
 * Are there external pull-ups on the capture I2C at all?
 *
 * The internal ones are on, so both lines read high whether or not anything is
 * out there. An internal pull-down settles it: a real 10k pull-up on the other
 * end wins against the chip's ~45k, so the line stays high. If it falls, nothing
 * out there is holding the bus up - an add-on that is not seated, or its level
 * shifter with no power.
 */
static void log_i2c_pin_pulls(void)
{
    const int pins[2] = {KVM_BOARD_TC358743_I2C_SDA_GPIO, KVM_BOARD_TC358743_I2C_SCL_GPIO};
    const char *names[2] = {"SDA", "SCL"};
    for (int i = 0; i < 2; i++) {
        gpio_set_pull_mode(pins[i], GPIO_PULLDOWN_ONLY);
        vTaskDelay(pdMS_TO_TICKS(5));
        const int high = gpio_get_level(pins[i]);
        gpio_set_pull_mode(pins[i], GPIO_PULLUP_ONLY);
        ESP_LOGE(CAPTURE_LOG_TAG, "%s (GPIO %d) reads %s against an internal pull-down: %s",
                 names[i], pins[i], high ? "high" : "low",
                 high ? "an external pull-up is there" : "nothing out there pulls this line up");
    }
}

static void bridge_resetn_pulse(void)
{
#if CONFIG_KVM_TC358743_RST_GPIO >= 0
    const int rst = CONFIG_KVM_TC358743_RST_GPIO;
    /* Once. The pin is in the board's reserved list, and configuring it a
     * second time - which a reset used as a recovery does - only earns a
     * "conflict found for GPIO[18]" from the driver on every nudge. */
    static bool configured;
    if (!configured) {
        gpio_config_t io = {
            .pin_bit_mask = 1ULL << rst,
            .mode = GPIO_MODE_OUTPUT,
            .pull_up_en = GPIO_PULLUP_DISABLE,
            .pull_down_en = GPIO_PULLDOWN_DISABLE,
            .intr_type = GPIO_INTR_DISABLE,
        };
        ESP_ERROR_CHECK(gpio_config(&io));
        configured = true;
    }
    /* Which level holds the bridge in reset is the board's business: the
     * TC358743 has a RESETN, the LT6911D on M5Stack's add-on the other way
     * round, and driving the wrong one keeps the chip silent on I2C. */
#if CONFIG_KVM_BRIDGE_RST_ACTIVE_HIGH
    const int in_reset = 1;
#else
    const int in_reset = 0;
#endif
    gpio_set_level(rst, in_reset);
    vTaskDelay(pdMS_TO_TICKS(10));
    gpio_set_level(rst, !in_reset);
    vTaskDelay(pdMS_TO_TICKS(200));
    ESP_LOGI(CAPTURE_LOG_TAG, "capture board reset released on GPIO %d (%s)", rst,
             in_reset ? "active high" : "active low");
#else
    ESP_LOGW(CAPTURE_LOG_TAG, "capture RESETN not wired - waiting 500 ms for internal POR");
    vTaskDelay(pdMS_TO_TICKS(500));
#endif
}

static void wait_bridge_pixel_stream(const kvm_bridge_t *b, uint32_t timeout_ms)
{
    const uint32_t step = 50;
    uint32_t waited = 0;
    while (waited < timeout_ms) {
        /* Read the decoded flags rather than picking bits out of the status
         * byte: which bit means what is the chip's business, not ours. */
        kvm_bridge_timings_t t = {0};
        if (kvm_bridge_get_timings(b, &t) == ESP_OK && t.tmds && t.sync) {
            ESP_LOGI(CAPTURE_LOG_TAG, "HDMI ready SYS_STATUS=0x%02x after %u ms", t.sys_status,
                     waited);
            return;
        }
        vTaskDelay(pdMS_TO_TICKS(step));
        waited += step;
    }
    ESP_LOGW(CAPTURE_LOG_TAG, "HDMI lock wait %u ms - starting CSI anyway", (unsigned)timeout_ms);
}

static capture_csi_link_t s_link_last;
static int64_t s_link_at_us; /* 0: never sampled */

void capture_hw_csi_link(capture_csi_link_t *out)
{
    const uint32_t rx = MIPI_CSI_HOST.phy_rx.val;
    const uint32_t stop = MIPI_CSI_HOST.phy_stopstate.val;
    out->clk_hs = (rx >> 17) & 1u;
    out->stop_d0 = stop & 1u;
    out->stop_d1 = (stop >> 1) & 1u;
    out->stop_clk = (stop >> 16) & 1u;
    out->phy_err = MIPI_CSI_HOST.int_st_phy_fatal.val | MIPI_CSI_HOST.int_st_phy.val;
    s_link_last = *out; /* a torn read here costs one odd sample in a status JSON */
    s_link_at_us = esp_timer_get_time();
}

bool capture_csi_link_last(capture_csi_link_t *out, uint32_t *age_ms)
{
    const int64_t at = s_link_at_us;
    if (!at) {
        return false;
    }
    *out = s_link_last;
    *age_ms = (uint32_t)((esp_timer_get_time() - at) / 1000);
    return true;
}

#if CONFIG_KVM_TC358743_ADV_DEBUG
void capture_debug_csi_timeout(capture_ctx_t *c, unsigned bpp, size_t fb_bytes)
{
    const uint32_t gdma_64b = (uint32_t)(c->hres * c->vres * bpp / 64);
    uint32_t brg_fc = MIPI_CSI_BRIDGE.frame_cfg.val;
    uint32_t isp_fc = ISP.frame_cfg.val;
    unsigned brg_has_hsync = (unsigned)((brg_fc >> 24) & 1u);
    unsigned brg_vcheck = (unsigned)((brg_fc >> 25) & 1u);
    unsigned isp_ls = (unsigned)((isp_fc >> 29) & 1u);
    unsigned isp_le = (unsigned)((isp_fc >> 30) & 1u);
    ESP_LOGW(CAPTURE_LOG_TAG,
             "CSI stall: fb=%zu B expect, GDMA size=%" PRIu32 "x64b for %ux%u@%ubpp | get_new=%" PRIu32 " done=%" PRIu32
             " ping=%d done_fb=%p",
             fb_bytes, gdma_64b, (unsigned)c->hres, (unsigned)c->vres, bpp, c->csi_get_new_irqs,
             c->csi_dma_done_irqs, c->ping_fb_idx, (void *)c->done_fb);
    ESP_LOGW(CAPTURE_LOG_TAG, "  esp_cam: csi_transfer_size=%" PRIu32 "x64b (=hxvxin_bpp/64); RGB888 in_bpp=24, wire datatype must match", gdma_64b);
    /* Where the DMA stopped, and in which buffer: a frame that ends a few
     * kilobytes short shows here. From ZacharyLeahan/espkvm@b6534b0. */
    for (unsigned ch = 0; ch < 4; ++ch) {
        if (DW_GDMA.ch[ch].sar0.val != MIPI_CSI_BRG_MEM_BASE) {
            continue;
        }
        const uint32_t dst = DW_GDMA.ch[ch].dar0.val;
        ESP_LOGW(CAPTURE_LOG_TAG,
                 "  CSI DMA%u dst=%08" PRIx32 " block=%" PRIu32 " st0=%08" PRIx32 " st1=%08" PRIx32
                 " ctl0=%08" PRIx32 " ctl1=%08" PRIx32 " cfg0=%08" PRIx32 " cfg1=%08" PRIx32,
                 ch, dst, DW_GDMA.ch[ch].block_ts0.val, DW_GDMA.ch[ch].status0.val, DW_GDMA.ch[ch].status1.val,
                 DW_GDMA.ch[ch].ctl0.val, DW_GDMA.ch[ch].ctl1.val, DW_GDMA.ch[ch].cfg0.val,
                 DW_GDMA.ch[ch].cfg1.val);
        for (unsigned k = 0; k <= CAPTURE_FB_COUNT; ++k) {
            const uintptr_t base = (uintptr_t)(k < CAPTURE_FB_COUNT ? c->fb[k] : c->drop_fb);
            if (base && dst >= base && dst - base <= fb_bytes) {
                ESP_LOGW(CAPTURE_LOG_TAG, "  CSI DMA progress: buffer=%u offset=%zu of %zu (%zu short)", k,
                         (size_t)(dst - base), fb_bytes, fb_bytes - (size_t)(dst - base));
                break;
            }
        }
    }
    {
        uint32_t dtc = MIPI_CSI_BRIDGE.data_type_cfg.val;
        unsigned lo = (unsigned)(dtc & 0x3fu);
        unsigned hi = (unsigned)((dtc >> 8) & 0x3fu);
        ESP_LOGW(CAPTURE_LOG_TAG, "  BRG data_type filter min=0x%02x max=0x%02x (CSI-2 user: RGB888=0x24 YUV422_8b=0x1E ...)", lo, hi);
    }
    ESP_LOGW(CAPTURE_LOG_TAG, "  BRG frame_cfg=0x%08" PRIx32 " (vadr=%" PRIu32 " hadr=%" PRIu32 ") host_ctrl=0x%08" PRIx32
             " dtype_reg=0x%08" PRIx32,
             brg_fc, brg_fc & 0xfffu, (brg_fc >> 12) & 0xfffu, MIPI_CSI_BRIDGE.host_ctrl.val, MIPI_CSI_BRIDGE.data_type_cfg.val);
    ESP_LOGW(CAPTURE_LOG_TAG, "  BRG line packets: has_hsync=%u vadr_check=%u | ISP line packets: start=%u end=%u"
                            " (bridge counts exact rows/pixels, ISP counts row-1/pixel-1)",
             brg_has_hsync, brg_vcheck, isp_ls, isp_le);
    ESP_LOGW(CAPTURE_LOG_TAG, "  BRG csi_en=0x%08" PRIx32 " buf_flow=0x%08" PRIx32, MIPI_CSI_BRIDGE.csi_en.val,
             MIPI_CSI_BRIDGE.buf_flow_ctl.val);
    ESP_LOGW(CAPTURE_LOG_TAG, "  ISP frame_cfg=0x%08" PRIx32 " (vadr=%" PRIu32 " hadr=%" PRIu32 ") cntl=0x%08" PRIx32, isp_fc,
             isp_fc & 0xfffu, (isp_fc >> 12) & 0xfffu, ISP.cntl.val);
    {
        uint32_t ir = MIPI_CSI_BRIDGE.int_raw.val;
        uint32_t ist = MIPI_CSI_BRIDGE.int_st.val;
        uint32_t iena = MIPI_CSI_BRIDGE.int_ena.val;
        /* Raw, not status: these sources are mostly not enabled, so st reads 0. */
        uint32_t m = ir & 0x3fu;
        ESP_LOGW(CAPTURE_LOG_TAG, "  BRG int raw=0x%08" PRIx32 " st=0x%08" PRIx32 " ena=0x%08" PRIx32
                                 " | raw: vadr_gt:%u vadr_lt:%u discard:%u overrun:%u fifo_ovf:%u dma_upd:%u",
                 ir, ist, iena, (unsigned)(m >> 0) & 1u, (unsigned)(m >> 1) & 1u, (unsigned)(m >> 2) & 1u, (unsigned)(m >> 3) & 1u,
                 (unsigned)(m >> 4) & 1u, (unsigned)(m >> 5) & 1u);
    }
    {
        /* The bridge only ever sees what the host decodes, so when nothing
         * arrives the question is whether the source transmits at all. The
         * clock lane says it: in HS it is active, otherwise every lane sits in
         * stop state and the error counters stay clean. */
        uint32_t rx = MIPI_CSI_HOST.phy_rx.val;
        uint32_t stop = MIPI_CSI_HOST.phy_stopstate.val;
        ESP_LOGW(CAPTURE_LOG_TAG,
                 "  HOST phy_rx=0x%08" PRIx32 " (clk_hs=%u ulps_clk_not=%u) stopstate=0x%08" PRIx32
                 " (d0=%u d1=%u clk=%u) | err phy_fatal=0x%08" PRIx32 " pkt_fatal=0x%08" PRIx32 " phy=0x%08" PRIx32,
                 rx, (unsigned)((rx >> 17) & 1u), (unsigned)((rx >> 16) & 1u), stop, (unsigned)(stop & 1u),
                 (unsigned)((stop >> 1) & 1u), (unsigned)((stop >> 16) & 1u), MIPI_CSI_HOST.int_st_phy_fatal.val,
                 MIPI_CSI_HOST.int_st_pkt_fatal.val, MIPI_CSI_HOST.int_st_phy.val);
    }
    {
        uint32_t bfc = MIPI_CSI_BRIDGE.buf_flow_ctl.val;
        uint32_t drc = MIPI_CSI_BRIDGE.dma_req_cfg.val;
        ESP_LOGW(
            CAPTURE_LOG_TAG, "  BRG endian=0x%08" PRIx32 " dmablk_size=%" PRIu32 " dma_burst_len=%" PRIu32
                            " dma_upd_by_blk:%u buf_depth=%" PRIu32 " afull_th=%" PRIu32 " dma_interval=%" PRIu32,
            MIPI_CSI_BRIDGE.endian_mode.val, (uint32_t)MIPI_CSI_BRIDGE.dmablk_size.dmablk_size, drc & 0xfffu,
            (unsigned)((drc >> 12) & 1u), (bfc >> 16) & 0x3fffu, bfc & 0x3fffu,
            (uint32_t)MIPI_CSI_BRIDGE.dma_req_interval.dma_req_interval);
    }
}
#endif /* CONFIG_KVM_TC358743_ADV_DEBUG */

unsigned capture_csi_bpp(void)
{
    return capture_pixfmt()->bpp;
}

/* The bridge's own lane rate when it has one (the RK628 sends at a fixed
 * 1296), else the board's. The CSI receiver has to be set to the same. */
static uint32_t capture_lane_mbps(void)
{
    return s_cap.bridge.lane_mbps ? s_cap.bridge.lane_mbps : (uint32_t)KVM_BOARD_MIPI_LANE_MBPS;
}

void capture_fill_esp_cam_color_types(esp_cam_ctlr_csi_config_t *csi, esp_isp_processor_cfg_t *isp)
{
    const capture_pixfmt_t *pf = capture_pixfmt();
    csi->input_data_color_type = (cam_ctlr_color_t)pf->cam_color;
    csi->output_data_color_type = (cam_ctlr_color_t)pf->cam_color;
    isp->input_data_color_type = (isp_color_t)pf->isp_color;
    isp->output_data_color_type = (isp_color_t)pf->isp_color;
}

static void capture_configure_p4_csi_bridge(uint32_t hres, uint32_t vres)
{
    MIPI_CSI_BRIDGE.frame_cfg.hadr_num = hres;
    MIPI_CSI_BRIDGE.frame_cfg.vadr_num = vres;
    MIPI_CSI_BRIDGE.frame_cfg.has_hsync_e = 0u;
    MIPI_CSI_BRIDGE.frame_cfg.vadr_num_check = 0u;
    const uint32_t csi_dt = capture_pixfmt()->csi_dt;
    MIPI_CSI_BRIDGE.data_type_cfg.data_type_min = csi_dt;
    MIPI_CSI_BRIDGE.data_type_cfg.data_type_max = csi_dt;
    MIPI_CSI_BRIDGE.int_clr.val = 0x3fu;

#if CAPTURE_DIRECT_ENCODE
    /*
     * rev >= 3.0 only: the CSI bridge has a colour-mode block (absent on rev < 3.0)
     * that sits in the DMA path when the ISP is bypassed. For a UYVY stream the
     * esp_cam driver leaves it at its reset defaults - input RGB888, YUV422 packing
     * YVYU, bypass on - because it early-returns once input==output colour type
     * (esp_cam_ctlr_csi.c). A UYVY stream then gets lane-routed as YVYU/RGB, which
     * shows as neon/inverted colour with chroma-period vertical banding. Program the
     * block explicitly for a YUV422 UYVY identity so native UYVY lands in DRAM - the
     * order both encoders consume. rev < 3.0 has no such block, hence the gate.
     */
    if (capture_pixfmt()->csi_dt == 0x1eu) {
        /* Keep the converter in bypass - passthrough preserves full resolution
         * (the active YUV422->YUV422 path halves horizontal res). Bypass ignores
         * the packing hint and this CSI's DMA packs bytes reversed within the
         * 32-bit word (the same reason RGB888 lands as BGR), so the wire's U Y V Y
         * arrives as Y V Y U -> acid. An 8-bit (full 32-bit byte) swap turns it
         * back into native UYVY, which is what both encoders read. */
        MIPI_CSI_BRIDGE.host_cm_ctrl.csi_host_cm_en = 1;
        MIPI_CSI_BRIDGE.host_cm_ctrl.csi_host_cm_bypass = 1;
        MIPI_CSI_BRIDGE.host_cm_ctrl.csi_host_cm_8bit_swap = 1;
    }
#endif
}

/*
 * The frame gate: the CSI bridge closed as each frame lands, so frames nobody
 * will encode never reach PSRAM.
 *
 * On the M5Stack board the bridge sends 60 frames a second and every one of
 * them lands in PSRAM - about 250 MB/s at 1080p, most of what the memory can
 * do - while the encoder takes 5 to 8. So the gate is closed as each frame
 * lands, and opened again once the capture loop has taken it, so the next one
 * lands while this one is encoded. The PHY and the LT6911D are not touched:
 * only the gate between the receiver and the DMA. Opened mid-frame, the bridge
 * waits for the next frame start: the picture stays whole. Measured at
 * 1080p60: H.264 5.5 -> 7.2 fps, MJPEG 9.6 -> 11.0; at 1080p30 H.264 7.0 ->
 * 7.75. Only above 720p there: the loop is fast (MJPEG 40 ms a frame), and
 * waiting for the next frame to start costs more than the memory saves - MJPEG
 * 720p60 fell from 19 to 12 fps with the gate.
 *
 * Elsewhere the capture loop turns it on and off itself (capture_loop.c,
 * early encode at 1080p50).
 */
static volatile bool s_gate_closed;
static volatile bool s_gate_on;
static volatile bool s_idle; /* nobody needs every frame: see capture_hw_idle() */
static volatile int64_t s_gate_opened_us;

void capture_hw_frame_gate_open(void)
{
    if (s_gate_closed) {
        s_gate_opened_us = esp_timer_get_time();
        s_gate_closed = false;
        MIPI_CSI_BRIDGE.csi_en.csi_brg_en = 1;
    }
}

void capture_hw_frame_gate_set(bool on)
{
    s_gate_on = on;
    if (!on) {
        capture_hw_frame_gate_open();
    }
}

/*
 * With nobody watching, the frames still land in PSRAM 30 or 60 times a
 * second, some 125 MB/s at 1080p30, for the few the idle readers take. Idle,
 * the gate closes after each frame and the loop opens it only when it wants
 * the next one.
 */
void capture_hw_idle(bool idle)
{
    s_idle = idle;
    if (!idle) {
        capture_hw_frame_gate_open();
    }
}

bool capture_hw_gate_closed(void)
{
    return s_gate_closed;
}

int64_t capture_hw_gate_opened_us(void)
{
    return s_gate_opened_us;
}

static bool IRAM_ATTR cam_on_get_new(esp_cam_ctlr_handle_t h, esp_cam_ctlr_trans_t *trans, void *ud)
{
    (void)h;
    (void)ud;
    capture_ctx_t *c = (capture_ctx_t *)ud;
    (void)__sync_add_and_fetch(&c->csi_get_new_irqs, 1);
    /* Pick a buffer that is not the one we are already filling, not the newest
     * completed one (a consumer may be about to take it), and not one a consumer
     * holds. If none qualifies, the frame goes to drop_fb and is lost. See
     * capture_priv.h. */
    portENTER_CRITICAL_ISR(&c->fb_lock);
    int pick = -1;
    for (int k = 0; k < CAPTURE_FB_COUNT; k++) {
        if (k != c->write_fb_idx && k != c->ready_fb_idx && k != c->held_fb_idx) {
            pick = k;
            break;
        }
    }
    c->write_fb_idx = pick;
    if (pick >= 0) {
        s_fb_started_us[pick] = esp_timer_get_time();
    }
    portEXIT_CRITICAL_ISR(&c->fb_lock);
    trans->buffer = pick >= 0 ? c->fb[pick] : c->drop_fb;
    trans->buflen = c->frame_bytes;
    return false;
}

static bool IRAM_ATTR cam_on_done(esp_cam_ctlr_handle_t h, esp_cam_ctlr_trans_t *trans, void *ud)
{
    (void)h;
    capture_ctx_t *c = (capture_ctx_t *)ud;
    (void)__sync_add_and_fetch(&c->csi_dma_done_irqs, 1);
    /* A frame written to drop_fb matches no ring slot and is ignored here. */
    if (trans && trans->buffer) {
        portENTER_CRITICAL_ISR(&s_frames_mu);
        s_frames_total++;
        s_last_frame_us = esp_timer_get_time();
        portEXIT_CRITICAL_ISR(&s_frames_mu);
        int idx = -1;
        for (int k = 0; k < CAPTURE_FB_COUNT; k++) {
            if (trans->buffer == c->fb[k]) {
                idx = k;
                break;
            }
        }
        if (idx >= 0) {
            s_fb_landed_us[idx] = s_last_frame_us;
            portENTER_CRITICAL_ISR(&c->fb_lock);
            c->ready_fb_idx = idx;
            portEXIT_CRITICAL_ISR(&c->fb_lock);
            c->done_fb = trans->buffer;
            /* Close the bridge until the loop wants the next frame; see
             * capture_hw_frame_gate_open(). The DMA is already set up for the
             * next buffer and waits. */
            if (s_gate_on || s_idle) {
                MIPI_CSI_BRIDGE.csi_en.csi_brg_en = 0;
                s_gate_closed = true;
            }
        }
    }
    BaseType_t high_task_woken = pdFALSE;
    if (c->csi_done_sem) {
        (void)xSemaphoreGiveFromISR(c->csi_done_sem, &high_task_woken);
    }
    return high_task_woken;
}

/*
 * esp_cam_ctlr derives its GDMA transfer length from h_res * v_res * bpp at
 * creation time, so a resolution change means building a new controller - only
 * rewriting the bridge registers would leave the DMA expecting the old frame
 * size and every capture would time out.
 */
/*
 * Keep the DW-GDMA group alive across capture restarts.
 *
 * Deleting a channel in IDF 6.1 releases the group before it frees the
 * channel's interrupt (channel_destroy in dw_gdma.c). With the CSI channel as
 * the only one, the release clears hal->dev, turns the clock off and frees the
 * group; a GDMA interrupt that lands before esp_intr_free then reads through a
 * NULL dev. Seen on a P4-ETH: Load access fault in dw_gdma_channel_default_isr
 * right after a mode change restarted capture.
 *
 * One idle channel that is never started holds a reference on the group, so a
 * late interrupt finds a live group. It has no interrupt of its own.
 */
static void gdma_hold_group(void)
{
    static dw_gdma_channel_handle_t s_hold;
    if (s_hold) {
        return;
    }
    dw_gdma_channel_alloc_config_t cfg = {
        .src = {.block_transfer_type = DW_GDMA_BLOCK_TRANSFER_CONTIGUOUS,
                .role = DW_GDMA_ROLE_MEM,
                .num_outstanding_requests = 1},
        .dst = {.block_transfer_type = DW_GDMA_BLOCK_TRANSFER_CONTIGUOUS,
                .role = DW_GDMA_ROLE_MEM,
                .num_outstanding_requests = 1},
        .flow_controller = DW_GDMA_FLOW_CTRL_SELF,
        .chan_priority = 0,
    };
    esp_err_t err = dw_gdma_new_channel(&cfg, &s_hold);
    if (err != ESP_OK) {
        ESP_LOGW(CAPTURE_LOG_TAG, "gdma hold channel: %s", esp_err_to_name(err));
        s_hold = NULL;
    }
}

static esp_err_t csi_create(capture_ctx_t *c, uint32_t hres, uint32_t vres)
{
    esp_cam_ctlr_csi_config_t csi_cfg = {
        .ctlr_id = 0,
        .clk_src = MIPI_CSI_PHY_CLK_SRC_DEFAULT,
        .h_res = hres,
        .v_res = vres,
        .data_lane_num = 2,
        .lane_bit_rate_mbps = capture_lane_mbps(),
        .queue_items = CAPTURE_FB_COUNT,
        .byte_swap_en = false,
        /* No driver backup buffer: cam_on_get_new always hands one back, drop_fb
         * when every ring slot is spoken for. The driver's would be 6 MB freed
         * and allocated again on every restart - seen failing on a P4-ETH once
         * PSRAM had fragmented, which left capture dead until a reboot. */
        .bk_buffer_dis = true,
    };
    esp_isp_processor_cfg_t isp_cfg = {
        .clk_src = ISP_CLK_SRC_DEFAULT,
        .clk_hz = 80 * 1000000,
        .input_data_source = ISP_INPUT_DATA_SOURCE_CSI,
        .yuv_range = ISP_COLOR_RANGE_LIMIT,
        .yuv_std = ISP_YUV_CONV_STD_BT709,
        .has_line_start_packet = false,
        .has_line_end_packet = false,
        .h_res = hres,
        .v_res = vres,
        .bayer_order = COLOR_RAW_ELEMENT_ORDER_BGGR,
        .intr_priority = 0,
        .flags = {.bypass_isp = true, .byte_swap_en = false},
    };
    capture_fill_esp_cam_color_types(&csi_cfg, &isp_cfg);

    gdma_hold_group();
    ESP_RETURN_ON_ERROR(esp_cam_new_csi_ctlr(&csi_cfg, &s_cam), CAPTURE_LOG_TAG, "csi ctlr");
    /* Before rev 3.0 PSRAM bandwidth is the ceiling above 720p: frames nobody
     * encodes only take it from the encoder. Measured on a P4-ETH rev 1.3 at
     * 1080p30, the same picture both ways: H.264 7.2 -> 8.4 fps, encode
     * 57 -> 48 ms; MJPEG encode 54 -> 47 ms. On rev 3.x, where the encoder is
     * the limit, it made things worse (Function EV, 720p60 and 1080p30), so it
     * stays off there. */
    s_gate_on = CAPTURE_YUV_CODE && hres * vres > 1280u * 720u;
    s_gate_closed = false;

    esp_cam_ctlr_evt_cbs_t cbs = {
        .on_get_new_trans = cam_on_get_new,
        .on_trans_finished = cam_on_done,
    };
    ESP_RETURN_ON_ERROR(esp_cam_ctlr_register_event_callbacks(s_cam, &cbs, c), CAPTURE_LOG_TAG, "cbs");
    ESP_RETURN_ON_ERROR(esp_cam_ctlr_enable(s_cam), CAPTURE_LOG_TAG, "cam enable");
    ESP_RETURN_ON_ERROR(esp_isp_new_processor(&isp_cfg, &s_isp_bypass), CAPTURE_LOG_TAG, "isp");
    ISP.cntl.isp_en = 0;
    capture_configure_p4_csi_bridge(hres, vres);
    return ESP_OK;
}

/*
 * Park the capture DMA before a warm restart.
 *
 * The CSI receiver writes every frame into PSRAM over AXI, and with a live
 * source it is busy nearly all the time. A warm esp_restart() does not
 * power-cycle it: IDF aborts the channel and resets the CPUs, which can cut a
 * burst in half, and a started AXI transaction cannot be cancelled - IDF says
 * as much in esp_system_reset_modules_on_exit(). The next boot then hangs
 * before it logs anything, until the RTC watchdog resets the board; after an
 * OTA that reads as "the new image does not run" and it is rolled back.
 *
 * Stopping the receiver closes the bridge first and then disables the channel,
 * so it ends where it is allowed to. Called from __wrap_esp_restart(); a panic
 * goes straight to esp_restart_noos() and cannot be helped this way.
 */
void capture_hw_quiesce(void)
{
    if (s_cam) {
        (void)esp_cam_ctlr_stop(s_cam);
    }
}

static void csi_destroy(void)
{
    if (s_cam) {
        (void)esp_cam_ctlr_stop(s_cam);
        (void)esp_cam_ctlr_disable(s_cam);
        (void)esp_cam_ctlr_del(s_cam);
        s_cam = NULL;
    }
    if (s_isp_bypass) {
        (void)esp_isp_del_processor(s_isp_bypass);
        s_isp_bypass = NULL;
    }
}

bool capture_tc_lock(capture_ctx_t *c, uint32_t timeout_ms)
{
    if (!c || !c->tc_mu) {
        return false;
    }
    return xSemaphoreTake(c->tc_mu, pdMS_TO_TICKS(timeout_ms)) == pdTRUE;
}

void capture_tc_unlock(capture_ctx_t *c)
{
    if (c && c->tc_mu) {
        xSemaphoreGive(c->tc_mu);
    }
}

bool capture_bridge_lock(uint32_t timeout_ms)
{
    return capture_tc_lock(&s_cap, timeout_ms);
}

void capture_bridge_unlock(void)
{
    capture_tc_unlock(&s_cap);
}

/*
 * What the CSI link can carry: two lanes at the board's lane rate. CSI sends
 * active pixels only, so blanking does not count. Over this the receiver gets
 * no frames at all - not fewer - and the log fills with timeouts that no
 * recovery can fix.
 */
#define CSI_LANES 2u

static uint64_t mode_pixel_rate(const kvm_bridge_timings_t *t)
{
    return (uint64_t)t->hact * t->vact * t->hz;
}

static uint64_t csi_pixel_capacity(void)
{
    return (uint64_t)CSI_LANES * capture_lane_mbps() * 1000000u / capture_csi_bpp();
}

/* "1920x1080p60", or "1920x1080p" when the rate is not known. */
static void mode_name(char *out, size_t len, uint32_t w, uint32_t h, const kvm_bridge_timings_t *t)
{
    if (t->hz) {
        snprintf(out, len, "%lux%lu%s%u", (unsigned long)w, (unsigned long)h,
                 t->interlaced ? "i" : "p", t->hz);
    } else {
        snprintf(out, len, "%lux%lu%s", (unsigned long)w, (unsigned long)h, t->interlaced ? "i" : "p");
    }
}

/* The monitor's name and IDs from the settings. Anything that does not fit
 * the EDID's format stays at the built-in value. */
static void edid_id_from_settings(kvm_bridge_edid_id_t *id)
{
    memset(id, 0, sizeof(*id));
    const int32_t mode = kvm_setting_int("edid_ident");
    if (mode == 1) { /* Plain */
        strlcpy(id->name, "HDMI", sizeof(id->name));
        id->has_product = id->has_serial = true;
        return;
    }
    if (mode != 2) {
        return;
    }
    const char *m = kvm_setting_str("edid_mfr");
    if (strlen(m) == 3 && isalpha((unsigned char)m[0]) && isalpha((unsigned char)m[1]) &&
        isalpha((unsigned char)m[2])) {
        for (int i = 0; i < 3; i++) {
            id->mfr[i] = (char)toupper((unsigned char)m[i]);
        }
    } else if (m[0]) {
        ESP_LOGW(CAPTURE_LOG_TAG, "monitor maker '%s' is not 3 letters, keeping ESP", m);
    }
    size_t n = 0;
    for (const char *c = kvm_setting_str("edid_name"); *c && n < 13; c++) {
        if (*c >= 0x20 && *c <= 0x7e) {
            id->name[n++] = *c;
        }
    }
    char *end;
    const char *p = kvm_setting_str("edid_product");
    const unsigned long prod = strtoul(p, &end, 16);
    if (*p && *end == '\0' && prod <= 0xFFFF) {
        id->product = (uint16_t)prod;
        id->has_product = true;
    }
    const char *sn = kvm_setting_str("edid_serial");
    const unsigned long long ser = strtoull(sn, &end, 10);
    if (*sn && *end == '\0' && ser <= 0xFFFFFFFFull) {
        id->serial = (uint32_t)ser;
        id->has_serial = true;
    }
}

capture_ctx_t *capture_hw_init_start(void)
{
    esp_ldo_channel_handle_t ldo = NULL;
    esp_ldo_channel_config_t ldo_cfg = {
        .chan_id = KVM_BOARD_MIPI_LDO_CHAN_ID,
        .voltage_mv = KVM_BOARD_MIPI_LDO_VOLTAGE_MV,
    };
    ESP_ERROR_CHECK(esp_ldo_acquire_channel(&ldo_cfg, &ldo));

    bridge_resetn_pulse();

    /* Usually already made - the display asks for it seconds before this. */
    ESP_ERROR_CHECK(capture_i2c_bus_init());
    i2c_master_bus_handle_t i2c_bus = s_i2c_bus;

    /* A missing capture card must not take the whole device down: without it the
     * KVM still serves HID, and the web UI explains what is wrong. */
    esp_err_t probe_err = kvm_bridge_detect(i2c_bus, &s_cap.bridge);
    if (probe_err != ESP_OK) {
        /* Nothing answered, so say the thing an operator can act on: the board
           or its ribbon, not an error code. Any other failure keeps the code. */
        if (probe_err == ESP_ERR_NOT_FOUND) {
            /* If something did answer, the ribbon is fine and the driver is the
               thing that is missing - say that instead of sending someone to
               reseat a cable that is already seated. */
            char found[96];
            char board[128];
            if (kvm_bridge_scan_split(i2c_bus, found, sizeof(found), board, sizeof(board)) > 0) {
                kvm_cap_report(KVM_CAP_VIDEO, false,
                               "a chip answers on the capture bus (%s) but no driver here knows it",
                               found + 1);
            } else if (board[0]) {
                /* Only the board's own chips answered: the capture board is
                   still the one missing, so say that, and what did answer. */
                ESP_LOGE(CAPTURE_LOG_TAG, "no capture bridge; the board's own chips answer: %s",
                         board);
                kvm_cap_report(KVM_CAP_VIDEO, false,
                               "no capture board - check its ribbon (%s is on this board, not it)",
                               board);
            } else {
                kvm_cap_report(KVM_CAP_VIDEO, false,
                               "no capture board found - check the ribbon between it and the device");
            }
        } else {
            kvm_cap_report(KVM_CAP_VIDEO, false, "capture bridge not responding on I2C (%s)",
                           esp_err_to_name(probe_err));
        }
        log_i2c_pin_pulls();
        ESP_LOGE(CAPTURE_LOG_TAG, "bridge detect failed: %s", esp_err_to_name(probe_err));
        return NULL;
    }
    /* Before anything sizes a frame: the bridge decides the pixel format on a
     * rev < 3.0 image (capture_pixfmt.c). A YUV422-only bridge there means
     * MJPEG only - the H.264 encoder on this revision is fed RGB through the
     * PPA, and the PPA cannot make its input from YUV422. */
    capture_pixfmt_select(s_cap.bridge.yuv422_only);
#if CAPTURE_YUV_CODE && !CAPTURE_YUV_SWAP
    if (capture_pixfmt()->swap_bytes) {
        ESP_LOGI(CAPTURE_LOG_TAG, "%s sends YUV422: MJPEG only on this chip revision", s_cap.bridge.name);
        kvm_cap_report(KVM_CAP_H264, false,
                       "the %s sends only YUV422, and before chip rev 3.0 the H.264 encoder needs RGB",
                       s_cap.bridge.name);
    }
#endif
    /* The setting's choices are in the same order as the driver's enum. Only
     * a 16-bit capture can take 1080p50 (see tools/gen_edid.py), the default;
     * a 24-bit one offered it would show nothing, so it gets "full". */
    int32_t edid_choice = kvm_setting_int("edid_prof");
    if (edid_choice == KVM_BRIDGE_EDID_FULL_16BPP && capture_csi_bpp() != 16) {
        ESP_LOGI(CAPTURE_LOG_TAG, "EDID 1080p50 needs a 16-bit capture; offering \"full\"");
        edid_choice = KVM_BRIDGE_EDID_FULL;
    }
    (void)kvm_bridge_set_edid_profile(&s_cap.bridge, (kvm_bridge_edid_profile_t)edid_choice);
    kvm_bridge_edid_id_t edid_id;
    edid_id_from_settings(&edid_id);
    (void)kvm_bridge_set_edid_id(&s_cap.bridge, &edid_id);
    if (s_cap.bridge.ops->set_edid_profile) {
        kvm_cap_report(KVM_CAP_EDID, true, NULL);
    } else {
        kvm_cap_report(KVM_CAP_EDID, false, "the %s holds its own EDID",
                       s_cap.bridge.name);
    }

    probe_err = kvm_bridge_init_streaming(&s_cap.bridge);
    if (probe_err != ESP_OK) {
        kvm_cap_report(KVM_CAP_VIDEO, false, "%s init failed (%s)", s_cap.bridge.name,
                       esp_err_to_name(probe_err));
        ESP_LOGE(CAPTURE_LOG_TAG, "%s init failed: %s", s_cap.bridge.name, esp_err_to_name(probe_err));
        return NULL;
    }

    /* Select the bridge's CSI-2 pixel packing to match the active profile. init
     * leaves it at RGB888; the direct-encode profile wants native UYVY422 (0x1e).
     * The bridge remembers this and re-applies it after every HDMI recovery. On
     * the RGB888 profile this is a no-op, so the rev < 3.0 board is unaffected. */
    kvm_bridge_set_csi_uyvy422(&s_cap.bridge, capture_pixfmt()->csi_dt == 0x1eu);

    s_cap.tc_mu = xSemaphoreCreateMutex();
    if (!s_cap.tc_mu) {
        ESP_LOGE(CAPTURE_LOG_TAG, "bridge mutex");
        return NULL;
    }

    size_t align = 0;
    ESP_ERROR_CHECK(esp_cache_get_alignment(MALLOC_CAP_SPIRAM | MALLOC_CAP_DMA, &align));
    const uint32_t caps = MALLOC_CAP_DMA | MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT;
    /* One slot more than the ring: the last is drop_fb. Sized by the format the
     * bridge chose, not the build's largest: a rev < 3.0 image meeting a
     * YUV422-only bridge needs two bytes a pixel, and the 6 MB that saves is
     * what the reorder buffer for the JPEG engine lives on. */
    const size_t max_frame =
        (size_t)CAPTURE_MAX_H_RES * (size_t)CAPTURE_MAX_V_ALLOC * (size_t)capture_pixfmt_bytes();
    uint8_t *blk = heap_caps_aligned_calloc(align, CAPTURE_FB_COUNT + 1u, max_frame, caps);
    if (!blk) {
        ESP_LOGE(CAPTURE_LOG_TAG, "CSI frame buffer alloc failed (%ux%zu bytes) - PSRAM exhausted",
                 CAPTURE_FB_COUNT + 1u, max_frame);
        kvm_cap_report(KVM_CAP_VIDEO, false, "no PSRAM for %ux%u frame buffers", CAPTURE_MAX_H_RES,
                       CAPTURE_MAX_V_RES);
        return NULL;
    }
    for (int i = 0; i < CAPTURE_FB_COUNT; i++) {
        s_cap.fb[i] = blk + ((size_t)i * max_frame);
    }
    s_cap.drop_fb = blk + ((size_t)CAPTURE_FB_COUNT * max_frame);
    s_cap.ping_fb_idx = 0;
    s_cap.done_fb = NULL;
    s_cap.fb_lock = (portMUX_TYPE)portMUX_INITIALIZER_UNLOCKED;
    s_cap.write_fb_idx = -1;
    s_cap.ready_fb_idx = -1;
    s_cap.held_fb_idx = -1;
    s_cap.csi_dma_done_irqs = 0;
    s_cap.csi_get_new_irqs = 0;

    ESP_LOGI(CAPTURE_LOG_TAG, "CSI %s %ubpp ring %ux%zu bytes for up to %ux%u (align %zu)",
             capture_pixfmt()->name, capture_pixfmt()->bpp, CAPTURE_FB_COUNT, max_frame,
             CAPTURE_MAX_H_RES, CAPTURE_MAX_V_RES, align);

    s_cap.csi_done_sem = xSemaphoreCreateCounting(32, 0);
    if (!s_cap.csi_done_sem) {
        ESP_LOGE(CAPTURE_LOG_TAG, "CSI done sem");
        return NULL;
    }

    ESP_ERROR_CHECK(kvm_bridge_enable_hdmi_output(&s_cap.bridge));
    wait_bridge_pixel_stream(&s_cap.bridge, 5000);

    /* Start in whatever mode the source is actually sending. A machine that is
     * still in its firmware screens will not be at 1080p. */
    uint32_t hres = CAPTURE_MAX_H_RES;
    uint32_t vres = CAPTURE_MAX_V_RES;
    kvm_bridge_timings_t t = {0};
    const bool got = kvm_bridge_get_timings(&s_cap.bridge, &t) == ESP_OK && kvm_bridge_timings_valid(&t);
    /* The buffers are sized for CAPTURE_MAX; a bigger mode (1920x1200, or a
     * source that ignores the EDID) would be written past them. Start at the
     * maximum and let the mode check refuse it, as it does after boot. Found
     * by ZacharyLeahan in his fork. */
    if (got && (t.hact > CAPTURE_MAX_H_RES || t.vact > CAPTURE_MAX_V_RES || t.hact < 320u || t.vact < 200u)) {
        ESP_LOGW(CAPTURE_LOG_TAG, "input %ux%u is out of range - starting at %ux%u", t.hact, t.vact, hres, vres);
    } else if (got) {
        hres = t.hact;
        vres = t.vact;
        s_cap.signal_present = true;
        capture_status_set_signal(true, t.sys_status);
        char mode[32];
        mode_name(mode, sizeof(mode), t.hact, t.vact, &t);
        ESP_LOGI(CAPTURE_LOG_TAG, "input %s (htotal %u vtotal %u)", mode, t.htotal, t.vtotal);
    } else {
        ESP_LOGW(CAPTURE_LOG_TAG, "no HDMI signal yet - starting at %ux%u", hres, vres);
    }

    esp_err_t er = csi_create(&s_cap, hres, vres);
    if (er != ESP_OK) {
        kvm_cap_report(KVM_CAP_VIDEO, false, "CSI receiver setup failed (%s)", esp_err_to_name(er));
        return NULL;
    }
    s_cap.hres = hres;
    s_cap.vres = vres;
    s_cap.frame_bytes = (size_t)hres * (size_t)vres * capture_pixfmt_bytes();
    capture_status_set_mode(hres, vres, t.interlaced);

    ESP_ERROR_CHECK(esp_cam_ctlr_start(s_cam));
    ESP_LOGI(CAPTURE_LOG_TAG, "capture running at %ux%u", hres, vres);

    kvm_cap_report(KVM_CAP_VIDEO, true, NULL);
    return &s_cap;
}

/* Reset the frame-ring bookkeeping and adopt a new mode. CSI is torn down before
 * this runs, so no ISR races these resets. */
static void capture_ctx_reset_ring(capture_ctx_t *c, uint32_t hres, uint32_t vres)
{
    c->ping_fb_idx = 0;
    c->done_fb = NULL;
    c->write_fb_idx = -1;
    c->ready_fb_idx = -1;
    c->held_fb_idx = -1;
    c->csi_dma_done_irqs = 0;
    c->csi_get_new_irqs = 0;
    c->hres = hres;
    c->vres = vres;
    c->frame_bytes = (size_t)hres * (size_t)vres * capture_pixfmt_bytes();
}

esp_err_t capture_hw_apply_mode(capture_ctx_t *c, uint32_t hres, uint32_t vres)
{
    ESP_RETURN_ON_FALSE(c, ESP_ERR_INVALID_ARG, CAPTURE_LOG_TAG, "ctx");
    ESP_RETURN_ON_FALSE(hres >= 320u && vres >= 200u && hres <= CAPTURE_MAX_H_RES &&
                            vres <= CAPTURE_MAX_V_RES,
                        ESP_ERR_INVALID_ARG, CAPTURE_LOG_TAG, "mode %ux%u out of range", hres, vres);

    const bool same_mode = (hres == c->hres && vres == c->vres);
    ESP_LOGI(CAPTURE_LOG_TAG, "%s %ux%u", same_mode ? "restarting capture at" : "switching to", hres,
             vres);

    csi_destroy();

    while (xSemaphoreTake(c->csi_done_sem, 0) == pdTRUE) {
        /* Completions from the previous mode describe frames of the wrong size. */
    }
    capture_ctx_reset_ring(c, hres, vres);

    esp_err_t er = csi_create(c, hres, vres);
    if (er != ESP_OK) {
        ESP_LOGE(CAPTURE_LOG_TAG, "csi_create for %ux%u: %s", hres, vres, esp_err_to_name(er));
        return er;
    }
    er = esp_cam_ctlr_start(s_cam);
    if (er != ESP_OK) {
        ESP_LOGE(CAPTURE_LOG_TAG, "esp_cam_ctlr_start: %s", esp_err_to_name(er));
        return er;
    }
    capture_status_set_mode(hres, vres, false);
    return ESP_OK;
}

static void capture_drain_csi_done_sem(SemaphoreHandle_t sem)
{
    if (!sem) {
        return;
    }
    while (xSemaphoreTake(sem, 0) == pdTRUE) {
    }
}

static esp_err_t bridge_nudge(capture_ctx_t *c);

/* Recoveries since frames last flowed. */
static unsigned s_recover_runs;

void capture_hw_frames_flowing(void)
{
    s_recover_runs = 0;
}

/*
 * A bridge with no hotplug line of its own gets its reset pin instead, but only
 * for a stall that lasts: each reset looks like a monitor unplugged to the
 * target. Tries 4, 8 ... 64 (about 30 s of no frames first), then every 64th.
 * The LT6911D needs it: on an M5Stack it kept a valid 1080p mode but sent no
 * frames for hours, and CSI rebuilds every 8 s never touched the chip. A
 * single missed frame is common there and a CSI rebuild alone cures it;
 * resetting on the first try replugged the target's monitor four times an
 * hour (2026-09-25).
 */
static bool recover_resets_chip(void)
{
    const unsigned n = ++s_recover_runs;
    if (n < 4) {
        return false;
    }
    return n <= 64 ? (n & (n - 1)) == 0 : n % 64 == 0;
}

esp_err_t capture_hw_hdmi_recover(capture_ctx_t *c)
{
    ESP_RETURN_ON_FALSE(c && c->bridge.ops && c->csi_done_sem, ESP_ERR_INVALID_ARG, CAPTURE_LOG_TAG, "ctx");

    ESP_LOGW(CAPTURE_LOG_TAG, "recovering: CSI teardown -> HDMI hotplug -> MIPI reapply -> restart");

    csi_destroy();
    capture_drain_csi_done_sem(c->csi_done_sem);

    if (!capture_tc_lock(c, 2000)) {
        ESP_LOGW(CAPTURE_LOG_TAG, "recover: bridge busy");
        return ESP_ERR_TIMEOUT;
    }
    esp_err_t er = ESP_OK;
    if (kvm_bridge_has_hotplug_reset(&c->bridge) || recover_resets_chip()) {
        er = bridge_nudge(c);
    }
    if (er != ESP_OK) {
        ESP_LOGW(CAPTURE_LOG_TAG, "hotplug reset: %s", esp_err_to_name(er));
    }
    wait_bridge_pixel_stream(&c->bridge, 5000);
    er = kvm_bridge_reapply_csi_path(&c->bridge);
    if (er != ESP_OK) {
        ESP_LOGW(CAPTURE_LOG_TAG, "reapply CSI path: %s", esp_err_to_name(er));
    }

    /* The source may well have come back in a different mode than it left in. */
    uint32_t hres = c->hres;
    uint32_t vres = c->vres;
    kvm_bridge_timings_t t = {0};
    if (kvm_bridge_get_timings(&c->bridge, &t) == ESP_OK && kvm_bridge_timings_valid(&t)) {
        hres = t.hact;
        vres = t.vact;
    }
    capture_tc_unlock(c);

    capture_ctx_reset_ring(c, hres, vres);

    er = csi_create(c, hres, vres);
    if (er != ESP_OK) {
        ESP_LOGE(CAPTURE_LOG_TAG, "csi_create after recover: %s", esp_err_to_name(er));
        return er;
    }
    er = esp_cam_ctlr_start(s_cam);
    if (er != ESP_OK) {
        ESP_LOGE(CAPTURE_LOG_TAG, "esp_cam_ctlr_start after recover: %s", esp_err_to_name(er));
        return er;
    }
    capture_status_set_mode(hres, vres, t.interlaced);
    ESP_LOGI(CAPTURE_LOG_TAG, "recovered at %ux%u", hres, vres);
    return ESP_OK;
}

/*
 * How long a source that is plainly there gets to start on its own before the
 * bridge pretends to be unplugged and plugged back in, and how many times.
 *
 * The case this exists for is the order things are switched on. The bridge
 * holds HPD low until this firmware has booted and started the capture, which
 * is some seconds in; a machine that boots faster looks at the input, finds no
 * monitor, and configures no output. Plenty of them never look again - it is
 * common on single-board computers, whose display drivers probe once at start.
 * Raising HPD later is not always enough either; what such a source acts on is
 * the edge, which is what unplugging a real monitor gives it.
 *
 * It happens at ten seconds of silence, then twenty, then forty, and then it
 * stops. The first one is the likeliest to work, and a source that is on and
 * deliberately quiet should not be poked for ever. The count starts again when
 * the picture comes back, and when the input is unplugged or plugged in - both
 * mean the situation is a different one.
 */
#define HDMI_NUDGE_FIRST_MS 10000
#define HDMI_NUDGE_MAX 3


/*
 * Offer the source a reason to start again.
 *
 * A TC358743 owns its hotplug line and can cycle it. The LT6911D cannot: its
 * own firmware holds HPD, and nothing this side can pull. What the board has
 * instead is the chip's reset pin, so pull that - the source sees the monitor
 * go away and come back, which is the same offer made with a bigger hammer.
 *
 * It is needed. Switching an Ubuntu target to a text console left the LT6911D
 * with a pixel clock and all-zero timings, and it never locked again: not in
 * ten minutes, and not when the target switched back to the desktop. A reset
 * brought the picture straight back (hardware, 2026-09-20).
 *
 * After the pulse the chip comes up with its MIPI transmitter off, so put it
 * back on. The receiver is left alone: the monitor task restarts it when a mode
 * appears, the same as any other signal coming back.
 */
static esp_err_t bridge_nudge(capture_ctx_t *c)
{
    if (kvm_bridge_has_hotplug_reset(&c->bridge)) {
        return kvm_bridge_hotplug_reset(&c->bridge);
    }
    ESP_LOGW(CAPTURE_LOG_TAG, "%s has no hotplug line - resetting the chip instead",
             c->bridge.name ? c->bridge.name : "bridge");
    bridge_resetn_pulse();
    return kvm_bridge_init_streaming(&c->bridge);
}

bool capture_source_power_known(void)
{
    return s_cap.bridge.ops && s_cap.bridge.knows_ddc5v;
}

esp_err_t capture_reconnect_source(void)
{
    capture_ctx_t *c = &s_cap;
    if (!c->bridge.ops) {
        return ESP_ERR_INVALID_STATE;
    }
    if (!capture_tc_lock(c, 1000)) {
        return ESP_ERR_TIMEOUT;
    }
    ESP_LOGW(CAPTURE_LOG_TAG, "source reconnect asked for from the console");
    const esp_err_t err = bridge_nudge(c);
    capture_tc_unlock(c);
    return err;
}

/*
 * Polls the bridge every 200 ms, which is fast enough that a mode switch is
 * invisible next to the source's own retraining time. Where the bridge's
 * mode-change line is wired (CONFIG_KVM_BRIDGE_INT_GPIO - the M5Stack add-on's
 * INTIO on G38), its pulse wakes the poll at once instead.
 */
#if CONFIG_KVM_BRIDGE_INT_GPIO >= 0
static TaskHandle_t s_monitor_task;

static void IRAM_ATTR bridge_int_isr(void *arg)
{
    (void)arg;
    BaseType_t woken = pdFALSE;
    if (s_monitor_task) {
        vTaskNotifyGiveFromISR(s_monitor_task, &woken);
    }
    portYIELD_FROM_ISR(woken);
}

static void bridge_int_init(void)
{
    const gpio_config_t io = {
        .pin_bit_mask = 1ULL << CONFIG_KVM_BRIDGE_INT_GPIO,
        .mode = GPIO_MODE_INPUT,
        .pull_down_en = GPIO_PULLDOWN_ENABLE,
        .intr_type = GPIO_INTR_POSEDGE,
    };
    esp_err_t err = gpio_config(&io);
    if (err == ESP_OK) {
        err = kvm_board_gpio_isr_service();
    }
    if (err == ESP_OK) {
        err = gpio_isr_handler_add(CONFIG_KVM_BRIDGE_INT_GPIO, bridge_int_isr, NULL);
    }
    if (err != ESP_OK) {
        ESP_LOGW(CAPTURE_LOG_TAG, "bridge interrupt on GPIO %d: %s - polling only",
                 CONFIG_KVM_BRIDGE_INT_GPIO, esp_err_to_name(err));
    } else {
        ESP_LOGI(CAPTURE_LOG_TAG, "bridge mode-change interrupt on GPIO %d", CONFIG_KVM_BRIDGE_INT_GPIO);
    }
}
#endif

static void capture_monitor_task(void *arg)
{
    capture_ctx_t *c = (capture_ctx_t *)arg;
    uint32_t candidate_h = 0;
    uint32_t candidate_v = 0;
    int candidate_hits = 0;
    bool had_signal = c->signal_present;
    /* Nudging state, all of it reset the moment the picture or the cable does
     * something. -1 means "not counting": there is nothing to wait for. */
    int64_t quiet_since_us = had_signal ? -1 : (int64_t)esp_timer_get_time();
    int nudges = 0;
    bool had_ddc5v = false;

#if CONFIG_KVM_BRIDGE_INT_GPIO >= 0
    s_monitor_task = xTaskGetCurrentTaskHandle();
    bridge_int_init();
#endif
    for (;;) {
        if (ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(200))) {
            ESP_LOGI(CAPTURE_LOG_TAG, "the bridge says the mode changed");
        }
        capture_status_tick();

        kvm_bridge_timings_t t = {0};
        if (!capture_tc_lock(c, 100)) {
            continue;
        }
        esp_err_t er = kvm_bridge_get_timings(&c->bridge, &t);
        capture_tc_unlock(c);
        if (er != ESP_OK) {
            continue;
        }

        const bool valid = kvm_bridge_timings_valid(&t);
        c->signal_present = valid;
        capture_status_set_signal(valid, t.sys_status);

        if (!valid) {
            candidate_hits = 0;
            if (had_signal) {
                c->mode_too_fast = false;
                ESP_LOGW(CAPTURE_LOG_TAG, "HDMI signal lost (SYS_STATUS=0x%02x)", t.sys_status);
                had_signal = false;
                quiet_since_us = (int64_t)esp_timer_get_time();
                nudges = 0;
                /* Whatever was read off the screen describes a picture that is
                 * gone. Keeping it would let the console offer a copy of a
                 * screen the target is no longer showing. */
                capture_screentext_forget();
                capture_flat_forget();
                kvm_regions_forget();
            }

            /*
             * DDC5V is the one thing that tells the two silences apart. It is
             * the source's own +5 V on the input, so with it there is a machine
             * on the other end of the cable with the power on - and no picture
             * from it is worth doing something about. Without it the target is
             * off or nothing is plugged in, and hotplug cycles would be shouting
             * at an empty room.
             *
             * A bridge that cannot read it at all is left alone. The LT6911D is
             * one: nothing it reports separates a screen gone to sleep from a
             * chip that lost its lock, and resetting it looks like a monitor
             * replugged - which woke a locked, sleeping PC and kept it awake
             * (M5Stack, 2026-09-25). There the console offers the reset to the
             * person looking at "No signal" instead (capture_reconnect_source).
             */
            const bool ddc5v = t.ddc5v || !c->bridge.knows_ddc5v;
            if (ddc5v != had_ddc5v) {
                had_ddc5v = ddc5v;
                quiet_since_us = (int64_t)esp_timer_get_time();
                nudges = 0;
            }
            if (!c->bridge.knows_ddc5v || !ddc5v || quiet_since_us < 0 ||
                nudges >= HDMI_NUDGE_MAX) {
                continue;
            }
            const int64_t due_ms = (int64_t)HDMI_NUDGE_FIRST_MS << nudges;
            if ((int64_t)esp_timer_get_time() - quiet_since_us < due_ms * 1000) {
                continue;
            }
            nudges++;
            ESP_LOGW(CAPTURE_LOG_TAG,
                     "no picture for %lld s - offering the source a fresh hotplug (%d/%d)",
                     (long long)(due_ms / 1000), nudges, HDMI_NUDGE_MAX);
            if (capture_tc_lock(c, 1000)) {
                esp_err_t ner = bridge_nudge(c);
                capture_tc_unlock(c);
                if (ner != ESP_OK) {
                    ESP_LOGW(CAPTURE_LOG_TAG, "nudge: %s", esp_err_to_name(ner));
                }
            }
            continue;
        }
        quiet_since_us = -1;
        nudges = 0;
        had_ddc5v = true;

        /* Require the same reading twice: the counters are latched live and read
         * as nonsense for a few milliseconds while a source changes mode. */
        if (t.hact == candidate_h && t.vact == candidate_v) {
            if (candidate_hits < 3) {
                candidate_hits++;
            }
        } else {
            candidate_h = t.hact;
            candidate_v = t.vact;
            candidate_hits = 1;
            continue;
        }
        if (candidate_hits < 2) {
            continue;
        }

        /*
         * Over the lane limit the capture task would time out and recover every
         * few seconds forever. Say it once, per change, and let it wait. A rate
         * read as 0 keeps the last verdict: the counter drops out for a moment
         * while a source retrains.
         */
        char mode[32];
        mode_name(mode, sizeof(mode), candidate_h, candidate_v, &t);
        if (t.hz) {
            const bool too_fast = !t.interlaced && mode_pixel_rate(&t) > csi_pixel_capacity();
            if (too_fast && !c->mode_too_fast) {
                ESP_LOGW(CAPTURE_LOG_TAG,
                         "HDMI %s is %llu Mpixel/s, CSI carries %llu: no picture. Use 30 Hz, "
                         "a smaller mode, or EDID 720p",
                         mode, (unsigned long long)(mode_pixel_rate(&t) / 1000000u),
                         (unsigned long long)(csi_pixel_capacity() / 1000000u));
            } else if (!too_fast && c->mode_too_fast && had_signal) {
                ESP_LOGI(CAPTURE_LOG_TAG, "HDMI %s fits the CSI link; restarting capture", mode);
                c->pending_hres = candidate_h;
                c->pending_vres = candidate_v;
                c->mode_change_pending = true;
                xSemaphoreGive(c->csi_done_sem);
            }
            c->mode_too_fast = too_fast;
        }
        capture_status_set_input(t.hz, c->mode_too_fast, t.audio_hz);

        const bool mode_differs = (candidate_h != c->hres || candidate_v != c->vres);
        if (!had_signal) {
            ESP_LOGI(CAPTURE_LOG_TAG, "HDMI signal back: %s", mode);
            had_signal = true;
            /* Restart the receiver even at an unchanged size: while the source
             * was away the CSI side stopped delivering. */
            c->pending_hres = candidate_h;
            c->pending_vres = candidate_v;
            c->mode_change_pending = true;
            xSemaphoreGive(c->csi_done_sem);
        } else if (mode_differs && !c->mode_change_pending) {
            ESP_LOGI(CAPTURE_LOG_TAG, "input mode %ux%u -> %s", c->hres, c->vres, mode);
            c->pending_hres = candidate_h;
            c->pending_vres = candidate_v;
            c->mode_change_pending = true;
            xSemaphoreGive(c->csi_done_sem);
        }
    }
}

void capture_monitor_start(capture_ctx_t *c)
{
    if (!c) {
        return;
    }
    /*
     * One step above the capture task. This task holds the capture chip's I2C
     * bus while it reads, and the capture task can keep core 0 busy for a
     * second at a time. Below it, the monitor was pushed off the core in the
     * middle of a read with the bus still locked, and CEC's reads on the other
     * core timed out waiting for it, dozens of times a minute. It spends its
     * time waiting on I2C, not computing, so it costs an encode nothing.
     */
    xTaskCreatePinnedToCore(capture_monitor_task, "cam_mon", 4096, c, 6, NULL, 0);
}
void capture_frame_counter(uint32_t *frames, int64_t *last_us)
{
    portENTER_CRITICAL(&s_frames_mu);
    if (frames) {
        *frames = s_frames_total;
    }
    if (last_us) {
        *last_us = s_last_frame_us;
    }
    portEXIT_CRITICAL(&s_frames_mu);
}

int64_t capture_hw_fb_landed_us(int idx)
{
    return (idx >= 0 && idx < CAPTURE_FB_COUNT) ? s_fb_landed_us[idx] : 0;
}

int64_t capture_hw_fb_started_us(int idx)
{
    return (idx >= 0 && idx < CAPTURE_FB_COUNT) ? s_fb_started_us[idx] : 0;
}

int64_t capture_hw_last_landed_us(void)
{
    portENTER_CRITICAL(&s_frames_mu);
    const int64_t t = s_last_frame_us;
    portEXIT_CRITICAL(&s_frames_mu);
    return t;
}

size_t capture_hw_dma_written(int idx)
{
    capture_ctx_t *c = &s_cap;
    if (idx < 0 || idx >= CAPTURE_FB_COUNT) {
        return 0;
    }
    /* The GDMA channel reading the CSI bridge; its destination address moves
     * along as it writes (the stall report above reads it the same way). */
    for (unsigned ch = 0; ch < 4; ++ch) {
        if (DW_GDMA.ch[ch].sar0.val != MIPI_CSI_BRG_MEM_BASE) {
            continue;
        }
        const uint32_t dst = DW_GDMA.ch[ch].dar0.val;
        const uintptr_t base = (uintptr_t)c->fb[idx];
        if (dst >= base && dst - base <= c->frame_bytes) {
            return dst - base;
        }
        break;
    }
    /* Not this slot: still waiting to start, or landed. */
    return c->write_fb_idx == idx ? 0 : c->frame_bytes;
}
