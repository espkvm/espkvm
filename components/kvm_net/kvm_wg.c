/*
 * SPDX-FileCopyrightText: 2026 Evgenij Spitsyn and ESP-KVM contributors
 * SPDX-License-Identifier: Apache-2.0
 *
 * See kvm_wg.h. A classic single-peer WireGuard client, built on the same
 * bundled wireguard_lwip stack that the Tailscale client (kvm_ts) uses - so the
 * two share one WireGuard implementation and can both live in the firmware,
 * selectable at runtime, instead of colliding as two separate stacks.
 *
 * This is the "classic" mode of wireguard_lwip: an internal UDP socket bound to
 * a listen port sends encrypted traffic straight to the peer's endpoint (no
 * DERP/magicsock, which kvm_ts opts into). Split tunnel: the WireGuard netif is
 * not made the default route, so only the tunnel subnet goes through it and the
 * console stays reachable on the LAN. The private key is generated on the device
 * (X25519 via PSA) if the operator does not supply one.
 *
 * With AmneziaWG options set (wg_awg), the same tunnel speaks AmneziaWG: the
 * packets change on the outside only (kvm_awg.c), through wireguard_lwip's wire
 * hook. Tailscale, on the same stack, never sets the hook and stays plain.
 *
 * Every wireguard_lwip / lwIP call here runs from the worker task, never from an
 * lwIP callback, so it is wrapped in the TCP/IP core lock (enabled in sdkconfig).
 */
#include "kvm_wg.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/time.h>
#include <time.h>

#include "esp_event.h"
#include "esp_log.h"
#include "esp_netif.h"
#include "esp_random.h"
#include "esp_sntp.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "lwip/netdb.h"
#include "lwip/netif.h"
#include "lwip/tcpip.h"
#include "mbedtls/base64.h"
#include "mbedtls/platform_util.h"
#include "psa/crypto.h"
#include "wireguardif.h"

#include "kvm_awg.h"
#include "kvm_caps.h"
#include "kvm_ipv6.h"
#include "kvm_settings.h"

#define TAG "kvm_wg"
#define WG_LISTEN_PORT 51820

static SemaphoreHandle_t s_mtx;
static SemaphoreHandle_t s_apply_sem;
static TaskHandle_t s_task;

/* Owned by the worker task. The netif is heap-allocated and spliced into lwIP's
 * list by wireguardif_init; s_started gates status reads and the periodic pump. */
static struct netif *s_netif;
static uint8_t s_peer_idx = WIREGUARDIF_INVALID_INDEX;
static bool s_started;
static bool s_sntp_started;

/* Config strings must outlive the interface: wireguardif copies what it needs at
 * add-peer time, but the private key string is held by the init data during
 * init. Keep our own copies and only status reads them, under the lock. */
static char s_priv[48];
static char s_pubkey[48]; /* our public key, cached for status */
static char s_addr[40];

/* Why the tunnel is not running, for the console; empty when nothing is wrong
 * that the operator can fix. Under s_mtx. */
static char s_error[96];

/* The AmneziaWG options of the running tunnel. Set only while no tunnel is up
 * (wg_reconcile stops it first); read by the hook on the TCP/IP thread. */
static kvm_awg_t s_awg;
static bool s_awg_on;

static void wg_task(void *arg);
static void stop_tunnel_netif(struct netif *netif);

/* All wireguard_lwip calls here are from the worker task (never an lwIP
 * callback), so an unconditional core lock is safe and never re-enters. */
static inline void wg_lock(void) { LOCK_TCPIP_CORE(); }
static inline void wg_unlock(void) { UNLOCK_TCPIP_CORE(); }

static void set_error(const char *msg)
{
    xSemaphoreTake(s_mtx, portMAX_DELAY);
    snprintf(s_error, sizeof(s_error), "%s", msg ? msg : "");
    xSemaphoreGive(s_mtx);
}

/* True once the interface has an address. Like kvm_ts, we both catch GOT_IP and
 * check the live netif, so a config change after boot still sees the network. */
static volatile bool s_net_up;

static bool net_is_up(void)
{
    if (s_net_up) {
        return true;
    }
    esp_netif_t *netif = esp_netif_get_default_netif();
    esp_netif_ip_info_t ip;
    if (netif && esp_netif_get_ip_info(netif, &ip) == ESP_OK && ip.ip.addr != 0) {
        s_net_up = true;
    } else if (kvm_ipv6_routable(NULL, 0)) {
        /* An IPv6-only network still counts as up. Whether the peer can actually
         * be reached over it is the tunnel's problem to report - refusing to
         * start at all would leave the operator with no error to read. */
        s_net_up = true;
    }
    return s_net_up;
}

/* The tunnel bring-up resolves the peer endpoint, which needs DNS/DHCP up. At
 * cold boot that is not ready yet, so wait for the link and re-nudge the worker
 * when the IP arrives - otherwise a DNS-name endpoint fails to resolve once and
 * the tunnel never comes up (a literal-IP endpoint happened to dodge this). */
static void on_got_ip(void *arg, esp_event_base_t base, int32_t id, void *data)
{
    (void)arg;
    (void)base;
    (void)id;
    const ip_event_got_ip_t *e = data;
    const char *key = e->esp_netif ? esp_netif_get_ifkey(e->esp_netif) : NULL;
    if (key && strcmp(key, "USB_NCM") == 0) {
        return; /* the target's lease (usb_net.c) is not a way out */
    }
    s_net_up = true;
    kvm_wg_apply();
}

/* See kvm_wg.h. Logged when SNTP sets the clock: a WireGuard reconnect across a
 * reboot needs a real time or the peer rejects a rewound handshake timestamp. */
static void on_time_synced(struct timeval *tv)
{
    const time_t now = tv ? tv->tv_sec : 0;
    struct tm t;
    gmtime_r(&now, &t);
    char buf[24];
    strftime(buf, sizeof(buf), "%Y-%m-%d %H:%M:%S", &t);
    ESP_LOGI(TAG, "clock synced over SNTP: %s UTC", buf);
}

/* ---- keys (X25519 via PSA) ---------------------------------------------- */

static bool b64_encode(const uint8_t *raw, size_t n, char *out, size_t out_n)
{
    size_t olen = 0;
    return mbedtls_base64_encode((unsigned char *)out, out_n, &olen, raw, n) == 0;
}

/** Generate a Curve25519 private key, returned base64 in @p out. */
static bool gen_private_key(char *out, size_t out_n)
{
    if (psa_crypto_init() != PSA_SUCCESS) {
        return false;
    }
    psa_key_attributes_t attr = PSA_KEY_ATTRIBUTES_INIT;
    psa_set_key_type(&attr, PSA_KEY_TYPE_ECC_KEY_PAIR(PSA_ECC_FAMILY_MONTGOMERY));
    psa_set_key_bits(&attr, 255);
    psa_set_key_usage_flags(&attr, PSA_KEY_USAGE_EXPORT);
    mbedtls_svc_key_id_t id = MBEDTLS_SVC_KEY_ID_INIT;
    if (psa_generate_key(&attr, &id) != PSA_SUCCESS) {
        return false;
    }
    uint8_t raw[32];
    size_t rn = 0;
    const bool ok = psa_export_key(id, raw, sizeof(raw), &rn) == PSA_SUCCESS && rn == 32 &&
                    b64_encode(raw, 32, out, out_n);
    psa_destroy_key(id);
    return ok;
}

/** Derive the base64 public key from a base64 private key. */
static bool derive_public_key(const char *priv_b64, char *out, size_t out_n)
{
    if (psa_crypto_init() != PSA_SUCCESS || !priv_b64 || !priv_b64[0]) {
        return false;
    }
    uint8_t raw[32];
    size_t rn = 0;
    if (mbedtls_base64_decode(raw, sizeof(raw), &rn, (const unsigned char *)priv_b64,
                              strlen(priv_b64)) != 0 ||
        rn != 32) {
        return false;
    }
    psa_key_attributes_t attr = PSA_KEY_ATTRIBUTES_INIT;
    psa_set_key_type(&attr, PSA_KEY_TYPE_ECC_KEY_PAIR(PSA_ECC_FAMILY_MONTGOMERY));
    psa_set_key_bits(&attr, 255);
    psa_set_key_usage_flags(&attr, PSA_KEY_USAGE_EXPORT);
    mbedtls_svc_key_id_t id = MBEDTLS_SVC_KEY_ID_INIT;
    if (psa_import_key(&attr, raw, rn, &id) != PSA_SUCCESS) {
        return false;
    }
    uint8_t pub[32];
    size_t pn = 0;
    const bool ok = psa_export_public_key(id, pub, sizeof(pub), &pn) == PSA_SUCCESS && pn == 32 &&
                    b64_encode(pub, 32, out, out_n);
    psa_destroy_key(id);
    return ok;
}

/* ---- AmneziaWG: kvm_awg.c on wireguard_lwip's wire hook -------------------- */

void kvm_awg_random(void *buf, size_t n)
{
    esp_fill_random(buf, n);
}

static uint32_t awg_header(void *ctx, uint8_t type)
{
    return kvm_awg_header(ctx, type);
}

static uint8_t awg_input(void *ctx, uint8_t *data, size_t len, size_t *offset, size_t *msg_len)
{
    return kvm_awg_input(ctx, data, len, offset, msg_len);
}

/* One datagram of @p n bytes, filled by kvm_awg: an I packet (i >= 0) or junk. */
static void awg_send_extra(const kvm_awg_t *c, int i, size_t n, wireguard_wire_send_fn send,
                           void *send_ctx)
{
    struct pbuf *p = pbuf_alloc(PBUF_TRANSPORT, (u16_t)n, PBUF_RAM);
    if (!p) {
        return;
    }
    if (i >= 0) {
        n = kvm_awg_ipacket(c, i, p->payload, p->len);
        pbuf_realloc(p, (u16_t)n);
    } else if (n) {
        kvm_awg_random(p->payload, n);
    }
    if (n || i < 0) {
        send(send_ctx, p); /* best effort: a lost one changes nothing */
    }
    pbuf_free(p);
}

static err_t awg_output(void *ctx, uint8_t type, struct pbuf *msg, wireguard_wire_send_fn send,
                        void *send_ctx)
{
    const kvm_awg_t *c = ctx;
    if (type == KVM_AWG_INIT) {
        /* Ahead of each handshake, as amneziawg-go: I1..I5, then the junk. */
        for (int i = 0; i < KVM_AWG_IPACKETS; i++) {
            if (c->ipacket[i]) {
                awg_send_extra(c, i, KVM_AWG_MAX_PACKET, send, send_ctx);
            }
        }
        for (uint32_t j = 0; j < c->jc; j++) {
            awg_send_extra(c, -1, kvm_awg_junk_len(c), send, send_ctx);
        }
    }
    const size_t pre = kvm_awg_prefix(c, type);
    const size_t len = msg->tot_len;
    const size_t tail = kvm_awg_trailer(c, type, pre + len);
    if (!pre && !tail && !c->hp) {
        return send(send_ctx, msg); /* only the type field differs: as it is */
    }
    struct pbuf *p = pbuf_alloc(PBUF_TRANSPORT, (u16_t)(pre + len + tail), PBUF_RAM);
    if (!p) {
        return ERR_MEM;
    }
    pbuf_copy_partial(msg, (uint8_t *)p->payload + pre, (u16_t)len, 0);
    kvm_awg_seal(c, type, p->payload, len, tail);
    const err_t err = send(send_ctx, p);
    pbuf_free(p);
    return err;
}

static const struct wireguard_wire_ops s_awg_ops = {
    .header = awg_header,
    .output = awg_output,
    .input = awg_input,
};

/* ---- lifecycle ----------------------------------------------------------- */

/* Tear the tunnel down. Flips s_started under the lock first so a concurrent
 * status read never touches the netif while it is being removed, then does the
 * blocking teardown under the core lock. */
static void stop_tunnel(void)
{
    xSemaphoreTake(s_mtx, portMAX_DELAY);
    const bool was = s_started;
    struct netif *netif = s_netif;
    s_started = false;
    s_netif = NULL;
    s_peer_idx = WIREGUARDIF_INVALID_INDEX;
    xSemaphoreGive(s_mtx);
    if (was && netif) {
        wg_lock();
        wireguardif_shutdown(netif);
        netif_set_link_down(netif);
        netif_set_down(netif);
        netif_remove(netif);
        wireguardif_free(netif); /* the device and its keys, not only the netif */
        wg_unlock();
        free(netif);
    }
}

/* The worker's 8 KB of internal RAM is only spent once WireGuard is on: most
 * devices never turn it on, and internal RAM is what runs out on this chip. */
static esp_err_t start_task(void)
{
    if (s_task) {
        return ESP_OK;
    }
    if (xTaskCreate(wg_task, "kvm_wg", 8192, NULL, 5, &s_task) != pdPASS) {
        s_task = NULL;
        return ESP_ERR_NO_MEM;
    }
    return ESP_OK;
}

esp_err_t kvm_wg_init(void)
{
    if (s_mtx) {
        return ESP_OK;
    }
    s_mtx = xSemaphoreCreateMutex();
    s_apply_sem = xSemaphoreCreateBinary();
    if (!s_mtx || !s_apply_sem) {
        return ESP_ERR_NO_MEM;
    }
    esp_err_t ev = esp_event_handler_register(IP_EVENT, IP_EVENT_ETH_GOT_IP, on_got_ip, NULL);
    if (ev != ESP_OK) {
        ESP_LOGW(TAG, "could not watch for GOT_IP: %s", esp_err_to_name(ev));
    }
    return kvm_setting_bool("wg_enable") ? start_task() : ESP_OK;
}

/* Resolve "host" (a name or a literal address) to an IPv4 ip_addr_t. */
static bool resolve_ipv4(const char *host, ip_addr_t *out)
{
    struct addrinfo hints = {.ai_family = AF_INET, .ai_socktype = SOCK_DGRAM};
    struct addrinfo *res = NULL;
    if (lwip_getaddrinfo(host, NULL, &hints, &res) != 0 || !res) {
        return false;
    }
    struct sockaddr_in *sa = (struct sockaddr_in *)res->ai_addr;
    ip_addr_set_ip4_u32(out, sa->sin_addr.s_addr);
    lwip_freeaddrinfo(res);
    return true;
}

/*
 * Runs only on the worker task. Blocking wireguard_lwip calls hold the core lock;
 * s_mtx is taken only for brief state updates so kvm_wg_status never blocks behind
 * a bring-up.
 */
static void wg_reconcile(void)
{
    if (!kvm_setting_bool("wg_enable")) {
        stop_tunnel();
        kvm_awg_clear(&s_awg);
        s_awg_on = false;
        xSemaphoreTake(s_mtx, portMAX_DELAY);
        s_pubkey[0] = '\0';
        s_error[0] = '\0';
        xSemaphoreGive(s_mtx);
        kvm_cap_report(KVM_CAP_WG, true, NULL);
        return;
    }

    const char *addr = kvm_setting_str("wg_address");
    const char *peer = kvm_setting_str("wg_peer_key");
    const char *endp = kvm_setting_str("wg_endpoint");
    if (!addr[0] || !peer[0] || !endp[0]) {
        stop_tunnel();
        /* Enabled but not fully configured: a state, not a lost capability. Keep
         * the cap AVAILABLE so the console leaves the wg_* fields editable - gating
         * them on this cap would disable the very inputs needed to finish the
         * config. "Not connected" is reported through kvm_wg_status, not here. */
        kvm_cap_report(KVM_CAP_WG, true, NULL);
        set_error(NULL);
        return;
    }

    /* Private key: generate and store one on first use. */
    const char *priv = kvm_setting_str("wg_private_key");
    if (!priv[0]) {
        char gen[48];
        if (gen_private_key(gen, sizeof(gen)) &&
            kvm_setting_set_str("wg_private_key", gen) == ESP_OK) {
            ESP_LOGI(TAG, "generated a WireGuard private key");
            priv = kvm_setting_str("wg_private_key");
        } else {
            ESP_LOGE(TAG, "could not generate a WireGuard private key");
            set_error("Could not make a private key");
            kvm_cap_report(KVM_CAP_WG, true, NULL);
            return;
        }
    }

    char pub[48];
    xSemaphoreTake(s_mtx, portMAX_DELAY);
    if (derive_public_key(priv, pub, sizeof(pub))) {
        snprintf(s_pubkey, sizeof(s_pubkey), "%s", pub);
    } else {
        /* Do not leave a stale key reported: it would no longer match the private
         * key and the operator would register the wrong peer on the hub. */
        ESP_LOGW(TAG, "could not derive the WireGuard public key");
        s_pubkey[0] = '\0';
    }
    xSemaphoreGive(s_mtx);

    /* Wait for the link before resolving the endpoint. At cold boot DHCP/DNS is
     * not ready, so a DNS-name endpoint would fail to resolve once and, with the
     * worker then idle, never retry. on_got_ip() nudges us when the IP lands, and
     * wg_task also retries periodically. The public key is derived above first, so
     * it is available to copy onto the hub even before the link is up. */
    if (!net_is_up()) {
        kvm_cap_report(KVM_CAP_WG, true, NULL);
        return;
    }

    /* Endpoint "host:port"; the port defaults to the standard WireGuard port
     * when the endpoint omits it. */
    char host[64];
    int port = WG_LISTEN_PORT;
    snprintf(host, sizeof(host), "%s", endp);
    char *colon = strrchr(host, ':');
    if (colon) {
        *colon = '\0';
        const int p = atoi(colon + 1);
        if (p > 0 && p <= 65535) {
            port = p;
        }
    }
    ip_addr_t endpoint_ip;
    if (!resolve_ipv4(host, &endpoint_ip)) {
        /* Runtime/config errors below keep the cap AVAILABLE (fields stay editable
         * so a wrong value can be corrected); they log and show as "not connected". */
        ESP_LOGW(TAG, "WireGuard endpoint '%s' could not be resolved", host);
        set_error("The peer endpoint could not be resolved");
        kvm_cap_report(KVM_CAP_WG, true, NULL);
        return;
    }

    /* Tunnel address, and the subnet that routes through WireGuard: the prefix
     * the address carries (10.9.0.2/24), else a /24 - enough to reach the hub
     * and other spokes while leaving the LAN (and the console) on the default
     * route. A /32, as a .conf gives a client, is taken as that /24 too: alone
     * it would route nothing through the tunnel, not even the hub. */
    char addr_ip[40];
    snprintf(addr_ip, sizeof(addr_ip), "%s", addr);
    int prefix = 24;
    char *slash = strchr(addr_ip, '/');
    if (slash) {
        *slash = '\0';
        const int p = atoi(slash + 1);
        if (p >= 8 && p <= 30) {
            prefix = p;
        }
    }
    ip_addr_t tun_ip;
    if (!ipaddr_aton(addr_ip, &tun_ip) || !IP_IS_V4(&tun_ip)) {
        ESP_LOGW(TAG, "WireGuard tunnel address '%s' is not valid", addr);
        set_error("The tunnel address is not valid");
        kvm_cap_report(KVM_CAP_WG, true, NULL);
        return;
    }

    /* The preshared key, if the peer has one. */
    uint8_t psk[32];
    bool have_psk = false;
    const char *psk_b64 = kvm_setting_str("wg_preshared");
    if (psk_b64[0]) {
        size_t n = 0;
        if (mbedtls_base64_decode(psk, sizeof(psk), &n, (const unsigned char *)psk_b64,
                                  strlen(psk_b64)) != 0 ||
            n != sizeof(psk)) {
            ESP_LOGW(TAG, "the WireGuard preshared key is not 32 bytes of base64");
            set_error("The preshared key is not valid");
            mbedtls_platform_zeroize(psk, sizeof(psk));
            kvm_cap_report(KVM_CAP_WG, true, NULL);
            return;
        }
        have_psk = true;
    }

    /* AmneziaWG options. A server that wants them drops every plain packet, so
     * a mistake here is an error to show, not a reason to fall back. As with
     * the other errors above, a tunnel already up keeps its old settings: a
     * typo made from afar does not cut the way back in. */
    kvm_awg_t awg;
    char awg_err[80];
    if (!kvm_awg_parse(&awg, kvm_setting_str("wg_awg"), kvm_setting_str("wg_awg_key"), awg_err,
                       sizeof(awg_err))) {
        ESP_LOGW(TAG, "AmneziaWG options: %s", awg_err);
        char msg[sizeof(s_error)];
        snprintf(msg, sizeof(msg), "AmneziaWG: %s", awg_err);
        set_error(msg);
        memset(psk, 0, sizeof(psk));
        kvm_cap_report(KVM_CAP_WG, true, NULL);
        return;
    }

    stop_tunnel(); /* reconfigure = tear the old one down first */
    kvm_awg_clear(&s_awg);
    s_awg = awg; /* the strings in it move over */
    mbedtls_platform_zeroize(&awg, sizeof(awg));
    s_awg_on = kvm_awg_active(&s_awg);

    snprintf(s_priv, sizeof(s_priv), "%s", priv);
    snprintf(s_addr, sizeof(s_addr), "%s", addr);

    struct netif *netif = calloc(1, sizeof(struct netif));
    if (!netif) {
        ESP_LOGE(TAG, "out of memory bringing up the WireGuard interface");
        memset(psk, 0, sizeof(psk));
        set_error("Out of memory");
        kvm_cap_report(KVM_CAP_WG, true, NULL);
        return;
    }

    struct wireguardif_init_data init = {
        .private_key = s_priv,
        .listen_port = WG_LISTEN_PORT,
        .bind_netif = NULL,
    };
    struct wireguardif_peer wgpeer;
    wireguardif_peer_init(&wgpeer);
    wgpeer.public_key = peer;
    wgpeer.preshared_key = have_psk ? psk : NULL;
    /* Accept any tunnel-side address from the hub; outbound routing is bounded by
     * the netif subnet below, so this stays a split tunnel. */
    ip_addr_set_any(false, &wgpeer.allowed_ip);
    ip_addr_set_any(false, &wgpeer.allowed_mask);
    wgpeer.endpoint_ip = endpoint_ip;
    wgpeer.endport_port = (u16_t)port;
    wgpeer.keep_alive = (u16_t)kvm_setting_int("wg_keepalive");

    /* /24 tunnel subnet, split route (not the default netif). */
    ip4_addr_t ip4, mask, gw;
    ip4_addr_copy(ip4, *ip_2_ip4(&tun_ip));
    ip4_addr_set_u32(&mask, lwip_htonl(0xffffffffu << (32 - prefix)));
    IP4_ADDR(&gw, 0, 0, 0, 0);

    wg_lock();
    /* netif_add runs wireguardif_init on the init data, puts the interface in
     * lwIP's list, so replies to the tunnel subnet are routed through it, and
     * sets the input wireguardif hands each decrypted packet to. */
    if (!netif_add(netif, &ip4, &mask, &gw, &init, wireguardif_init, tcpip_input)) {
        wg_unlock();
        ESP_LOGE(TAG, "the WireGuard interface did not start");
        memset(psk, 0, sizeof(psk));
        set_error("The tunnel did not start");
        free(netif);
        kvm_cap_report(KVM_CAP_WG, true, NULL);
        return;
    }
    err_t err;
    netif_set_up(netif);
    netif_set_link_up(netif);
    if (s_awg_on) {
        wireguardif_set_wire(netif, &s_awg_ops, &s_awg);
    }

    uint8_t idx = WIREGUARDIF_INVALID_INDEX;
    err = wireguardif_add_peer(netif, &wgpeer, &idx);
    if (err == ERR_OK && idx != WIREGUARDIF_INVALID_INDEX) {
        err = wireguardif_connect(netif, idx);
    }
    wg_unlock();
    memset(psk, 0, sizeof(psk)); /* the peer holds its own copy */

    if (err != ERR_OK || idx == WIREGUARDIF_INVALID_INDEX) {
        ESP_LOGE(TAG, "wireguardif peer/connect failed: %d", err);
        set_error("The tunnel did not start");
        stop_tunnel_netif(netif);
        kvm_cap_report(KVM_CAP_WG, true, NULL);
        return;
    }

    xSemaphoreTake(s_mtx, portMAX_DELAY);
    s_netif = netif;
    s_peer_idx = idx;
    s_started = true;
    xSemaphoreGive(s_mtx);

    /* Optional SNTP so the handshake timestamp survives a reboot. Started once. */
    if (kvm_setting_bool("wg_sntp") && !s_sntp_started && !esp_sntp_enabled()) {
        esp_sntp_setoperatingmode(ESP_SNTP_OPMODE_POLL);
        esp_sntp_setservername(0, kvm_setting_str("wg_sntp_srv"));
        esp_sntp_set_time_sync_notification_cb(on_time_synced);
        esp_sntp_init();
        s_sntp_started = true;
    }

    set_error(NULL);
    kvm_cap_report(KVM_CAP_WG, true, NULL);
    ESP_LOGI(TAG, "%s started: %s via %s:%d", s_awg_on ? "AmneziaWG" : "WireGuard", s_addr, host,
             port);
}

/* Remove a half-brought-up netif (add_peer/connect failed after init). */
static void stop_tunnel_netif(struct netif *netif)
{
    wg_lock();
    wireguardif_shutdown(netif);
    netif_set_down(netif);
    netif_remove(netif);
    wireguardif_free(netif);
    wg_unlock();
    free(netif);
}

static void wg_task(void *arg)
{
    (void)arg;
    for (;;) {
        /*
         * While up: wake every second to drive WireGuard's handshake retries and
         * keepalive. While down but enabled: wake every few seconds to retry the
         * bring-up, so a transient failure (network not up yet, endpoint not yet
         * resolvable, a failed connect) recovers on its own instead of waiting for
         * the operator to re-save a setting. While disabled: sleep until nudged.
         */
        const bool want = kvm_setting_bool("wg_enable");
        TickType_t wait;
        if (s_started) {
            wait = pdMS_TO_TICKS(1000);
        } else if (want) {
            wait = pdMS_TO_TICKS(5000);
        } else {
            wait = portMAX_DELAY;
        }
        if (xSemaphoreTake(s_apply_sem, wait) == pdTRUE) {
            wg_reconcile(); /* nudged by a settings change or GOT_IP */
        } else if (!s_started && want) {
            wg_reconcile(); /* periodic retry while it should be up but is not */
        }
        if (s_started && s_netif) {
            wg_lock();
            wireguardif_periodic(s_netif);
            wg_unlock();
        }
    }
}

esp_err_t kvm_wg_apply(void)
{
    if (!s_apply_sem) {
        return ESP_ERR_INVALID_STATE;
    }
    if (!s_task && kvm_setting_bool("wg_enable")) {
        esp_err_t err = start_task();
        if (err != ESP_OK) {
            return err;
        }
    }
    xSemaphoreGive(s_apply_sem);
    return ESP_OK;
}

void kvm_wg_status(kvm_wg_status_t *out)
{
    if (!out) {
        return;
    }
    memset(out, 0, sizeof(*out));
    if (!s_mtx) {
        return;
    }
    if (xSemaphoreTake(s_mtx, pdMS_TO_TICKS(100)) != pdTRUE) {
        snprintf(out->address, sizeof(out->address), "%s", kvm_setting_str("wg_address"));
        return;
    }
    const bool started = s_started;
    out->enabled = started;
    if (started && s_netif && s_peer_idx != WIREGUARDIF_INVALID_INDEX) {
        wg_lock();
        out->up = wireguardif_peer_is_up(s_netif, s_peer_idx, NULL, NULL) == ERR_OK;
        wg_unlock();
    }
    snprintf(out->address, sizeof(out->address), "%s", kvm_setting_str("wg_address"));
    snprintf(out->public_key, sizeof(out->public_key), "%s", s_pubkey);
    snprintf(out->error, sizeof(out->error), "%s", s_error);
    out->awg = started && s_awg_on;
    xSemaphoreGive(s_mtx);
}
