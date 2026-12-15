/*
 * SPDX-FileCopyrightText: 2026 Evgenij Spitsyn and ESP-KVM contributors
 * SPDX-License-Identifier: Apache-2.0
 */
#include "ethernet.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

#include "esp_attr.h"
#include "esp_check.h"
#include "esp_eth.h"
#include "esp_event.h"
#include "esp_timer.h"
#include "esp_log.h"
#include "esp_netif.h"
#include "lwip/sockets.h"
#include "mdns.h"
#include "sdkconfig.h"
#include "soc/lp_clkrst_reg.h"
#include "soc/soc.h"

#include "kvm_board_header.h"
#include "kvm_caps.h"
#include "kvm_ipv6.h"
#include "kvm_ts.h"
#include "kvm_settings.h"
#include "wifi.h" /* kvm_net_mode_t (net_mode enum) */

static const char *TAG = "net";

esp_err_t kvm_wol_send(const char *mac)
{
    /* Parse the six MAC octets. sscanf with %hhx keeps this to one line and
     * rejects anything that is not six colon-separated hex bytes. */
    uint8_t m[6];
    if (!mac || sscanf(mac, "%2hhx:%2hhx:%2hhx:%2hhx:%2hhx:%2hhx", &m[0], &m[1], &m[2], &m[3], &m[4],
                       &m[5]) != 6) {
        return ESP_ERR_INVALID_ARG;
    }

    /* The magic packet: six 0xFF bytes, then the target MAC sixteen times. */
    uint8_t pkt[6 + 16 * 6];
    memset(pkt, 0xFF, 6);
    for (int i = 0; i < 16; i++) {
        memcpy(pkt + 6 + i * 6, m, 6);
    }

    /*
     * Wake-on-LAN is a subnet broadcast, and IPv6 has no broadcast at all - the
     * magic packet only exists over IPv4. On a v6-only network this cannot work,
     * so say so once and take the control out of the console rather than letting
     * it fail silently every time it is pressed.
     */
    esp_netif_t *netif = esp_netif_get_default_netif();
    esp_netif_ip_info_t ip4;
    if (!netif || esp_netif_get_ip_info(netif, &ip4) != ESP_OK || ip4.ip.addr == 0) {
        kvm_cap_report(KVM_CAP_WOL, false,
                       "Wake-on-LAN is an IPv4 broadcast; this device has no IPv4 address");
        ESP_LOGW(TAG, "WoL needs an IPv4 address and this device has none");
        return ESP_ERR_INVALID_STATE;
    }

    int s = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    if (s < 0) {
        return ESP_FAIL;
    }
    const int on = 1;
    setsockopt(s, SOL_SOCKET, SO_BROADCAST, &on, sizeof(on));
    struct sockaddr_in dst = {
        .sin_family = AF_INET,
        .sin_port = htons(9), /* discard port, the usual WoL destination */
        .sin_addr.s_addr = htonl(INADDR_BROADCAST),
    };
    int sent = sendto(s, pkt, sizeof(pkt), 0, (struct sockaddr *)&dst, sizeof(dst));
    close(s);
    if (sent != (int)sizeof(pkt)) {
        ESP_LOGW(TAG, "WoL send failed (%d)", sent);
        return ESP_FAIL;
    }
    ESP_LOGI(TAG, "WoL magic packet sent to %s", mac);
    return ESP_OK;
}

/*
 * The IPv4 address, recorded so the certificate can name it.
 *
 * Writing NVS needs more stack than the system event task's 2.3 KB, so it goes
 * on a task made for the purpose and thrown away after - the same shape the
 * IPv6 recorder uses, and for the same reason.
 *
 * Outside the Ethernet block on purpose: a board with no wired port records its
 * address the same way, from the WiFi event, and the certificate needs it just
 * as much there.
 */
static kvm_net_ip4_identity_cb_t s_ip4_cb;
/* One per link: in "auto" both get a lease at boot, seconds apart. */
static volatile bool s_ip4_busy[KVM_IP4_LINKS];

typedef struct {
    int link;
    char ip[16];
} ip4_job_t;

static void ip4_identity_task(void *arg)
{
    ip4_job_t *job = (ip4_job_t *)arg;
    if (s_ip4_cb && s_ip4_cb(job->ip, job->link)) {
        ESP_LOGI(TAG, "recorded for the certificate; it names this address from the next restart");
    }
    s_ip4_busy[job->link] = false;
    free(job);
    vTaskDelete(NULL);
}

void kvm_net_set_ip4_identity_cb(kvm_net_ip4_identity_cb_t cb)
{
    s_ip4_cb = cb;
}

void kvm_net_record_ip4(const char *ip, int link)
{
    if (!s_ip4_cb || link < 0 || link >= KVM_IP4_LINKS || s_ip4_busy[link] || !ip || !ip[0]) {
        return;
    }
    ip4_job_t *job = calloc(1, sizeof(*job));
    if (!job) {
        return;
    }
    job->link = link;
    strlcpy(job->ip, ip, sizeof(job->ip));
    s_ip4_busy[link] = true;
    if (xTaskCreate(ip4_identity_task, "ip4_ident", 4096, job, 4, NULL) != pdPASS) {
        s_ip4_busy[link] = false;
        free(job); /* the next lease or the next boot tries again */
    }
}

#if CONFIG_KVM_ETH_ENABLE
static esp_eth_netif_glue_handle_t s_eth_glue;
static esp_netif_t *s_eth_netif;
static esp_eth_handle_t s_eth_handle;

static void eth_on_got_ip(void *arg, esp_event_base_t base, int32_t id, void *data)
{
    (void)arg;
    (void)base;
    (void)id;
    ip_event_got_ip_t *e = (ip_event_got_ip_t *)data;
    if (e->esp_netif != s_eth_netif) {
        return; /* the USB network reports its lease as Ethernet too (usb_net.c) */
    }
    ESP_LOGI(TAG, "Got IP: " IPSTR, IP2STR(&e->ip_info.ip));
    /* The scheme the server is actually listening on: printing http:// while
     * port 80 only redirects sends the reader through an extra hop. */
    const char *scheme = kvm_setting_bool("sec_https") ? "https" : "http";
    ESP_LOGI(TAG, "Open %s://" IPSTR "/ or %s://%s.local/", scheme, IP2STR(&e->ip_info.ip), scheme,
             kvm_setting_str("net_hostname"));
    char text[16];
    snprintf(text, sizeof(text), IPSTR, IP2STR(&e->ip_info.ip));
    kvm_net_record_ip4(text, KVM_IP4_MAIN);
}

/* Live link state, so the console can show whether the cable is up and at what
 * speed. Updated from the driver's connect/disconnect events. */
static volatile bool s_eth_up = false;
static volatile int s_eth_mbps = 0;

/*
 * In "auto" both links can be on the same network, and the WiFi station would
 * answer espkvm.local too - a browser that takes its address gets the slower
 * link (about 8 Mbit/s over the co-processor against 10+ on the cable, which
 * H.264 of a moving picture fills). So while the cable is up only Ethernet
 * answers, and the station takes over the name when the cable goes.
 *
 * Applied a moment after the change: mDNS reacts to the same events itself,
 * and acting first would be undone.
 */
static esp_timer_handle_t s_mdns_timer;

static void mdns_policy(void *arg)
{
    (void)arg;
    esp_netif_t *sta = esp_netif_get_handle_from_ifkey("WIFI_STA_DEF");
    if (!sta) {
        return;
    }
    if (s_eth_up) {
        (void)mdns_netif_action(sta, MDNS_EVENT_DISABLE_IP4 | MDNS_EVENT_DISABLE_IP6);
    } else {
        (void)mdns_netif_action(sta, MDNS_EVENT_ENABLE_IP4 | MDNS_EVENT_ENABLE_IP6 |
                                         MDNS_EVENT_ANNOUNCE_IP4 | MDNS_EVENT_ANNOUNCE_IP6);
    }
}

void kvm_net_mdns_policy_soon(void)
{
    if (!s_mdns_timer) {
        const esp_timer_create_args_t a = {.callback = mdns_policy, .name = "mdns_pol"};
        if (esp_timer_create(&a, &s_mdns_timer) != ESP_OK) {
            return;
        }
    }
    (void)esp_timer_stop(s_mdns_timer);
    (void)esp_timer_start_once(s_mdns_timer, 1500 * 1000);
}

static void eth_on_event(void *arg, esp_event_base_t base, int32_t id, void *data)
{
    (void)arg;
    (void)base;
    (void)data;
    if (id == ETHERNET_EVENT_CONNECTED) {
        eth_speed_t speed = ETH_SPEED_10M;
        if (esp_eth_ioctl(s_eth_handle, ETH_CMD_G_SPEED, &speed) == ESP_OK) {
            s_eth_mbps = (speed == ETH_SPEED_100M) ? 100 : 10;
        }
        s_eth_up = true;
        ESP_LOGI(TAG, "Ethernet link up (%d Mbps)", s_eth_mbps);
        /* IPv6 starts here rather than at init: forming the link-local address
         * needs the interface to be up, and everything else is autoconfigured
         * from the router once it is. */
        kvm_ipv6_start(s_eth_netif);
        kvm_net_mdns_policy_soon();
    } else if (id == ETHERNET_EVENT_DISCONNECTED) {
        s_eth_up = false;
        s_eth_mbps = 0;
        ESP_LOGI(TAG, "Ethernet link down");
        kvm_net_mdns_policy_soon();
    }
}

void kvm_eth_link(bool *up, int *mbps)
{
    if (up) {
        *up = s_eth_up;
    }
    if (mbps) {
        *mbps = s_eth_mbps;
    }
}
#else
void kvm_net_mdns_policy_soon(void)
{
}
#endif /* CONFIG_KVM_ETH_ENABLE */

void kvm_net_advertise(const char *hostname)
{
    /* Called from whichever address arrives first, and there may be several (a
     * v4 lease and an autoconfigured v6 address land seconds apart), so this has
     * to be safe to call more than once - the service would otherwise be
     * registered twice. */
    static bool advertised;
    if (advertised) {
        return;
    }

    esp_err_t mdns_err = mdns_init();
    if (mdns_err != ESP_OK) {
        ESP_LOGW(TAG, "mDNS init failed: %s", esp_err_to_name(mdns_err));
        return;
    }
    mdns_err = mdns_hostname_set(hostname);
    if (mdns_err != ESP_OK) {
        ESP_LOGW(TAG, "mDNS hostname: %s", esp_err_to_name(mdns_err));
    }
    /*
     * The instance name is what a discovery tool lists, so it carries the name
     * the operator chose rather than a constant every device shares - otherwise
     * someone running several of these sees the same "ESP-KVM" repeated and has
     * to open each one to tell them apart.
     *
     * Deliberately nothing else: mDNS is multicast to the whole link,
     * unauthenticated, and pushed at every device on it whether or not it could
     * ever log in. A firmware version in a TXT record would hand out exactly
     * which known bugs apply, for free, to anyone listening. The hostname is
     * already public here (it is the .local name) and is the operator's own
     * word, so it discloses nothing they did not choose to. net_mdns_ident
     * adds the product and the board, still never the version.
     */
    mdns_err = mdns_instance_name_set((hostname && hostname[0]) ? hostname : "ESP-KVM");
    if (mdns_err != ESP_OK) {
        ESP_LOGW(TAG, "mDNS instance: %s", esp_err_to_name(mdns_err));
    }
    /* AP (setup hotspot) mode serves the console in the clear regardless of the
     * TLS setting (the captive-portal browser can't clear the self-signed cert),
     * so advertise the port that actually answers there. */
    const bool ap_mode = (kvm_setting_int("net_mode") == KVM_NET_WIFI_AP);
    const bool tls = kvm_setting_bool("sec_https") && !ap_mode;
    const bool ident = kvm_setting_bool("net_mdns_ident");
    mdns_txt_item_t http_txt[] = {
        {"path", "/"},
        {"product", "ESP-KVM"},
        {"board", kvm_board_id()},
    };
    const size_t txt_n = ident ? 3 : 1;
    /* Advertised under the service the device really answers, so a browser or a
     * discovery tool lands on the working port. */
    mdns_err = mdns_service_add(NULL, tls ? "_https" : "_http", "_tcp", tls ? 443 : 80, http_txt,
                                txt_n);
    if (mdns_err == ESP_OK && ident) {
        /* A service of its own, so "every ESP-KVM here" is one query. */
        mdns_txt_item_t kvm_txt[] = {
            {"board", kvm_board_id()},
            {"scheme", tls ? "https" : "http"},
        };
        esp_err_t e = mdns_service_add(NULL, "_espkvm", "_tcp", tls ? 443 : 80, kvm_txt, 2);
        if (e != ESP_OK) {
            ESP_LOGW(TAG, "mDNS _espkvm: %s", esp_err_to_name(e));
        }
    }
    if (mdns_err != ESP_OK) {
        ESP_LOGW(TAG, "mDNS service: %s", esp_err_to_name(mdns_err));
    } else {
        advertised = true;
        ESP_LOGI(TAG, "mDNS: %s://%s.local/", tls ? "https" : "http", hostname);
    }
}

/*
 * Reset the Ethernet MAC before every software restart and panic reset.
 *
 * IDF resets the SDMMC DMA on the way down but not the EMAC one (esp-idf #19085).
 * The EMAC keeps writing received frames into the old run's buffers, which are
 * the next boot's memory. This is not what rolls OTA updates back: those went on
 * at the same rate with the reset in (2 of 12).
 * Linked with --wrap=esp_restart_noos, which esp_restart() and the panic handler
 * both end in. Remove once IDF resets the EMAC in esp_system_reset_modules_on_exit:
 * https://github.com/espressif/esp-idf/issues/19085
 */
void __real_esp_restart_noos(void) __attribute__((noreturn));

IRAM_ATTR void __wrap_esp_restart_noos(void)
{
    SET_PERI_REG_MASK(LP_CLKRST_HP_SDMMC_EMAC_RST_CTRL_REG, LP_CLKRST_RST_EN_EMAC);
    CLEAR_PERI_REG_MASK(LP_CLKRST_HP_SDMMC_EMAC_RST_CTRL_REG, LP_CLKRST_RST_EN_EMAC);
    __real_esp_restart_noos();
}

#if CONFIG_KVM_ETH_ENABLE

static void eth_start(void)
{
    if (esp_eth_start(s_eth_handle) != ESP_OK) {
        ESP_LOGE(TAG, "eth start failed");
        return;
    }
    const char *hostname = kvm_setting_str("net_hostname");
    kvm_net_advertise(hostname && hostname[0] ? hostname : CONFIG_KVM_MDNS_HOSTNAME);
}

static void eth_start_task(void *arg)
{
    (void)arg;
    eth_start();
    vTaskDelete(NULL);
}

esp_err_t ethernet_init(void)
{
    esp_err_t err = esp_netif_init();
    if (err != ESP_OK && err != ESP_ERR_INVALID_STATE) {
        return err;
    }
    err = esp_event_loop_create_default();
    if (err != ESP_OK && err != ESP_ERR_INVALID_STATE) {
        return err;
    }

    eth_mac_config_t mac_config = ETH_MAC_DEFAULT_CONFIG();
    eth_phy_config_t phy_config = ETH_PHY_DEFAULT_CONFIG();
    phy_config.phy_addr = CONFIG_KVM_ETH_PHY_ADDR;
    phy_config.reset_gpio_num = CONFIG_KVM_ETH_PHY_RST_GPIO;

    eth_esp32_emac_config_t emac_config = ETH_ESP32_EMAC_DEFAULT_CONFIG();
    emac_config.interface = EMAC_DATA_INTERFACE_RMII;
#if defined(CONFIG_KVM_ETH_RMII_CLK_OUT_GPIO) && CONFIG_KVM_ETH_RMII_CLK_OUT_GPIO >= 0 && !SOC_EMAC_RMII_CLK_OUT_INTERNAL_LOOPBACK
    /* No clock of the board's own for the PHY: the P4 makes the 50 MHz on one
       pin and a trace brings it back to the clock input, as on the SparkFun
       RedBoard. */
    emac_config.clock_config.rmii.clock_mode = EMAC_CLK_OUT;
    emac_config.clock_config.rmii.clock_gpio = CONFIG_KVM_ETH_RMII_CLK_OUT_GPIO;
    emac_config.clock_config_out_in.rmii.clock_mode = EMAC_CLK_EXT_IN;
    emac_config.clock_config_out_in.rmii.clock_gpio = CONFIG_KVM_ETH_RMII_CLK_GPIO;
#else
    emac_config.clock_config.rmii.clock_mode = EMAC_CLK_EXT_IN;
    emac_config.clock_config.rmii.clock_gpio = CONFIG_KVM_ETH_RMII_CLK_GPIO;
#endif
#if SOC_EMAC_USE_MULTI_IO_MUX
    emac_config.emac_dataif_gpio.rmii.tx_en_num = CONFIG_KVM_ETH_RMII_TX_EN_GPIO;
    emac_config.emac_dataif_gpio.rmii.txd0_num = CONFIG_KVM_ETH_RMII_TXD0_GPIO;
    emac_config.emac_dataif_gpio.rmii.txd1_num = CONFIG_KVM_ETH_RMII_TXD1_GPIO;
    emac_config.emac_dataif_gpio.rmii.crs_dv_num = CONFIG_KVM_ETH_RMII_CRS_DV_GPIO;
    emac_config.emac_dataif_gpio.rmii.rxd0_num = CONFIG_KVM_ETH_RMII_RXD0_GPIO;
    emac_config.emac_dataif_gpio.rmii.rxd1_num = CONFIG_KVM_ETH_RMII_RXD1_GPIO;
#endif
    emac_config.smi_gpio.mdc_num = CONFIG_KVM_ETH_MDC_GPIO;
    emac_config.smi_gpio.mdio_num = CONFIG_KVM_ETH_MDIO_GPIO;

    esp_eth_mac_t *mac = esp_eth_mac_new_esp32(&emac_config, &mac_config);
    ESP_RETURN_ON_FALSE(mac, ESP_FAIL, TAG, "eth mac");
    esp_eth_phy_t *phy = esp_eth_phy_new_generic(&phy_config);
    if (!phy) {
        mac->del(mac);
        ESP_LOGE(TAG, "eth phy");
        return ESP_FAIL;
    }
    esp_eth_config_t eth_config = ETH_DEFAULT_CONFIG(mac, phy);
    err = esp_eth_driver_install(&eth_config, &s_eth_handle);
    if (err != ESP_OK) {
        /* No PHY clock, no PHY: the board has no Ethernet as built here. */
        ESP_LOGE(TAG, "eth install: %s", esp_err_to_name(err));
        phy->del(phy);
        mac->del(mac);
        s_eth_handle = NULL;
        return err;
    }
#if CONFIG_ETH_SOFT_FLOW_CONTROL
    /* Ask the switch to pause instead of dropping frames when the receive
     * buffers fill. A burst from a fast server (an image read over HTTP, an
     * upload) otherwise loses packets, and each loss stalls TCP. */
    bool flow = true;
    if (esp_eth_ioctl(s_eth_handle, ETH_CMD_S_FLOW_CTRL, &flow) != ESP_OK) {
        ESP_LOGW(TAG, "no flow control");
    }
#endif

    /* Routers advertise to the IPv6 all-nodes group, and lwIP never joins it: it
     * expects the interface to receive it. The MAC drops every group nobody
     * asked for, so without this the device misses the advertisements. */
    static const uint8_t all_nodes[6] = {0x33, 0x33, 0x00, 0x00, 0x00, 0x01};
    if (esp_eth_ioctl(s_eth_handle, ETH_CMD_ADD_MAC_FILTER, (void *)all_nodes) != ESP_OK) {
        ESP_LOGW(TAG, "no IPv6 router advertisements");
    }

    esp_netif_config_t netif_cfg = ESP_NETIF_DEFAULT_ETH();
    s_eth_netif = esp_netif_new(&netif_cfg);
    ESP_RETURN_ON_FALSE(s_eth_netif, ESP_FAIL, TAG, "netif");
    /* The name is a setting, not a build-time constant: two of these on one
     * network otherwise answer to the same mDNS address. */
    const char *hostname = kvm_setting_str("net_hostname");
    if (!hostname || !hostname[0]) {
        hostname = CONFIG_KVM_MDNS_HOSTNAME;
    }
    ESP_RETURN_ON_ERROR(esp_netif_set_hostname(s_eth_netif, hostname), TAG, "hostname");
    s_eth_glue = esp_eth_new_netif_glue(s_eth_handle);
    ESP_RETURN_ON_ERROR(esp_netif_attach(s_eth_netif, s_eth_glue), TAG, "glue");
    ESP_RETURN_ON_ERROR(esp_event_handler_register(IP_EVENT, IP_EVENT_ETH_GOT_IP, eth_on_got_ip, NULL),
                        TAG, "ip ev");
    ESP_RETURN_ON_ERROR(
        esp_event_handler_register(ETH_EVENT, ESP_EVENT_ANY_ID, eth_on_event, NULL), TAG, "eth ev");

    /*
     * Static addressing, when the operator has turned DHCP off. A malformed
     * address falls back to DHCP rather than stranding the device on boot; a
     * valid-but-wrong one (unreachable gateway, say) is recovered with the reset
     * button, which reverts to DHCP the same way it clears a forgotten password.
     */
    if (!kvm_setting_bool("net_dhcp")) {
        esp_netif_ip_info_t ip = {0};
        if (esp_netif_str_to_ip4(kvm_setting_str("net_ip"), &ip.ip) == ESP_OK &&
            esp_netif_str_to_ip4(kvm_setting_str("net_mask"), &ip.netmask) == ESP_OK &&
            esp_netif_str_to_ip4(kvm_setting_str("net_gw"), &ip.gw) == ESP_OK) {
            esp_netif_dhcpc_stop(s_eth_netif); /* ok if it was not running yet */
            if (esp_netif_set_ip_info(s_eth_netif, &ip) == ESP_OK) {
                esp_netif_dns_info_t dns = {0};
                if (esp_netif_str_to_ip4(kvm_setting_str("net_dns"), &dns.ip.u_addr.ip4) == ESP_OK) {
                    dns.ip.type = ESP_IPADDR_TYPE_V4;
                    esp_netif_set_dns_info(s_eth_netif, ESP_NETIF_DNS_MAIN, &dns);
                }
                const char *scheme = kvm_setting_bool("sec_https") ? "https" : "http";
                ESP_LOGI(TAG, "Static IP. Open %s://" IPSTR "/ or %s://%s.local/", scheme,
                         IP2STR(&ip.ip), scheme, hostname);
            } else {
                ESP_LOGW(TAG, "could not apply the static address; falling back to DHCP");
                esp_netif_dhcpc_start(s_eth_netif);
            }
        } else {
            ESP_LOGW(TAG, "static addressing is on but the address is not valid; using DHCP");
        }
    }

    /* esp_eth_start() waits for the PHY to finish autonegotiation, about 2.7 s
     * with a cable in. Started on its own task, the web server, USB and capture
     * come up meanwhile instead of after it. */
    if (xTaskCreate(eth_start_task, "eth_start", 4096, NULL, 5, NULL) != pdPASS) {
        eth_start();
    }
    return ESP_OK;
}
#else
esp_err_t ethernet_init(void)
{
    ESP_LOGW(TAG, "Ethernet disabled (enable KVM_BOARD_ETH_ENABLE for HTTP)");
    return ESP_OK;
}

void kvm_eth_link(bool *up, int *mbps)
{
    if (up) {
        *up = false;
    }
    if (mbps) {
        *mbps = 0;
    }
}
#endif

/* @p got is @p asked plus "-" and digits: the rename a clash causes. Any other
   difference (Tailscale lowercases and drops odd characters) is not one. */
static bool renamed(const char *asked, const char *got)
{
    const size_t n = strlen(asked);
    if (!n || strncasecmp(asked, got, n) != 0 || got[n] != '-' || !got[n + 1]) {
        return false;
    }
    for (const char *p = got + n + 1; *p; p++) {
        if (*p < '0' || *p > '9') {
            return false;
        }
    }
    return true;
}

void kvm_net_name_taken(char *lan, size_t lan_len, char *tailnet, size_t tailnet_len)
{
    lan[0] = tailnet[0] = '\0';
    const char *host = kvm_setting_str("net_hostname");
    if (!host || !host[0]) {
        host = CONFIG_KVM_MDNS_HOSTNAME;
    }
    char cur[MDNS_NAME_BUF_LEN] = "";
    if (mdns_hostname_get(cur) == ESP_OK && renamed(host, cur)) {
        strlcpy(lan, cur, lan_len);
    }

    kvm_ts_status_t ts;
    kvm_ts_status(&ts);
    if (!ts.up || !ts.name[0]) {
        return;
    }
    char label[64];
    strlcpy(label, ts.name, sizeof(label));
    char *dot = strchr(label, '.');
    if (dot) {
        *dot = '\0';
    }
    const char *asked = kvm_setting_str("ts_hostname");
    if (!asked || !asked[0]) {
        asked = host;
    }
    if (renamed(asked, label)) {
        strlcpy(tailnet, label, tailnet_len);
    }
}
