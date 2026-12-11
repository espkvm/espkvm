/*
 * SPDX-FileCopyrightText: 2026 Evgenij Spitsyn and ESP-KVM contributors
 * SPDX-License-Identifier: Apache-2.0
 *
 * WiFi on boards that carry an ESP32-C6 co-processor. The ESP32-P4 has no radio
 * of its own, so the standard esp_wifi API here is serviced by esp_wifi_remote,
 * which forwards to the C6 over SDIO (esp-hosted). The device uses one link at a
 * time (see main.c): Ethernet, WiFi station, or its own access point - or, in
 * "auto", Ethernet with the station standing by beside it.
 */
#include "wifi.h"

#include <stdio.h>

#include "esp_log.h"
#include "sdkconfig.h"

__attribute__((unused)) static const char *TAG = "wifi";

#if CONFIG_KVM_WIFI

#include <stdlib.h>
#include <string.h>

#include "driver/gpio.h"
#include "esp_check.h"
#include "esp_event.h"
#include "esp_heap_caps.h"
#include "esp_hosted.h"
#include "esp_mac.h"
#include "esp_rom_sys.h"
#include "esp_netif.h"
#include "esp_timer.h"
#include "esp_wifi.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"

#include "lwip/sockets.h"

#include "coproc.h"
#include "ethernet.h"
#include "kvm_caps.h"
#include "kvm_ipv6.h"
#include "kvm_settings.h"
#include "kvm_storage.h"

/* The rescue hotspot's own address (the default softAP gateway/DHCP server). */
#define KVM_AP_IP_STR "192.168.4.1"

/* "auto": below Ethernet's 50, so the station is the default route only while
 * the cable is down. esp_netif picks the default again on every link change. */
#define WIFI_BACKUP_ROUTE_PRIO 20

static esp_netif_t *s_netif;
static esp_netif_t *s_ap_netif; /* the rescue hotspot's netif in APSTA mode */
static volatile bool s_up;
static volatile int s_rssi;
static kvm_net_mode_t s_mode = KVM_NET_ETHERNET;
static char s_ssid[33]; /* the network joined or being joined */
static unsigned s_retries;

/*
 * Up to three known networks (wifi_ssid, wifi2_ssid, wifi3_ssid), for a device
 * that moves between sites. With more than one, every join starts with a scan
 * and takes the strongest one in sight; when none is in sight (a hidden network
 * does not show) they are tried in turn.
 */
#define WIFI_NETS 3
#define WIFI_PICK_MAX 24 /* scan records looked at */
typedef struct {
    char ssid[33];
    char pass[64];
} wifi_net_t;
static wifi_net_t s_nets[WIFI_NETS];
static int s_net_count;
static unsigned s_net_turn;          /* the next one to try blind */
static volatile bool s_picking;      /* a pick task is running */

static void nets_load(void)
{
    static const char *const keys[WIFI_NETS][2] = {
        {"wifi_ssid", "wifi_pass"}, {"wifi2_ssid", "wifi2_pass"}, {"wifi3_ssid", "wifi3_pass"}};
    s_net_count = 0;
    for (int i = 0; i < WIFI_NETS; i++) {
        const char *ssid = kvm_setting_str(keys[i][0]);
        if (!ssid || !ssid[0]) {
            continue;
        }
        const char *pass = kvm_setting_str(keys[i][1]);
        strlcpy(s_nets[s_net_count].ssid, ssid, sizeof(s_nets[0].ssid));
        strlcpy(s_nets[s_net_count].pass, pass ? pass : "", sizeof(s_nets[0].pass));
        s_net_count++;
    }
}

static void net_apply(int i)
{
    wifi_config_t wc = {0};
    strlcpy((char *)wc.sta.ssid, s_nets[i].ssid, sizeof(wc.sta.ssid));
    strlcpy((char *)wc.sta.password, s_nets[i].pass, sizeof(wc.sta.password));
    /* The weakest acceptable auth, not a requirement: open networks too. */
    wc.sta.threshold.authmode = WIFI_AUTH_OPEN;
    /* The strongest access point with this name. The default joins the first
     * one the scan meets, so with several the link differed from boot to boot. */
    wc.sta.scan_method = WIFI_ALL_CHANNEL_SCAN;
    wc.sta.sort_method = WIFI_CONNECT_AP_BY_SIGNAL;
    (void)esp_wifi_set_config(WIFI_IF_STA, &wc);
    strlcpy(s_ssid, s_nets[i].ssid, sizeof(s_ssid));
}

static void schedule_reconnect(void);

/* A connect refused up front raises no disconnect event, so nothing would try
 * again: retry on the timer instead. */
static void connect_or_retry(void)
{
    if (esp_wifi_connect() != ESP_OK) {
        schedule_reconnect();
    }
}

/* Scan, take the strongest known network, join it. A task: the scan blocks. */
static void pick_task(void *arg)
{
    (void)arg;
    int best = -1;
    int best_rssi = -128;
    wifi_scan_config_t cfg = {0};
    if (esp_wifi_scan_start(&cfg, true) == ESP_OK) {
        uint16_t n = 0;
        (void)esp_wifi_scan_get_ap_num(&n);
        if (n > WIFI_PICK_MAX) {
            n = WIFI_PICK_MAX;
        }
        wifi_ap_record_t *recs = n ? calloc(n, sizeof(*recs)) : NULL;
        if (recs && esp_wifi_scan_get_ap_records(&n, recs) == ESP_OK) {
            for (int r = 0; r < n; r++) {
                for (int i = 0; i < s_net_count; i++) {
                    if (strcmp((const char *)recs[r].ssid, s_nets[i].ssid) == 0 && recs[r].rssi > best_rssi) {
                        best = i;
                        best_rssi = recs[r].rssi;
                    }
                }
            }
        } else {
            (void)esp_wifi_clear_ap_list();
        }
        free(recs);
    }
    if (best < 0) {
        best = (int)(s_net_turn++ % (unsigned)s_net_count); /* none in sight: take turns */
        if (s_retries % 8u == 0u) {
            ESP_LOGI(TAG, "WiFi: none of the %d known networks in sight, trying \"%s\"", s_net_count,
                     s_nets[best].ssid);
        }
    } else if (strcmp(s_ssid, s_nets[best].ssid) != 0 || s_retries == 0) {
        ESP_LOGI(TAG, "WiFi: joining \"%s\" (%d dBm), the strongest of %d known", s_nets[best].ssid,
                 best_rssi, s_net_count);
    }
    net_apply(best);
    connect_or_retry();
    s_picking = false;
    vTaskDelete(NULL);
}

/* Join: straight away with one known network, through a scan with more. */
static void join(void)
{
    if (s_net_count <= 1) {
        connect_or_retry();
        return;
    }
    if (s_picking) {
        return;
    }
    s_picking = true;
    /* The scan goes over esp-hosted RPC: the same stack as the scan task below. */
    if (xTaskCreate(pick_task, "wifi_pick", 6144, NULL, 4, NULL) != pdPASS) {
        s_picking = false;
        connect_or_retry(); /* no memory for the scan: the last one picked */
    }
}
/* True once esp_wifi is up (a WiFi mode is running); only then can a scan run. */
static bool s_wifi_running;
static bool s_setup_ap; /* the open hotspot for a device with no password and no cable */

/* ---- network scan (async, so the single web-server task never blocks) ---- */
typedef enum { SCAN_IDLE, SCAN_RUNNING, SCAN_DONE, SCAN_ERROR } scan_state_t;
#define SCAN_MAX_APS 24
typedef struct {
    char ssid[33];
    int8_t rssi;
    uint8_t auth; /* wifi_auth_mode_t: 0 = open */
} scan_ap_t;
static scan_state_t s_scan_state = SCAN_IDLE;
static scan_ap_t s_scan_aps[SCAN_MAX_APS];
static int s_scan_count;
static const char *s_scan_why; /* why the last scan failed, for the console */
static SemaphoreHandle_t s_scan_mu;

/*
 * esp-hosted auto-initialises its SDIO transport from a C constructor that runs
 * before app_main, which immediately claims the P4's single SD host controller.
 * That controller is shared with the microSD, so in Ethernet mode (where WiFi is
 * unused) the eager init makes the card unmountable and leaves the co-processor's
 * SDIO link failing in a retry loop that drags the whole boot out to ~30 s.
 *
 * esp-hosted 3.0 gates that constructor behind CONFIG_ESP_HOSTED_AUTO_CALL_INIT_
 * BEFORE_APP_MAIN, which the C6 board overlays set to n. So it never runs at boot;
 * we bring the co-processor up ourselves, once, only when a WiFi mode needs it (see
 * kvm_wifi_init). In Ethernet mode it never starts and the microSD has the bus to
 * itself. (Older esp-hosted drove this from esp_hosted_init(), which we used to
 * intercept with a -Wl,--wrap; 3.0 split init from the slave handshake - see below.)
 */

/*
 * Captive-portal DNS: a minimal responder on UDP :53 that answers every A query
 * with the hotspot's own address. When a phone or laptop joins the rescue AP its
 * OS quietly fetches a "connectivity check" URL (captive.apple.com,
 * connectivitycheck.gstatic.com, msftconnecttest.com, ...); pointing those names
 * here makes the probe land on our port-80 server, which serves the portal page
 * instead of the expected reply, so the OS pops its "sign in to network" sheet.
 * Only started in AP / APSTA mode; harmless to leave running for the device's life.
 */
static void dns_hijack_task(void *arg)
{
    (void)arg;
    const int sock = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    if (sock < 0) {
        ESP_LOGW(TAG, "captive DNS: socket failed");
        vTaskDelete(NULL);
        return;
    }
    struct sockaddr_in bind_addr = {
        .sin_family = AF_INET,
        .sin_port = htons(53),
        .sin_addr.s_addr = htonl(INADDR_ANY),
    };
    if (bind(sock, (struct sockaddr *)&bind_addr, sizeof(bind_addr)) < 0) {
        ESP_LOGW(TAG, "captive DNS: bind :53 failed");
        close(sock);
        vTaskDelete(NULL);
        return;
    }

    uint32_t ap_ip;
    inet_pton(AF_INET, KVM_AP_IP_STR, &ap_ip); /* network byte order, for the answer's RDATA */

    static uint8_t buf[512];
    for (;;) {
        struct sockaddr_in from;
        socklen_t fromlen = sizeof(from);
        const int n = recvfrom(sock, buf, sizeof(buf), 0, (struct sockaddr *)&from, &fromlen);
        /* Need the 12-byte header plus at least one question, and it must be a
         * standard query (QR bit clear) with exactly one question. */
        if (n < 12 + 5) {
            continue;
        }
        if (buf[2] & 0x80) {
            continue; /* already a response */
        }
        const uint16_t qdcount = (uint16_t)((buf[4] << 8) | buf[5]);
        if (qdcount != 1) {
            continue;
        }
        /* Walk past the QNAME (length-prefixed labels, zero terminator) to the
         * 4-byte QTYPE/QCLASS, so the reply echoes the question verbatim. */
        int p = 12;
        while (p < n && buf[p] != 0) {
            p += buf[p] + 1;
            if (p >= n) {
                break;
            }
        }
        p += 1 + 4; /* zero label + QTYPE + QCLASS */
        if (p > n) {
            continue;
        }
        const int qlen = p; /* bytes of header+question to keep */

        buf[2] = 0x81; /* QR=1, Opcode=0, AA=0, TC=0, RD=1 */
        buf[3] = 0x80; /* RA=1, RCODE=0 */
        buf[6] = 0x00;
        buf[7] = 0x01; /* ANCOUNT = 1 */
        buf[8] = buf[9] = buf[10] = buf[11] = 0x00; /* NS/AR counts */

        uint8_t *a = buf + qlen;
        if (qlen + 16 > (int)sizeof(buf)) {
            continue;
        }
        *a++ = 0xC0;
        *a++ = 0x0C;             /* name: pointer to the question at offset 12 */
        *a++ = 0x00;
        *a++ = 0x01;             /* TYPE = A */
        *a++ = 0x00;
        *a++ = 0x01;             /* CLASS = IN */
        *a++ = 0x00;
        *a++ = 0x00;
        *a++ = 0x00;
        *a++ = 0x1E;             /* TTL = 30s */
        *a++ = 0x00;
        *a++ = 0x04;             /* RDLENGTH = 4 */
        memcpy(a, &ap_ip, 4);    /* RDATA = 192.168.4.1 */
        a += 4;

        (void)sendto(sock, buf, a - buf, 0, (struct sockaddr *)&from, fromlen);
    }
}

static void start_captive_dns(void)
{
    static bool started;
    if (started) {
        return;
    }
    if (xTaskCreate(dns_hijack_task, "captive_dns", 3072, NULL, tskIDLE_PRIORITY + 3, NULL) == pdPASS) {
        started = true;
    }
}

void kvm_wifi_announce(void)
{
    /* The radio hardware is present on this board; being connected is a runtime
     * state reported separately (kvm_wifi_status), so the console shows the
     * Connection switcher and WiFi settings in every mode. The C6 itself is only
     * initialised when a WiFi mode is chosen (kvm_wifi_init). */
    kvm_cap_report(KVM_CAP_WIFI, true, NULL);
}

static const char *wifi_hostname(void)
{
    const char *h = kvm_setting_str("net_hostname");
    return (h && h[0]) ? h : CONFIG_KVM_MDNS_HOSTNAME;
}

/* The hotspot name: a fixed prefix plus the device's own MAC tail, so two devices
 * making an AP at once do not present the same SSID. */
static void derive_ap_ssid(char *out, size_t len)
{
    uint8_t mac[6] = {0};
    (void)esp_efuse_mac_get_default(mac);
    snprintf(out, len, "ESP-KVM-%02x%02x", mac[4], mac[5]);
}

/*
 * Give the hotspot a password of its own, once, and say what it is.
 *
 * The hotspot used to come up open when nobody had set a password, which is a
 * poor default for a device whose whole job is reaching a machine: an open
 * network is one anybody in the building can join, and what they find on it is
 * the console's login page and a captive portal. So an unset password is filled
 * in with a random one rather than meaning "open".
 *
 * It has to be knowable, or the device locks its own operator out: it goes in
 * the log, on the status display, and into the QR code the display shows, and it
 * can be changed or cleared in Settings. Choosing an open hotspot on purpose is
 * still possible - that is what ap_open is for.
 */
#define AP_PASS_GENERATED_LEN 12

static void generate_ap_password(void)
{
    /* No lookalikes: this gets read off a small screen or typed from a photo. */
    static const char alphabet[] = "abcdefghijkmnpqrstuvwxyz23456789";
    char pass[AP_PASS_GENERATED_LEN + 1];
    for (int i = 0; i < AP_PASS_GENERATED_LEN; i++) {
        pass[i] = alphabet[esp_random() % (sizeof(alphabet) - 1)];
    }
    pass[AP_PASS_GENERATED_LEN] = '\0';
    if (kvm_setting_set_str("ap_pass", pass) == ESP_OK) {
        ESP_LOGW(TAG, "hotspot password set to '%s' - change it in Settings -> Network", pass);
    } else {
        ESP_LOGE(TAG, "could not store a hotspot password; the hotspot stays open");
    }
}

/* Fill an access-point config (name ESP-KVM-<mac>, WPA2 if ap_pass is long
 * enough else open). Shared by AP mode and the APSTA rescue hotspot. */
static void fill_ap_config(wifi_config_t *ap, bool force_open)
{
    char apssid[33];
    derive_ap_ssid(apssid, sizeof(apssid));
    strlcpy((char *)ap->ap.ssid, apssid, sizeof(ap->ap.ssid));
    ap->ap.ssid_len = (uint8_t)strlen(apssid);
    ap->ap.channel = 1;
    ap->ap.max_connection = 4;
    /* An unset password means "make one", not "let anybody in"; an open hotspot
       is a deliberate choice and has its own setting. */
    const bool open = force_open || kvm_setting_bool("ap_open");
    if (!open && (!kvm_setting_str("ap_pass") || strlen(kvm_setting_str("ap_pass")) < 8)) {
        generate_ap_password();
    }
    const char *pass = kvm_setting_str("ap_pass");
    if (!open && pass && strlen(pass) >= 8) {
        strlcpy((char *)ap->ap.password, pass, sizeof(ap->ap.password));
        ap->ap.authmode = WIFI_AUTH_WPA2_PSK;
    } else {
        ap->ap.authmode = WIFI_AUTH_OPEN; /* a too-short password would be rejected */
    }
}

/*
 * Reconnect on a paced timer rather than immediately. Each connect attempt does a
 * full-channel scan, and on a single-radio APSTA that pulls the rescue hotspot off
 * its channel; hammering it every couple of seconds makes the hotspot unusable. A
 * ~15 s gap keeps the radio on the AP channel the vast majority of the time while
 * still rejoining the station network within seconds of it coming back.
 */
#define WIFI_RECONNECT_DELAY_US (15 * 1000 * 1000)
static esp_timer_handle_t s_reconnect_timer;

static void reconnect_cb(void *arg)
{
    (void)arg;
    join();
}

static void schedule_reconnect(void)
{
    if (!s_reconnect_timer) {
        const esp_timer_create_args_t a = {.callback = reconnect_cb, .name = "wifi_reconn"};
        if (esp_timer_create(&a, &s_reconnect_timer) != ESP_OK) {
            esp_wifi_connect(); /* fall back to an immediate retry if the timer fails */
            return;
        }
    }
    (void)esp_timer_stop(s_reconnect_timer);
    (void)esp_timer_start_once(s_reconnect_timer, WIFI_RECONNECT_DELAY_US);
}

/* The band the operator picked. The C5 takes it only once Wi-Fi has started, and
 * restarts the station for a change, so STA_START comes a second time. True when
 * that restart is on its way. */
static bool band_apply(void)
{
#if CONFIG_SLAVE_SOC_WIFI_SUPPORT_5G
    static const wifi_band_mode_t modes[] = {WIFI_BAND_MODE_AUTO, WIFI_BAND_MODE_2G_ONLY,
                                             WIFI_BAND_MODE_5G_ONLY};
    const int32_t pick = kvm_setting_int("wifi_band");
    const wifi_band_mode_t want = modes[pick >= 0 && pick < 3 ? pick : 0];
    wifi_band_mode_t now;
    if (esp_wifi_get_band_mode(&now) == ESP_OK && now == want) {
        return false;
    }
    const esp_err_t err = esp_wifi_set_band_mode(want);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "could not set the WiFi band: %s", esp_err_to_name(err));
        return false;
    }
    return true;
#else
    return false;
#endif
}

static void on_wifi_event(void *arg, esp_event_base_t base, int32_t id, void *data)
{
    (void)arg;
    (void)base;
    (void)data;
    if (id == WIFI_EVENT_STA_START) {
        if (band_apply()) {
            if (s_net_count) {
                schedule_reconnect(); /* in case that second start never comes */
            }
            return;
        }
        if (s_reconnect_timer) {
            (void)esp_timer_stop(s_reconnect_timer);
        }
        if (s_net_count) {
            join(); /* nothing to join without an SSID (rescue-hotspot-only) */
        }
    } else if (id == WIFI_EVENT_STA_CONNECTED) {
        /* Association, not the address: IPv6 needs the interface up to form its
         * link-local address, and does not wait for DHCP the way IPv4 does. In
         * "auto" IPv6 stays on Ethernet. */
        if (s_mode != KVM_NET_AUTO) {
            kvm_ipv6_start(s_netif);
        }
    } else if (id == WIFI_EVENT_STA_DISCONNECTED) {
        s_up = false;
        kvm_storage_set_other_slot_joined(false);
        s_rssi = 0;
        if ((s_retries++ % 8u) == 0u) {
            wifi_event_sta_disconnected_t *e = (wifi_event_sta_disconnected_t *)data;
            ESP_LOGW(TAG, "WiFi disconnected (reason %d), retrying in 15s", e ? e->reason : -1);
        }
        schedule_reconnect();
    }
}

static void on_got_ip(void *arg, esp_event_base_t base, int32_t id, void *data)
{
    (void)arg;
    (void)base;
    (void)id;
    ip_event_got_ip_t *e = (ip_event_got_ip_t *)data;
    s_up = true;
    kvm_storage_set_other_slot_joined(true);
    s_retries = 0;
    wifi_ap_record_t ap;
    if (esp_wifi_sta_get_ap_info(&ap) == ESP_OK) {
        s_rssi = ap.rssi;
        /* Which access point and which band: one network name often covers
         * several, and they can differ a lot. */
        ESP_LOGI(TAG, "WiFi link: channel %u (%s GHz), %d dBm, 802.11%s%s, access point ..%02x:%02x",
                 ap.primary, ap.primary > 14 ? "5" : "2.4", ap.rssi,
                 ap.phy_11ax   ? "ax"
                 : ap.phy_11ac ? "ac"
                 : ap.phy_11n  ? "n"
                               : "a/b/g",
                 ap.second == WIFI_SECOND_CHAN_NONE ? "" : ", 40 MHz", ap.bssid[4], ap.bssid[5]);
    }
    const char *scheme = kvm_setting_bool("sec_https") ? "https" : "http";
    ESP_LOGI(TAG, "WiFi got IP: " IPSTR " - open %s://" IPSTR "/ or %s://%s.local/%s",
             IP2STR(&e->ip_info.ip), scheme, IP2STR(&e->ip_info.ip), scheme, wifi_hostname(),
             s_mode == KVM_NET_AUTO ? " (backup for Ethernet)" : "");
    /* In a WiFi mode this is the sole link, so it advertises the console over
     * mDNS itself; in "auto" Ethernet already did, and this is a no-op. */
    kvm_net_advertise(wifi_hostname());
    char text[16];
    snprintf(text, sizeof(text), IPSTR, IP2STR(&e->ip_info.ip));
    kvm_net_record_ip4(text, s_mode == KVM_NET_AUTO ? KVM_IP4_BACKUP : KVM_IP4_MAIN);
    kvm_net_mdns_policy_soon();
}

/*
 * The same, for a network that only offers IPv6: this handler is the sole reason
 * mDNS gets advertised in a WiFi mode, and IP_EVENT_STA_GOT_IP never fires
 * without DHCP. Advertising is idempotent, so on a dual-stack network whichever
 * address lands first does it and the other is a no-op.
 */
static void on_got_ip6(void *arg, esp_event_base_t base, int32_t id, void *data)
{
    (void)arg;
    (void)base;
    (void)id;
    (void)data;
    if (s_mode == KVM_NET_AUTO) {
        return; /* IPv6 is Ethernet's in "auto" */
    }
    if (!kvm_ipv6_routable(NULL, 0)) {
        return; /* a link-local address reaches nobody; wait for a real one */
    }
    s_up = true;
    s_retries = 0;
    kvm_net_advertise(wifi_hostname());
}

static esp_err_t wifi_start_sta(void)
{
    /* net_fallback=hotspot: run a rescue softAP alongside the station (APSTA) so the
     * device stays reachable if the configured network is out of range or down. */
    const bool hotspot = (kvm_setting_int("net_fallback") == 1);

    s_netif = esp_netif_create_default_wifi_sta();
    if (!s_netif) {
        kvm_cap_report(KVM_CAP_WIFI, false, "WiFi station netif creation failed");
        return ESP_FAIL;
    }
    /* Sent as the DHCP client hostname (option 12) so the router lists the device
     * by name, matching Ethernet. */
    (void)esp_netif_set_hostname(s_netif, wifi_hostname());
    if (s_mode == KVM_NET_AUTO) {
        (void)esp_netif_set_route_prio(s_netif, WIFI_BACKUP_ROUTE_PRIO);
    }
    (void)esp_event_handler_register(WIFI_EVENT, ESP_EVENT_ANY_ID, on_wifi_event, NULL);
    (void)esp_event_handler_register(IP_EVENT, IP_EVENT_STA_GOT_IP, on_got_ip, NULL);
    (void)esp_event_handler_register(IP_EVENT, IP_EVENT_GOT_IP6, on_got_ip6, NULL);

    nets_load();
    s_ssid[0] = '\0';

    if (hotspot) {
        /* Run the station and a rescue access point at the same time (APSTA): the
         * station keeps trying to join the configured network - recovering on its
         * own when the network returns, which is what a device you cannot reach
         * physically needs - while the always-on hotspot lets you reach the device
         * on-site to fix its settings. */
        s_ap_netif = esp_netif_create_default_wifi_ap();
        wifi_config_t ap = {0};
        fill_ap_config(&ap, false);
        ESP_RETURN_ON_FALSE(esp_wifi_set_mode(WIFI_MODE_APSTA) == ESP_OK, ESP_FAIL, TAG, "apsta");
        (void)esp_wifi_set_config(WIFI_IF_AP, &ap);
    } else {
        ESP_RETURN_ON_FALSE(esp_wifi_set_mode(WIFI_MODE_STA) == ESP_OK, ESP_FAIL, TAG, "sta mode");
    }
    if (s_net_count) {
        net_apply(0); /* the first until a scan says otherwise */
    }
    kvm_cap_report(KVM_CAP_WIFI, true, NULL);

    /* Start the driver even with no SSID: a scan needs it, and the rescue hotspot
     * (if enabled) must come up regardless so an unconfigured device stays
     * reachable. The station associates from the STA_START event, only if an SSID
     * is set. */
    ESP_RETURN_ON_FALSE(esp_wifi_start() == ESP_OK, ESP_FAIL, TAG, "wifi start");
    /* The default modem sleep wakes the radio only every third beacon (~300 ms),
     * which a keyboard and a video stream both feel. The board is on mains. */
    if (esp_wifi_set_ps(WIFI_PS_NONE) != ESP_OK) {
        ESP_LOGW(TAG, "could not turn off Wi-Fi power saving");
    }
    if (hotspot) {
        char apssid[33];
        derive_ap_ssid(apssid, sizeof(apssid));
        kvm_net_advertise(wifi_hostname()); /* reachable over the hotspot at 192.168.4.1 */
        start_captive_dns();                /* pop the OS "sign in" sheet on join */
        ESP_LOGI(TAG, "WiFi station \"%s\" + rescue hotspot \"%s\" (http://192.168.4.1/)",
                 s_ssid[0] ? s_ssid : "(no SSID)", apssid);
    } else if (s_net_count == 1) {
        ESP_LOGI(TAG, "WiFi joining \"%s\"%s", s_ssid,
                 s_mode == KVM_NET_AUTO ? " as the backup for Ethernet" : "");
    } else if (s_net_count > 1) {
        ESP_LOGI(TAG, "WiFi: %d known networks, joining the strongest%s", s_net_count,
                 s_mode == KVM_NET_AUTO ? " as the backup for Ethernet" : "");
    } else {
        ESP_LOGW(TAG, "WiFi mode but no SSID set");
    }
    return ESP_OK;
}

static esp_err_t wifi_start_ap(bool force_open)
{
    s_netif = esp_netif_create_default_wifi_ap();
    if (!s_netif) {
        kvm_cap_report(KVM_CAP_WIFI, false, "WiFi AP netif creation failed");
        return ESP_FAIL;
    }
    wifi_config_t ap = {0};
    fill_ap_config(&ap, force_open);
    strlcpy(s_ssid, (const char *)ap.ap.ssid, sizeof(s_ssid)); /* the AP name, for status */

    ESP_RETURN_ON_FALSE(esp_wifi_set_mode(WIFI_MODE_AP) == ESP_OK, ESP_FAIL, TAG, "ap mode");
    (void)esp_wifi_set_config(WIFI_IF_AP, &ap);
    ESP_RETURN_ON_FALSE(esp_wifi_start() == ESP_OK, ESP_FAIL, TAG, "ap start");
    s_up = true;
    kvm_cap_report(KVM_CAP_WIFI, true, NULL);
    /* The default AP netif runs a DHCP server; the device is at 192.168.4.1. */
    kvm_net_advertise(wifi_hostname());
    start_captive_dns(); /* pop the OS "sign in" sheet on join */
    ESP_LOGI(TAG, "WiFi hotspot \"%s\" up (%s) - connect and open http://192.168.4.1/", s_ssid,
             ap.ap.authmode == WIFI_AUTH_OPEN ? "open" : "WPA2");
    return ESP_OK;
}

/*
 * Put the chip's own pull-ups on the SDIO lines to the co-processor.
 *
 * SDIO holds its lines high through resistors, and Espressif ask for 10k on CMD
 * and the data lines. The ESP32-P4-WIFI6 fits 51k, weak enough that how fast a
 * line returns to 3.3 V depends on the capacitance of the trace. The line that
 * suffers first is D1: that is how the co-processor says "I have data", and a
 * missed edge there leaves the link associated, addressed and silent while
 * commands still work - which is what that board reports.
 *
 * The internal pull-up is about 45k, so in parallel this makes roughly 24k. Not
 * the 10k the board should have had, but twice what it has, and it costs nothing
 * where the board is already right: the internal one just sits beside a stronger
 * external resistor.
 *
 * esp-hosted does not do this itself - it takes SDMMC_SLOT_CONFIG_DEFAULT() and
 * never sets SDMMC_SLOT_FLAG_INTERNAL_PULLUP, with no setting to ask for it - so
 * the pins are set here, before the driver claims them.
 */
static void sdio_add_internal_pullups(void)
{
#if CONFIG_KVM_WIFI_SDIO_INTERNAL_PULLUP
    static const int pins[] = {
        CONFIG_ESP_HOSTED_SDIO_CLK_GPIO_RANGE_MIN, CONFIG_ESP_HOSTED_SDIO_CMD_GPIO_RANGE_MIN,
        CONFIG_ESP_HOSTED_SDIO_D0_GPIO_RANGE_MIN,  CONFIG_ESP_HOSTED_SDIO_D1_GPIO_RANGE_MIN,
        CONFIG_ESP_HOSTED_SDIO_D2_GPIO_RANGE_MIN,  CONFIG_ESP_HOSTED_SDIO_D3_GPIO_RANGE_MIN,
    };
    for (size_t i = 0; i < sizeof(pins) / sizeof(pins[0]); i++) {
        (void)gpio_set_pull_mode((gpio_num_t)pins[i], GPIO_PULLUP_ONLY);
    }
    ESP_LOGI(TAG, "SDIO: internal pull-ups added on CLK/CMD/D0-D3");
#endif
}

/* A co-processor whose enable goes through a transistor (high = in reset).
 * esp-hosted would drive it low and then high, which leaves it held, so its
 * reset pin is -1 on such a board and the pulse is done here instead. */
static void coproc_reset_inverted(void)
{
#if defined(CONFIG_KVM_WIFI_CP_RESET_HIGH_GPIO) && CONFIG_KVM_WIFI_CP_RESET_HIGH_GPIO >= 0
    const gpio_num_t pin = (gpio_num_t)CONFIG_KVM_WIFI_CP_RESET_HIGH_GPIO;
    gpio_reset_pin(pin);
    gpio_set_direction(pin, GPIO_MODE_OUTPUT);
    gpio_set_level(pin, 1);
    vTaskDelay(pdMS_TO_TICKS(50));
    gpio_set_level(pin, 0);
    /* The same settle time esp-hosted gives its own reset. */
    vTaskDelay(pdMS_TO_TICKS(CONFIG_ESP_HOSTED_HOST_CP_RESET_SETTLE_MS));
    ESP_LOGI(TAG, "co-processor reset on GPIO %d (inverted)", (int)pin);
#endif
}

/*
 * Bring the co-processor and the WiFi driver up. Needs the co-processor's SD
 * slot, so where the card shares it the caller has already unmounted the card.
 */
static esp_err_t coproc_wifi_up(void)
{
    /* The co-processor's eager constructor init is disabled (see the note above and
     * the board overlay) so it never races the card for the SD host; bring it up now, which is
     * the point a WiFi mode needs it. esp-hosted 3.0 split the bring-up: esp_hosted_init
     * opens the transport, esp_hosted_connect_to_slave completes the handshake with the
     * C6 (older versions did both from esp_hosted_init). */
    sdio_add_internal_pullups();
    coproc_reset_inverted();
    kvm_storage_set_other_slot_busy(true); /* no microSD speed probes from here on */
    int herr = esp_hosted_init();
    if (herr == 0) {
        herr = esp_hosted_connect_to_slave();
    }
    if (herr != 0) {
        ESP_LOGW(TAG, "esp_hosted bring-up failed (%d) - is the C6 present?", herr);
        kvm_cap_report(KVM_CAP_WIFI, false, "WiFi co-processor did not start");
        return ESP_ERR_NOT_FOUND;
    }
    kvm_coproc_on_up();

    /* esp_netif and the default event loop are not up yet in WiFi mode (Ethernet,
     * which normally creates them, is not started); create them here. Harmless if
     * already present. */
    (void)esp_netif_init();
    (void)esp_event_loop_create_default();

    wifi_init_config_t cfg = WIFI_INIT_CONFIG_DEFAULT();
#if CONFIG_ESP_HOSTED_CP_TARGET_ESP32C5
    /* The C5 takes its transmit buffers from here, and the defaults describe the
     * P4: SPIRAM_TRY_ALLOCATE_WIFI_LWIP makes them 16 static ones. The C5 throws a
     * packet away when they are full, so a TCP burst lost its tail and waited 1.5 s
     * for a retry. 32 dynamic ones are the C5's own default. It only helps together
     * with a send window that fits them, CONFIG_LWIP_TCP_SND_BUF_DEFAULT. */
    cfg.tx_buf_type = 1; /* dynamic */
    cfg.dynamic_tx_buf_num = 32;
#endif
    esp_err_t err = esp_wifi_init(&cfg);
    if (err != ESP_OK) {
        /* Most likely the C6 co-processor is not answering over SDIO (missing, or
         * esp-hosted slave firmware absent/incompatible). WiFi is optional, so log
         * and let the device be recovered via the reset button. */
        ESP_LOGW(TAG, "esp_wifi_init failed (%s) - is the C6 esp-hosted firmware up?",
                 esp_err_to_name(err));
        kvm_cap_report(KVM_CAP_WIFI, false, "WiFi co-processor not responding (%s)",
                       esp_err_to_name(err));
        return err;
    }
    s_wifi_running = true; /* esp_wifi is up; a scan can reuse it, no bus borrow */
    return ESP_OK;
}

/*
 * esp-hosted 3.0.9 takes every SDIO packet buffer (1536 bytes, one per packet
 * in flight either way) from heap_caps_malloc(MALLOC_CAP_DMA), which is internal
 * RAM first; ESP_HOSTED's own "prefer SPIRAM" option only reaches its aligned
 * allocator. Wi-Fi drains slower than Ethernet, so packets pile up; together
 * with lwIP's own buffers (SPIRAM_TRY_ALLOCATE_WIFI_LWIP in the board files)
 * that took internal RAM to 1 KB and TLS stopped opening sessions (Function
 * EV, 2026-09-30). PSRAM is DMA-capable on the P4; the SD host wants it
 * aligned to the cache line, in address and length.
 */
void *__real_eh_host_port_dma_alloc(size_t n);
void *__wrap_eh_host_port_dma_alloc(size_t n)
{
    const size_t line = CONFIG_CACHE_L2_CACHE_LINE_SIZE;
    void *p = heap_caps_malloc((n + line - 1) & ~(line - 1), MALLOC_CAP_SPIRAM | MALLOC_CAP_DMA |
                                                                 MALLOC_CAP_8BIT |
                                                                 MALLOC_CAP_CACHE_ALIGNED);
    return p ? p : __real_eh_host_port_dma_alloc(n);
}

/*
 * esp-hosted waits for the C6 to free a buffer with usleep(), 400 us growing
 * to 30 ms. Under one tick (10 ms here) IDF's usleep spins, and the SDIO write
 * task runs at priority 22: with the Wi-Fi link full it spun for long enough
 * that the idle task starved and the watchdog reset the device. Short waits
 * stay a spin, longer ones sleep.
 */
void __wrap_eh_host_port_task_delay_us(uint32_t us)
{
    if (us <= 1000) {
        esp_rom_delay_us(us);
        return;
    }
    const TickType_t ticks = pdMS_TO_TICKS((us + 999) / 1000);
    vTaskDelay(ticks ? ticks : 1);
}

static bool s_unclaimed;
static bool s_coproc_failed;

bool kvm_wifi_coproc_failed(void)
{
    return s_coproc_failed;
}

void kvm_wifi_set_unclaimed(bool unclaimed)
{
    s_unclaimed = unclaimed;
}

esp_err_t kvm_wifi_init(void)
{
    const int32_t m = kvm_setting_int("net_mode");
    s_mode = (m == KVM_NET_WIFI_AP || m == KVM_NET_AUTO) ? (kvm_net_mode_t)m : KVM_NET_WIFI_STA;

    /* The stack comes up even when the C6 does not answer: the web server opens
     * its sockets next, and with no lwIP behind them that is an assert in
     * tcpip's lock - a boot loop after a warm restart caught the C6 mid-reset. */
    (void)esp_netif_init();
    (void)esp_event_loop_create_default();

    if (coproc_wifi_up() != ESP_OK) {
        s_coproc_failed = true; /* the network watchdog restarts sooner for this */
        return ESP_OK;          /* WiFi is optional; the warning is already logged */
    }
    /* A device nobody has claimed starts as the open setup hotspot, the same
     * one a board with Ethernet falls back to: only the page that sets the
     * password answers on it. */
    const bool setup = s_mode == KVM_NET_WIFI_AP && s_unclaimed && kvm_setting_bool("setup_ap");
    esp_err_t err = (s_mode == KVM_NET_WIFI_AP) ? wifi_start_ap(setup) : wifi_start_sta();
    if (err == ESP_OK && setup) {
        s_setup_ap = true;
        ESP_LOGW(TAG, "no password set - setup hotspot \"%s\" is open; "
                      "join it and set a password at http://192.168.4.1/", s_ssid);
    }
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "WiFi %s start failed", s_mode == KVM_NET_WIFI_AP ? "AP" : "station");
    }
    return ESP_OK; /* non-fatal regardless */
}

/*
 * The setup hotspot: the way in for a device that has no password yet and no
 * cable. It is open on purpose - the password it would otherwise invent gets
 * printed to a serial console and a display, and a board like the PoE one has
 * neither, so an invented password would lock the only door. What makes that
 * safe is the session it hands out: until a real password is set, a session may
 * reach the auth endpoints and nothing else, so the machine behind the KVM
 * cannot be driven through it (see kvm_auth_check).
 *
 * One-way trip: esp_hosted cannot be torn down (esp_hosted_deinit races its own
 * async transport init and asserts). Where the card shares the co-processor's
 * SD slot, the microSD stays unmounted until the next restart. That is the right
 * trade on a device nobody has claimed yet - there is nothing on the card to
 * serve while there is no way in.
 */
esp_err_t kvm_wifi_setup_ap_start(void)
{
    if (s_wifi_running) {
        return ESP_ERR_INVALID_STATE; /* the radio is already somebody else's */
    }
    if (kvm_storage_shares_wifi_slot()) {
        bool was_mounted = false;
        (void)kvm_storage_bus_suspend(&was_mounted); /* usually nothing to give up */
    }

    s_mode = KVM_NET_WIFI_AP;
    esp_err_t err = coproc_wifi_up();
    if (err != ESP_OK) {
        return err;
    }
    err = wifi_start_ap(true);
    if (err == ESP_OK) {
        s_setup_ap = true;
        ESP_LOGW(TAG, "no password set and no cable - setup hotspot \"%s\" is open; "
                      "join it and set a password at http://192.168.4.1/", s_ssid);
    }
    return err;
}

bool kvm_wifi_setup_ap_active(void)
{
    return s_setup_ap;
}

bool kvm_wifi_is_ap_address(uint32_t address_network_order)
{
    esp_netif_t *ap = s_ap_netif;
    if (!ap && s_mode == KVM_NET_WIFI_AP) {
        ap = s_netif;
    }
    if (!ap) {
        return false;
    }
    esp_netif_ip_info_t info = {0};
    return esp_netif_get_ip_info(ap, &info) == ESP_OK &&
           info.ip.addr == address_network_order;
}

void kvm_wifi_status(kvm_wifi_status_t *out)
{
    if (!out) {
        return;
    }
    out->mode = s_mode;
    out->active = s_mode == KVM_NET_WIFI_STA || s_mode == KVM_NET_WIFI_AP ||
                  (s_mode == KVM_NET_AUTO && s_netif && esp_netif_get_default_netif() == s_netif);
    out->up = s_up;
    out->rssi = s_rssi;
    out->ap_clients = 0;
    strlcpy(out->ssid, s_ssid, sizeof(out->ssid));
    if (s_mode == KVM_NET_WIFI_AP) {
        wifi_sta_list_t list = {0};
        if (esp_wifi_ap_get_sta_list(&list) == ESP_OK) {
            out->ap_clients = list.num;
        }
    }
}

static esp_err_t scan_collect(void)
{
    wifi_scan_config_t cfg = {0};
    esp_err_t err = esp_wifi_scan_start(&cfg, true); /* blocking, on the worker task */
    if (err != ESP_OK) {
        return err;
    }
    uint16_t n = SCAN_MAX_APS;
    static wifi_ap_record_t recs[SCAN_MAX_APS]; /* static: too big for the task stack */
    err = esp_wifi_scan_get_ap_records(&n, recs);
    if (err != ESP_OK) {
        return err;
    }
    xSemaphoreTake(s_scan_mu, portMAX_DELAY);
    s_scan_count = (n > SCAN_MAX_APS) ? SCAN_MAX_APS : n;
    for (int i = 0; i < s_scan_count; i++) {
        strlcpy(s_scan_aps[i].ssid, (const char *)recs[i].ssid, sizeof(s_scan_aps[i].ssid));
        s_scan_aps[i].rssi = recs[i].rssi;
        s_scan_aps[i].auth = (uint8_t)recs[i].authmode;
    }
    xSemaphoreGive(s_scan_mu);
    return ESP_OK;
}

static void wifi_scan_task(void *arg)
{
    (void)arg;
    esp_err_t err;
    if (s_wifi_running && (s_mode == KVM_NET_WIFI_STA || s_mode == KVM_NET_AUTO)) {
        /* A WiFi station is already up - scan on it (harmless if it is
         * associated; the scan briefly hops channels). No co-processor bring-up
         * and no teardown, so nothing to race. */
        (void)esp_wifi_start();
        err = scan_collect();
    } else {
        /*
         * Not scannable here. In Ethernet mode the co-processor is down; a scan
         * would mean bringing the C6 up and tearing it back down, but
         * esp_hosted_deinit() cannot be called safely (it races the async
         * transport init and asserts). In AP mode the
         * radio is a hotspot, not a scanner. Either way, switch to WiFi (station)
         * to scan.
         */
        err = ESP_ERR_NOT_SUPPORTED;
    }
    xSemaphoreTake(s_scan_mu, portMAX_DELAY);
    s_scan_state = (err == ESP_OK) ? SCAN_DONE : SCAN_ERROR;
    s_scan_why = (err == ESP_ERR_NOT_SUPPORTED) ? "Wi-Fi is off. Set the network mode to wifi or auto to scan."
                 : (err == ESP_OK)              ? ""
                                                : esp_err_to_name(err);
    const int found = s_scan_count;
    xSemaphoreGive(s_scan_mu);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "WiFi scan failed: %s", esp_err_to_name(err));
    } else {
        ESP_LOGI(TAG, "WiFi scan finished: %d networks", found);
    }
    vTaskDelete(NULL);
}

esp_err_t kvm_wifi_scan_start(void)
{
    if (!s_scan_mu) {
        s_scan_mu = xSemaphoreCreateMutex();
        if (!s_scan_mu) {
            return ESP_ERR_NO_MEM;
        }
    }
    xSemaphoreTake(s_scan_mu, portMAX_DELAY);
    if (s_scan_state == SCAN_RUNNING) {
        xSemaphoreGive(s_scan_mu);
        return ESP_ERR_INVALID_STATE; /* one at a time */
    }
    s_scan_state = SCAN_RUNNING;
    s_scan_count = 0;
    xSemaphoreGive(s_scan_mu);

    /* A worker, not this caller: the scan takes several seconds (a bus borrow and
     * a co-processor bring-up), and the web server runs on one task. */
    if (xTaskCreate(wifi_scan_task, "wifiscan", 6144, NULL, 5, NULL) != pdPASS) {
        s_scan_state = SCAN_ERROR;
        return ESP_FAIL;
    }
    return ESP_OK;
}

void kvm_wifi_scan_json(char *buf, size_t len)
{
    if (!buf || len < 32) {
        return;
    }
    const char *st = "idle";
    if (s_scan_mu) {
        xSemaphoreTake(s_scan_mu, portMAX_DELAY);
    }
    switch (s_scan_state) {
    case SCAN_RUNNING: st = "scanning"; break;
    case SCAN_DONE: st = "done"; break;
    case SCAN_ERROR: st = "error"; break;
    default: st = "idle"; break;
    }
    int o = snprintf(buf, len, "{\"status\":\"%s\",\"aps\":[", st);
    /* Room kept for the closing "]", the error text and "}". */
    const int tail = 100;
    for (int i = 0; i < s_scan_count && o > 0 && o < (int)len - tail; i++) {
        /* An SSID is any 32 bytes: escape quotes and backslashes, write control
         * bytes as \u00XX (6 bytes each at most, 32 of them). */
        char esc[32 * 6 + 1];
        int e = 0;
        for (const unsigned char *p = (const unsigned char *)s_scan_aps[i].ssid; *p; p++) {
            if (*p == '"' || *p == '\\') {
                esc[e++] = '\\';
                esc[e++] = (char)*p;
            } else if (*p < 0x20) {
                e += snprintf(esc + e, sizeof(esc) - e, "\\u%04x", *p);
            } else {
                esc[e++] = (char)*p;
            }
        }
        esc[e] = '\0';
        char item[sizeof(esc) + 48];
        const int n = snprintf(item, sizeof(item), "%s{\"ssid\":\"%s\",\"rssi\":%d,\"auth\":%u}", i ? "," : "",
                               esc, s_scan_aps[i].rssi, s_scan_aps[i].auth);
        if (n <= 0 || o + n >= (int)len - tail) {
            break; /* the rest does not fit: leave them out, keep the JSON whole */
        }
        memcpy(buf + o, item, (size_t)n + 1);
        o += n;
    }
    if (o > 0 && o < (int)len - 3) {
        o += snprintf(buf + o, len - o, "]");
    }
    if (s_scan_state == SCAN_ERROR && s_scan_why && o > 0 && o < (int)len - 96) {
        o += snprintf(buf + o, len - o, ",\"error\":\"%s\"", s_scan_why); /* fixed texts, no quotes */
    }
    if (o > 0 && o < (int)len - 1) {
        snprintf(buf + o, len - o, "}");
    }
    if (s_scan_mu) {
        xSemaphoreGive(s_scan_mu);
    }
}

#else /* !CONFIG_KVM_WIFI */

bool kvm_wifi_coproc_failed(void)
{
    return false;
}

void kvm_wifi_set_unclaimed(bool unclaimed)
{
    (void)unclaimed;
}

esp_err_t kvm_wifi_init(void)
{
    return ESP_OK;
}

void kvm_wifi_announce(void)
{
}

esp_err_t kvm_wifi_scan_start(void)
{
    return ESP_ERR_NOT_SUPPORTED;
}

esp_err_t kvm_wifi_setup_ap_start(void)
{
    return ESP_ERR_NOT_SUPPORTED;
}

bool kvm_wifi_setup_ap_active(void)
{
    return false;
}

bool kvm_wifi_is_ap_address(uint32_t address_network_order)
{
    (void)address_network_order;
    return false;
}

void kvm_wifi_scan_json(char *buf, size_t len)
{
    if (buf && len >= 28) {
        snprintf(buf, len, "{\"status\":\"idle\",\"aps\":[]}");
    }
}

void kvm_wifi_status(kvm_wifi_status_t *out)
{
    if (out) {
        out->mode = KVM_NET_ETHERNET;
        out->active = false;
        out->up = false;
        out->rssi = 0;
        out->ap_clients = 0;
        out->ssid[0] = '\0';
    }
}

#endif
