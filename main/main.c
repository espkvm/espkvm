/*
 * SPDX-FileCopyrightText: 2026 Evgenij Spitsyn and ESP-KVM contributors
 * SPDX-License-Identifier: Apache-2.0
 */
#include "sdkconfig.h"

#include <string.h>
#include <strings.h>

#include "esp_attr.h"
/* The header only exists on the include path when core dumps are enabled -
 * everything below that uses it is behind the same guard. */
#if CONFIG_ESP_COREDUMP_ENABLE_TO_FLASH
#include "esp_core_dump.h"
#endif
#include "esp_log.h"
#include "esp_ota_ops.h"
#include "esp_system.h"
#include "esp_timer.h"
#include "esp_rom_sys.h"
#include "nvs_flash.h"

#include "capture.h"
#include "kvm_rtc.h"
#include "kvm_net_guard.h"
#include "kvm_speaker.h"
#include "kvm_display.h"
#include "kvm_log.h"
#include "ethernet.h"
#include "wifi.h"
#include "http_server.h"
#include "kvm_ota_trial.h"
#include "kvm_atx.h"
#include "kvm_serial.h"
#include "kvm_tools.h"
#include "kvm_audio.h"
#include "kvm_netlog.h"
#include "kvm_vnc.h"
#include "kvm_auth.h"
#include "kvm_caps.h"
#include "kvm_ipv6.h"
#include "kvm_mqtt.h"
#include "kvm_record.h"
#include "kvm_upload.h"
#include "kvm_url_media.h"
#include "kvm_browser_media.h"
#include "kvm_media.h"
#include "kvm_storage.h"
#include "kvm_ts.h"
#include "kvm_tls.h"
#include "kvm_vpn_wake.h"
#include "kvm_wg.h"
#if CONFIG_KVM_ENABLE_WEBRTC
#include "kvm_webrtc.h"
#endif
#include "kvm_thermal.h"
#include "kvm_install_via.h"
#include "kvm_settings.h"
#include "kvm_notify.h"
#include "kvm_regions.h"
#include "kvm_cec.h"
#include "profile_auto.h"
#include "kvm_sched.h"
#include "fw_install.h"
#include "runbook.h"
#include "usb_hid.h"
#include "video_frame.h"

static const char *TAG = "espkvm";

/*
 * Features that are compiled in but have no implementation yet report
 * themselves unavailable, so the web UI shows a disabled control with a reason
 * instead of one that silently does nothing.
 */
/** Log verbosity is a setting so a field problem can be traced without a
 *  rebuild, and turned back down afterwards. */
static void apply_log_level(void)
{
    static const esp_log_level_t levels[] = {ESP_LOG_ERROR, ESP_LOG_WARN, ESP_LOG_INFO,
                                             ESP_LOG_DEBUG};
    const int32_t choice = kvm_setting_int("log_level");
    const size_t n = sizeof(levels) / sizeof(levels[0]);
    const esp_log_level_t level = levels[(choice >= 0 && (size_t)choice < n) ? (size_t)choice : 2];
    esp_log_level_set("*", level);

    /*
     * Two tags are held below that, because each writes a line per connection
     * and a browser makes a lot of connections. In an eight-hour log pulled off
     * a device to chase a video fault, 45 of the 203 lines were
     * esp_https_server's "performing session handshake" and the video events
     * had been pushed out of the ring. httpd_uri is the same story from the
     * other side: a console tab whose session has expired retries every 30 s
     * for as long as it is open, and each refusal costs a "ws_pre_handshake_cb
     * failed". Seven hours of that is 875 refusals. Their errors still come
     * through.
     *
     * Only when the setting is at INFO: asking for DEBUG means asking for
     * everything, and these are exactly the tags someone debugging TLS or a
     * refused socket wants.
     */
    /* "*" does not reset a tag that has its own level, so the held tags are
       set every time, or they stay held after a switch to DEBUG. */
    const bool hold = level == ESP_LOG_INFO;
    esp_log_level_set("esp_https_server", hold ? ESP_LOG_WARN : level);
    esp_log_level_set("httpd_uri", hold ? ESP_LOG_ERROR : level);
    /* A line per connection once a certificate selection hook is set. */
    esp_log_level_set("esp-tls-mbedtls", hold ? ESP_LOG_WARN : level);

    /*
     * The Tailscale client (microlink) logs a line per probe, per relay
     * heartbeat and per periodic tick - at INFO it fills the whole ring in
     * under a minute, so a real fault, a boot that rolls back, a notification
     * failure, is gone before anyone reads it. Held at WARN unless the setting
     * is at DEBUG, where someone is chasing the tunnel and wants exactly these.
     */
    static const char *const ml_tags[] = {"ml_wg_mgr", "ml_derp", "ml_net_io",
                                          "ml_coord",  "ml_stun", "ml_h2"};
    for (size_t i = 0; i < sizeof(ml_tags) / sizeof(ml_tags[0]); i++) {
        esp_log_level_set(ml_tags[i], hold ? ESP_LOG_WARN : level);
    }
}

static void apply_media_selection(void);

/* A card pushed into the slot, or pulled out of it, changes what can be offered
   to the target - the same reconciliation a settings change goes through. */
static void on_slot_changed(void)
{
    apply_media_selection();
}

static void on_setting_changed(const char *key, void *user)
{
    (void)user;
    if (strcmp(key, "log_level") == 0 || strcmp(key, "*") == 0) {
        apply_log_level();
    }
    if (strcmp(key, "msc_enable") == 0 || strcmp(key, "msc_image") == 0 ||
        strcmp(key, "msc_mode") == 0 || strcmp(key, "msc_url") == 0 || strcmp(key, "*") == 0) {
        apply_media_selection();
    }
    if (strncmp(key, "atx_", 4) == 0 || strncmp(key, "kvmsw_", 6) == 0 || strcmp(key, "*") == 0) {
        kvm_atx_apply();
    }
    if (strncmp(key, "ser_", 4) == 0 || strcmp(key, "*") == 0) {
        kvm_serial_apply();
    }
    if (strncmp(key, "aud_", 4) == 0 || strcmp(key, "*") == 0) {
        kvm_audio_apply();
    }
    if (strncmp(key, "nc_", 3) == 0 || strcmp(key, "*") == 0) {
        kvm_netlog_apply();
    }
    if (strncmp(key, "vnc_", 4) == 0 || strcmp(key, "*") == 0) {
        kvm_vnc_apply();
    }
    if (strncmp(key, "mqtt_", 5) == 0 || strcmp(key, "*") == 0) {
        kvm_mqtt_apply();
    }
    /* WireGuard and Tailscale share one WireGuard stack: the settings store
     * keeps only one of them on, and the one that is off is woken first. */
    kvm_vpn_wake(key, kvm_setting_bool("wg_enable"), kvm_wg_apply, kvm_ts_apply);
    /* ATX or WoL availability changing alters which Home Assistant entities
     * should exist; refresh discovery (kvm_atx_apply above already ran, so the
     * capability is current by now). */
    if (strncmp(key, "atx_", 4) == 0 || strcmp(key, "pwr_wol_mac") == 0 ||
        strcmp(key, "runbooks_json") == 0) {
        kvm_mqtt_notify();
    }
}

/*
 * Reconcile the virtual drive with the settings: offer the chosen medium to the
 * target when the feature is on and something is named; otherwise show an empty
 * drive. Called at boot and whenever a storage setting changes, so swapping the
 * medium from the console takes effect at once. The device type (CD-ROM vs disk)
 * is handed to the USB layer, which re-attaches only if it actually changed.
 */
static void apply_media_selection(void)
{
    /* Reserved names: "@rescue" is the on-flash image, "@wholesd" the whole card,
     * "@url" the image at msc_url, "@browser" a file a console tab serves. Any
     * other name is a file on the card. */
    static char prev_image[64] = "";
    const char *image = kvm_setting_str("msc_image");
    const bool want = kvm_setting_bool("msc_enable") && image && image[0];
    const char *effective = want ? image : "";

    /* Coming out of the whole-card passthrough: the target may have written the
     * card, so re-read its filesystem before we touch it again. */
    if (strcmp(prev_image, "@wholesd") == 0 && strcmp(effective, "@wholesd") != 0) {
        kvm_storage_reread();
    }
    snprintf(prev_image, sizeof(prev_image), "%s", effective);

    kvm_storage_status_t sd;
    kvm_storage_status(&sd);
    /* Virtual media works on any device: an image at a URL needs no card. */
    kvm_cap_report(KVM_CAP_MSC, true, NULL);

    /* An image at a URL opens on a task of its own, and may arrive later. */
    if (want && strcmp(image, "@url") == 0) {
        const bool cdrom = kvm_storage_image_is_cdrom(image);
        kvm_media_eject();
        kvm_url_media_select(kvm_setting_str("msc_url"), cdrom);
        usb_hid_msc_set_type(cdrom);
        return;
    }
    kvm_url_media_select("", false);

    /* A tab puts its file in itself (media_ws.c). Without one serving, after a
     * restart for one, the drive is empty. */
    if (want && strcmp(image, "@browser") == 0) {
        if (!kvm_browser_media_inserted()) {
            kvm_media_eject();
            usb_hid_msc_set_type(false);
        }
        return;
    }

    esp_err_t err;
    kvm_media_source_t src;
    if (want && strcmp(image, "@rescue") == 0) {
        err = kvm_storage_source_rescue(kvm_storage_image_is_cdrom(image), &src);
    } else if (want && strcmp(image, "@wholesd") == 0 && sd.mounted) {
        err = kvm_storage_source_whole_card(&src);
    } else if (want && sd.mounted) {
        err = kvm_storage_source_image(image, kvm_storage_image_is_cdrom(image), &src);
    } else {
        kvm_media_eject();
        usb_hid_msc_set_type(false);
        return;
    }
    if (err == ESP_OK) {
        err = kvm_media_insert(&src);
    }
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "cannot offer media '%s': %s", image, esp_err_to_name(err));
        kvm_media_eject();
        usb_hid_msc_set_type(false);
        return;
    }
    usb_hid_msc_set_type(src.cdrom);
}

/*
 * Tell the bootloader the running image works, so it stops arming a rollback to
 * the previous slot. This is only meaningful right after an OTA: the new image
 * boots as PENDING_VERIFY, and the next reset reverts it unless it confirms
 * itself. A normal boot of an already-confirmed image finds nothing to do.
 *
 * The call is deliberately made the moment the recovery path (network + web
 * server) is up, not after the whole device has started. What a rollback
 * protects against is an image you cannot reach to replace; once the web server
 * answers, the device is reachable and re-flashable, so confirming it there is
 * exactly right - and it means a later step that a warm esp_restart() left in a
 * bad state (the USB stack, the capture peripheral) can no longer cost a
 * reachable unit a spurious revert.
 */
static void confirm_ota_image(void)
{
    if (kvm_ota_trial_begin()) {
        return; /* on trial: the console confirms it, or a timer rolls it back */
    }
    const esp_partition_t *running = esp_ota_get_running_partition();
    esp_ota_img_states_t ota_state;
    if (esp_ota_get_state_partition(running, &ota_state) != ESP_OK) {
        return;
    }
    if (ota_state != ESP_OTA_IMG_PENDING_VERIFY) {
        return; /* not a freshly-flashed image; nothing awaiting confirmation */
    }
    esp_err_t err = esp_ota_mark_app_valid_cancel_rollback();
    if (err == ESP_OK) {
        ESP_LOGW(TAG, "OTA image on %s confirmed; rollback cancelled", running->label);
    } else {
        ESP_LOGE(TAG, "esp_ota_mark_app_valid_cancel_rollback: %s", esp_err_to_name(err));
    }
}

static void report_pending_capabilities(void)
{
    apply_media_selection();
    kvm_atx_apply();
    kvm_serial_apply();
    kvm_audio_apply();
    kvm_netlog_apply(); /* the socket opens on its own task, once the network is up */
    /* Wake-on-LAN needs only the network, which is up by the time anything can
     * ask for it. */
    kvm_cap_report(KVM_CAP_WOL, true, NULL);
    kvm_cap_report(KVM_CAP_NET_STATIC, true, NULL);
    /* HTTPS reports itself from the web server, which knows whether the TLS
     * listener actually came up. */

    const esp_partition_t *ota = esp_ota_get_next_update_partition(NULL);
    kvm_cap_report(KVM_CAP_OTA, ota != NULL, "partition table has no second app slot");

    /* Every capability the MQTT bridge gates its Home Assistant entities on is
     * settled now, so connect (if enabled) with the right entity set. */
    kvm_mqtt_apply();

    /* Bring up whichever VPN backend is enabled. Both run on their own worker
     * tasks (apply only signals them), so a slow or failing connect never blocks
     * boot or the web server. */
    kvm_wg_apply();
    kvm_ts_apply();
}

/*
 * The start-up reset window, on the panel.
 *
 * A hold-to-confirm gesture with no feedback is indistinguishable from a dead
 * device: you press, nothing happens, and there is no way to tell whether the
 * button is wired, whether the window is open, or how long "hold it" means.
 * That is exactly how someone whose WiFi network has vanished meets this
 * firmware, so the panel narrates the whole gesture - that the window is open,
 * how far the hold has got, and what it ended up clearing.
 */
static bool s_reset_fired;

static void reset_button_notice(int pct, const char *done)
{
    if (done) {
        s_reset_fired = true;
        kvm_display_notice("RECOVERY", done, 100, 8000);
    } else if (pct < 0) {
        kvm_display_notice("RECOVERY", "hold the button", -1, 0);
    } else {
        kvm_display_notice("RECOVERY", "keep holding", pct, 0);
    }
}

/*
 * How far the previous run got. An update whose first boot dies before its
 * first log line leaves nothing in the ring, so the ring cannot say whether
 * it hung in the bootloader, in the system start-up, or in app_main. This
 * word can: app_main writes it on entry, and later stages overwrite it, so
 * the next boot reads where the last one stopped. RTC memory survives every
 * reset short of a power cut, hence the magic.
 */
#define BOOT_STAGE_MAGIC 0x42533031u /* "BS01" */
enum { BOOT_STAGE_NONE = 0, BOOT_STAGE_APP_MAIN, BOOT_STAGE_CONFIRMED, BOOT_STAGE_UP };
static RTC_NOINIT_ATTR struct {
    uint32_t magic;
    uint32_t stage;
} s_boot_stage;

static void boot_stage_set(uint32_t stage)
{
    s_boot_stage.magic = BOOT_STAGE_MAGIC;
    s_boot_stage.stage = stage;
}

static const char *boot_stage_name(uint32_t stage)
{
    switch (stage) {
    case BOOT_STAGE_APP_MAIN: return "app_main, before its first line";
    case BOOT_STAGE_CONFIRMED: return "the web server, image confirmed";
    case BOOT_STAGE_UP: return "a full minute up";
    default: return "nowhere anyone recorded";
    }
}

/*
 * How the last run ended, and what we are running now.
 *
 * Two lines that cost nothing and answer the question the log alone cannot. An
 * update that gets rolled back leaves no trace of WHY the new image never
 * confirmed itself: by the time anyone looks, the old firmware is running and
 * the failed boot is over. But the chip still knows how that boot ended - a
 * panic, the task watchdog, a brownout, or a plain reset by hand are four very
 * different bugs, and the reset reason separates them for free.
 *
 * Printed on every boot rather than only after an update, because a device that
 * quietly reboots in the night is worth knowing about too.
 */
static void log_boot_reason(void)
{
    const char *why;
    switch (esp_reset_reason()) {
    case ESP_RST_POWERON: why = "power on"; break;
    case ESP_RST_EXT: why = "reset pin"; break;
    case ESP_RST_SW: why = "software restart"; break;
    case ESP_RST_PANIC: why = "PANIC in the previous run"; break;
    case ESP_RST_INT_WDT: why = "interrupt watchdog"; break;
    case ESP_RST_TASK_WDT: why = "task watchdog"; break;
    case ESP_RST_WDT: why = "another watchdog"; break;
    case ESP_RST_BROWNOUT: why = "BROWNOUT - the supply dipped"; break;
    case ESP_RST_SDIO: why = "SDIO"; break;
    case ESP_RST_DEEPSLEEP: why = "deep sleep"; break;
    default: why = "unknown"; break;
    }

    const esp_partition_t *running = esp_ota_get_running_partition();
    esp_ota_img_states_t state = ESP_OTA_IMG_UNDEFINED;
    const char *state_name = "unknown";
    if (running && esp_ota_get_state_partition(running, &state) == ESP_OK) {
        switch (state) {
        case ESP_OTA_IMG_NEW: state_name = "new"; break;
        case ESP_OTA_IMG_PENDING_VERIFY: state_name = "awaiting confirmation"; break;
        case ESP_OTA_IMG_VALID: state_name = "confirmed"; break;
        case ESP_OTA_IMG_INVALID: state_name = "marked bad"; break;
        case ESP_OTA_IMG_ABORTED: state_name = "aborted"; break;
        default: break;
        }
    }
    /* The raw code from the ROM: the ESP-IDF reason folds every watchdog into
       one, and which one it was is the whole question on a boot that died. */
    ESP_LOGW(TAG, "boot: after %s (rst 0x%02x); running %s (%s)", why,
             (unsigned)esp_rom_get_reset_reason(0), running ? running->label : "?", state_name);
    const bool crashed = esp_reset_reason() == ESP_RST_PANIC || esp_reset_reason() == ESP_RST_INT_WDT ||
                         esp_reset_reason() == ESP_RST_TASK_WDT || esp_reset_reason() == ESP_RST_WDT;
    if (crashed) {
        ESP_LOGW(TAG, "boot: the previous run got as far as %s",
                 boot_stage_name(s_boot_stage.magic == BOOT_STAGE_MAGIC ? s_boot_stage.stage
                                                                          : BOOT_STAGE_NONE));
    }
    boot_stage_set(BOOT_STAGE_APP_MAIN);

#if CONFIG_ESP_COREDUMP_ENABLE_TO_FLASH
    /*
     * If the crash left a dump, say so here rather than only in an API nobody
     * calls. The line goes in the log the console can hand over, so a report
     * that begins "it rebooted overnight" already carries which task died and
     * where - and says there is a file worth asking for.
     *
     * A device updated over the network keeps the partition table it was
     * flashed with, so one without the partition simply has no dump; that is
     * not worth a line of its own.
     */
    if (esp_core_dump_image_check() == ESP_OK) {
        size_t addr = 0, size = 0;
        esp_core_dump_image_get(&addr, &size);
        char reason[64] = "";
        if (esp_core_dump_get_panic_reason(reason, sizeof(reason)) != ESP_OK) {
            snprintf(reason, sizeof(reason), "no reason recorded");
        }
        ESP_LOGE(TAG, "crash dump kept, %u bytes: %s", (unsigned)size, reason);
        ESP_LOGE(TAG, "crash dump: GET /api/v1/system/coredump, or the button in Diagnostics");
    }
#endif
}

/*
 * The last defence against an image that starts and then dies.
 *
 * The bootloader's own rollback covers the window before an update confirms
 * itself, and confirm_ota_image() closes that window as soon as the web server
 * answers - deliberately, because by then the device can be reached and
 * re-flashed. Everything the firmware starts after that point (USB, capture,
 * MQTT, the display) is therefore outside rollback's reach: a crash there leaves
 * a confirmed image failing over and over, and no amount of power-cycling helps,
 * because every boot fails the same way.
 *
 * So count the crashes that never got anywhere. The counter lives in RTC memory,
 * which a reset - including a panic - runs straight past, and which comes up as
 * noise after a power cut, hence the magic word. Reach BOOT_GUARD_TRIES without
 * once staying up for BOOT_GUARD_HEALTHY_MS, and the other slot gets a turn.
 *
 * It swaps once. If the other slot is no better, swapping back and forth would
 * only hide the fault behind an endless reboot; better to sit still in a state
 * someone can read a log from.
 */
#define BOOT_GUARD_MAGIC 0x42473031u /* "BG01" */
#define BOOT_GUARD_TRIES 4
#define BOOT_GUARD_HEALTHY_MS 60000

static RTC_NOINIT_ATTR struct {
    uint32_t magic;
    uint8_t tries;   /* boots since the last one that stayed up */
    uint8_t swapped; /* has this guard already handed over to the other slot? */
} s_boot_guard;

static void boot_guard_healthy(void *arg)
{
    (void)arg;
    if (s_boot_guard.tries || s_boot_guard.swapped) {
        ESP_LOGI(TAG, "boot guard: this image is up and staying up");
    }
    s_boot_guard.tries = 0;
    s_boot_guard.swapped = 0;
    boot_stage_set(BOOT_STAGE_UP);
}

static void boot_guard_check(void)
{
    if (s_boot_guard.magic != BOOT_GUARD_MAGIC) {
        s_boot_guard.magic = BOOT_GUARD_MAGIC;
        s_boot_guard.tries = 0;
        s_boot_guard.swapped = 0;
    }

    /*
     * Only a crash counts against the image.
     *
     * Someone standing at the device with a finger on the reset button is not
     * evidence of anything, and four impatient presses must never hand them a
     * downgrade they did not ask for. A brownout is the supply's fault, not the
     * firmware's, and the restart this guard performs itself is a software one.
     */
    switch (esp_reset_reason()) {
    case ESP_RST_PANIC:
    case ESP_RST_INT_WDT:
    case ESP_RST_TASK_WDT:
    case ESP_RST_WDT:
        s_boot_guard.tries++;
        break;
    default:
        s_boot_guard.tries = 0;
        break;
    }

    if (s_boot_guard.tries >= BOOT_GUARD_TRIES && !s_boot_guard.swapped) {
        const esp_partition_t *other = esp_ota_get_next_update_partition(NULL);
        esp_ota_img_states_t st = ESP_OTA_IMG_UNDEFINED;
        if (other && esp_ota_get_state_partition(other, &st) == ESP_OK &&
            st != ESP_OTA_IMG_INVALID && st != ESP_OTA_IMG_ABORTED &&
            esp_ota_set_boot_partition(other) == ESP_OK) {
            s_boot_guard.swapped = 1;
            s_boot_guard.tries = 0;
            ESP_LOGE(TAG, "boot guard: %u boots got nowhere - starting %s instead",
                     (unsigned)BOOT_GUARD_TRIES, other->label);
            esp_restart();
        }
        ESP_LOGE(TAG, "boot guard: %u boots got nowhere and there is no other image to try",
                 (unsigned)BOOT_GUARD_TRIES);
    }

    /* Staying up is what counts as working - not reaching any particular line of
       this file, because the fault may be in something started much later. */
    const esp_timer_create_args_t args = {
        .callback = boot_guard_healthy,
        .name = "boot_guard",
    };
    static esp_timer_handle_t s_healthy_timer; /* one per boot, kept, never freed */
    if (esp_timer_create(&args, &s_healthy_timer) == ESP_OK) {
        esp_timer_start_once(s_healthy_timer, (uint64_t)BOOT_GUARD_HEALTHY_MS * 1000);
    }
}


#if CONFIG_KVM_WIFI
/* How long to give the network port before deciding no cable is coming. A PHY
 * settles in a couple of seconds; this is generous. */
#define SETUP_AP_LINK_WAIT_MS 20000

/*
 * A device nobody has claimed yet, with nothing in its network port, has no way
 * in at all: no address to reach, and no hotspot, because the co-processor only
 * runs when a WiFi mode is chosen - which has to be chosen through the console
 * you cannot reach. On a board with a co-processor, put out an open setup
 * hotspot instead. Until a password is set a session may reach the auth
 * endpoints and nothing else, so this hands nobody the machine behind the KVM.
 *
 * Decided before the web server starts, and the wait is taken here rather than
 * in a task of its own: the server has to know, because on the hotspot the
 * console is served in the clear (a captive sheet cannot get past a self-signed
 * certificate) and the whole point is to be reachable. Only a device with no
 * password waits at all, and only until its cable comes up.
 */
static void maybe_start_setup_ap(int32_t net_mode)
{
    if (net_mode != KVM_NET_ETHERNET || !kvm_setting_bool("setup_ap")) {
        return;
    }
    /* The server calls this too; the second call is free. */
    if (kvm_auth_init() != ESP_OK || kvm_auth_password_set()) {
        return;
    }

    const TickType_t deadline = xTaskGetTickCount() + pdMS_TO_TICKS(SETUP_AP_LINK_WAIT_MS);
    bool up = false;
    while ((int32_t)(deadline - xTaskGetTickCount()) > 0) {
        kvm_eth_link(&up, NULL);
        if (up) {
            break;
        }
        vTaskDelay(pdMS_TO_TICKS(500));
    }
    if (up) {
        ESP_LOGI(TAG, "setup hotspot not needed - the cable is up");
    } else if (kvm_wifi_setup_ap_start() != ESP_OK) {
        ESP_LOGW(TAG, "no password, no cable, and no working co-processor - "
                      "the console can only be reached over the network port");
    }
}
#endif

/* The target's screen, for the one USB mouse to turn the other kind of motion
 * into its own (usb_hid_set_screen_fn). */
static void hid_screen_size(uint16_t *w, uint16_t *h)
{
    kvm_video_status_t st;
    capture_status_get(&st);
    *w = st.signal ? (uint16_t)st.hres : 0;
    *h = st.signal ? (uint16_t)st.vres : 0;
}

/* Ethernet that does not start is no reason to restart: the next boot fails
 * the same way, and a boot loop shows nothing. The usual cause is an image
 * for another board on this one (the wired JetKVM Mini's on a Mini W, say),
 * so the screen says so, and the rest still starts: the setup hotspot where
 * there is Wi-Fi, the screen, the USB side. */
static void start_ethernet(bool wifi_too)
{
    const esp_err_t err = ethernet_init();
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "Ethernet did not start (%s): is this the image for this board?", esp_err_to_name(err));
        /* With Wi-Fi as the backup the device is still reachable: say it for
           a minute, not for good. */
        kvm_display_notice("NO LAN", "image for this board?", -1, wifi_too ? 60000 : 0);
    }
}

void app_main(void)
{
    /* First, so everything below is captured. What the bootloader and the ROM
     * printed before this is already gone - it exists only on the wire. */
    kvm_log_init();
    kvm_log_start_tail(); /* the live view's copy, in PSRAM */
    log_boot_reason();
    boot_guard_check();

    esp_err_t err = nvs_flash_init();
    if (err == ESP_ERR_NVS_NO_FREE_PAGES || err == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        ESP_ERROR_CHECK(nvs_flash_erase());
        ESP_ERROR_CHECK(nvs_flash_init());
    }

    /* Settings first: capability enable flags and every module's defaults read
     * from here. */
    ESP_ERROR_CHECK(kvm_settings_init());
    /* Before anything makes the install id: a missing one means an erased flash. */
    kvm_install_via_boot(s_boot_guard.swapped);
    apply_log_level();
    ESP_ERROR_CHECK(kvm_settings_subscribe(on_setting_changed, NULL));
    kvm_caps_init();
    /* A fact of the build, not a probe: said at once, so no console that loads
     * early sees the wired add-ons of an ordinary board as missing. */
#if CONFIG_KVM_BOARD_NO_FREE_GPIO
    kvm_cap_report(KVM_CAP_GPIO, false, "this box has no pins to wire anything to");
#else
    kvm_cap_report(KVM_CAP_GPIO, true, NULL);
#endif
    /* Before the capture path: the guard should be watching from the first
     * frame, not from whenever the web server happens to start. */
    kvm_thermal_init();

    /* ATX power control. Touches no GPIO until report_pending_capabilities()
     * runs kvm_atx_apply(); this only builds the worker task and queue, so it
     * is ready before the web server can accept a power command. */
    ESP_ERROR_CHECK(kvm_atx_init());
    /* The serial console's ring and reader; the UART opens with the other
     * pins in report_pending_capabilities(). Not fatal: it is an extra. */
    if (kvm_serial_init() != ESP_OK) {
        ESP_LOGW(TAG, "serial console: no memory for its buffer");
    }
    if (kvm_audio_init() != ESP_OK) {
        ESP_LOGW(TAG, "HDMI audio: no memory for its receiver");
    }
    if (kvm_netlog_init() != ESP_OK) {
        ESP_LOGW(TAG, "netconsole receiver: no memory for its buffer");
    }
    /*
     * Before anything reads the network settings: the button shares its pin
     * with the Ethernet interface, so this is the only moment it can be read
     * without cost. Holding it now clears a forgotten password and puts the
     * link settings back somewhere reachable - which is why it has to run
     * ahead of the read below rather than after it, as it used to. Reverting a
     * setting that had already been latched into a local only took effect a
     * reboot later, so the recovery boot itself still came up unreachable.
     */
    /*
     * The panel first, so the button below has something to report on.
     *
     * It used to start after capture, because the I2C OLEDs hang off the
     * capture chip's bus and cannot attach before it exists. They still cannot:
     * the task simply retries and picks them up a few seconds later, once
     * capture_start() has made the bus. What moving this buys is the SPI panel,
     * which owns its pins and comes up immediately - and so is on and showing
     * something during the reset window, which is the one moment a locked-out
     * device has no other way to answer.
     */
    /* The I2C panels have no pins of their own - they hang off the capture chip's
     * bus, which used to mean they could not attach until capture started, long
     * after the button window below had closed. The bus itself needs nothing from
     * the capture chip, so it is made here and capture takes the same handle. */
    (void)capture_i2c_bus_init();
    /* A battery-backed clock on that bus, if one is fitted: the time is known
     * from here on, before sign-in needs it for a two-factor code. */
    kvm_rtc_init(capture_i2c_bus());
    /* Before the network: the H.264 encoder needs one large internal block. */
    capture_reserve_early();
    kvm_display_init();
    kvm_speaker_init();

    kvm_auth_check_reset_button(reset_button_notice);
    /* Leave the outcome up for its few seconds; take the prompt down at once. */
    if (!s_reset_fired) {
        kvm_display_notice_clear();
    }

    /* The active link, read early because it decides whether the microSD may mount
     * (below) - the WiFi co-processor and the card share one SD host controller. */
    kvm_wifi_announce(); /* show the Connection switcher/settings in every mode */
    const int32_t net_mode = kvm_setting_int("net_mode");

    /* The microSD card, if any. A KVM without one is still a KVM, so a missing
     * or unreadable card never holds up start-up.
     *
     * On most boards the card sits on SDMMC slot 0 and the WiFi co-processor on
     * slot 1, so both run. Where they need the same slot, a WiFi mode gives it to
     * the co-processor - mounting the card first would make its SDIO init assert -
     * and Ethernet mode mounts the card. "auto" counts as WiFi here: the backup
     * link comes before the card. (esp-hosted's own eager constructor init
     * is blocked so it never races for the bus; see wifi.c.) */
    /* The target's USB drive reads on a task of its own, whatever is behind it. */
    ESP_ERROR_CHECK(kvm_media_init());
    if (net_mode == KVM_NET_ETHERNET || !kvm_storage_shares_wifi_slot()) {
        ESP_LOGI(TAG, "boot: storage (SDMMC slot %d)", kvm_storage_sd_slot());
        ESP_ERROR_CHECK(kvm_storage_init());
        kvm_storage_set_slot_changed_cb(on_slot_changed);
        kvm_record_init();
    } else {
        ESP_LOGI(TAG, "boot: storage skipped (WiFi mode; the co-processor holds the SD slot)");
    }

    /*
     * The recovery path first: bring up the network and the web server, then
     * confirm the image the moment they answer. Everything past this point can
     * fail or hang without stranding the device - the operator can always reach
     * the console and flash again. This ordering is the fix for an OTA that
     * came up reachable but was rolled back anyway because a later peripheral,
     * left in a bad state by the warm restart, never finished starting.
     */
    /* Both links start IPv6 themselves once they are up; this only hands the
     * address they learn to the TLS layer, through the same kind of callback the
     * tailnet identity uses (a direct call would be a dependency cycle). */
    kvm_ipv6_set_identity_cb(kvm_tls_set_ip6);
    /* Same deal for the IPv4 address when it comes from DHCP: learned by
     * whichever link comes up, named by the certificate from the next restart. */
    kvm_net_set_ip4_identity_cb(kvm_tls_set_ip4);

    /*
     * One link at a time (net_mode): Ethernet, WiFi station, or WiFi AP. Ethernet
     * is the default and the only mode on a board without a co-processor. WiFi's
     * capability is compiled-available so its settings appear even on Ethernet;
     * the C6 is only spun up (which costs a few seconds) when a WiFi mode is
     * actually chosen. If WiFi cannot be reached, the reset button clears the
     * setting back to Ethernet.
     *
     * "auto" starts both: the station joins and waits, and takes the default
     * route only while the cable is down (wifi.c sets its route priority).
     */
    if (net_mode == KVM_NET_ETHERNET) {
        ESP_LOGI(TAG, "boot: ethernet");
        start_ethernet(false);
    } else if (net_mode == KVM_NET_AUTO) {
        ESP_LOGI(TAG, "boot: ethernet, WiFi as the backup");
        start_ethernet(true);
        ESP_ERROR_CHECK(kvm_wifi_init());
    } else {
        ESP_LOGI(TAG, "boot: wifi %s (Ethernet left down)",
                 net_mode == KVM_NET_WIFI_AP ? "AP" : "station");
        kvm_wifi_set_unclaimed(kvm_auth_init() == ESP_OK && !kvm_auth_password_set());
        ESP_ERROR_CHECK(kvm_wifi_init());
    }

#if CONFIG_KVM_WIFI
    /* Before the web server: whether the setup hotspot is up decides how the
     * console is served (plain on the hotspot, TLS everywhere else). */
    maybe_start_setup_ap(net_mode);
    if (kvm_wifi_setup_ap_active()) {
        kvm_display_notice_clear(); /* the hotspot's join code says more */
    }
#endif

    /* Before the web server, which reads published frames. */
    video_frame_store_init();
    if (kvm_vnc_init() != ESP_OK) {
        ESP_LOGW(TAG, "VNC server worker did not start");
    }
    ESP_LOGI(TAG, "boot: web server");
    httpd_handle_t httpd = http_server_start();
    if (httpd) {
        confirm_ota_image();
        boot_stage_set(BOOT_STAGE_CONFIRMED);
    } else {
        /* No console means no way to replace a bad image except a cable. Leave
         * it unconfirmed so the bootloader can still roll back to what worked. */
        ESP_LOGE(TAG, "web server did not start; leaving the image unconfirmed for rollback");
    }

    /*
     * Network features that only connect later (from report_pending_capabilities()
     * / GOT_IP). Moved past the OTA confirm above on purpose: each builds a worker
     * and could fail its init, and none is needed to reach the console, so a hiccup
     * here must not leave a freshly-flashed but reachable image unconfirmed and
     * bound for rollback.
     */
#if CONFIG_KVM_ENABLE_WEBRTC
    /* After the confirm for the same reason; its certificate is made in the
     * background, so the first offer may have to wait a second for it. */
    if (kvm_webrtc_init(kvm_auth_session_alive) != ESP_OK) {
        ESP_LOGW(TAG, "WebRTC did not start; the WebSocket still carries the video");
    }
#endif
    /* MQTT bridge: build its timer/state now; it connects later, once every
     * capability it advertises to Home Assistant has been settled. */
    ESP_ERROR_CHECK(kvm_mqtt_init());

    /* VPN backends share one WireGuard stack and are selected at runtime. */
    ESP_ERROR_CHECK(kvm_wg_init());

    /* Native Tailscale client: build its worker and start watching for the
     * network; it joins later. The identity bridge hands its tailnet address/name
     * to the TLS layer so the console certificate is valid over Tailscale. */
    kvm_ts_set_identity_cb(kvm_tls_set_tailnet);
    ESP_ERROR_CHECK(kvm_ts_init());

    /* The safety net: a network change on trial, and a restart when the
     * network has been gone for long (kvm_net_guard.h). */
    kvm_net_guard_start();

    /*
     * Now the peripherals a warm esp_restart() does not power-cycle. USB is not
     * fatal: a device that cannot present a keyboard is degraded, but it is
     * still reachable and re-flashable, which is better than aborting into a
     * rollback of an image that is otherwise fine.
     */
    ESP_LOGI(TAG, "boot: usb");
    usb_hid_set_screen_fn(hid_screen_size);
    esp_err_t hid_err = usb_hid_init();
    if (hid_err != ESP_OK) {
        ESP_LOGE(TAG, "usb_hid_init: %s (continuing without HID)", esp_err_to_name(hid_err));
    } else {
        usb_hid_jiggler_start();
    }
    /* ESP-KVM Tools on the target, when the USB serial port is set to it. */
    if (hid_err == ESP_OK && kvm_tools_init() != ESP_OK) {
        ESP_LOGW(TAG, "tools: no memory for its buffers");
    }
    /* Runbooks send keys, so they need the HID stack; the parser is there either way. */
    runbook_init();
    if (hid_err != ESP_OK) {
        kvm_cap_report(KVM_CAP_RUNBOOK, false, "no USB stack");
    }
    /* A KVM switch with only a hotkey is told the machine on this keyboard. */
    kvm_kvmsw_set_keys(runbook_keys);
    /* The scheduler fires runbooks and power actions on a clock it sets itself. */
    kvm_sched_init();
    kvm_button_init();
    /* Screen areas: loaded before capture starts feeding them frames. */
    kvm_regions_init();
    /* Push notifications, on their own low-priority task. */
    kvm_notify_init();
    /* "New firmware": a daily look at the manifest, only when a channel asks. */
    fw_watch_start();
    kvm_record_dashcam_init();
    /* Uploads that were still waiting when the device went down. */
    kvm_upload_start();

    ESP_LOGI(TAG, "boot: capture");
    capture_start();
    /* HDMI-CEC waits on its own task for the bridge capture brings up. */
    kvm_cec_init();
    /* Device profiles chosen by the attached device: needs CEC and USB up. */
    profile_auto_start();

    report_pending_capabilities();
    kvm_caps_log();

    ESP_LOGI(TAG, "ready");
}
