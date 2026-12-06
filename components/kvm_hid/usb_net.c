/*
 * SPDX-FileCopyrightText: 2026 Evgenij Spitsyn and ESP-KVM contributors
 * SPDX-License-Identifier: Apache-2.0
 *
 * TinyUSB's NCM class on one side, an esp_netif on the other.
 *
 * esp_tinyusb has its own glue for this (tinyusb_net.c), but it writes the MAC
 * string into a fixed string index that this device uses for another
 * interface, so the fork leaves it out and this file takes its place.
 *
 * Frames to the target are copied and queued by whichever task holds lwIP's
 * core lock, and handed to TinyUSB in its own task (usbd_defer_func), which is the only task that may
 * touch the class. When the NCM transmit buffers are full they wait in the
 * queue for a short retry; when the queue is full lwIP gets ERR_MEM, which TCP
 * treats as "try again" rather than as a lost segment.
 */
#include "usb_net.h"
#include "usb_net_driver.h"
#include "usb_net_retry.h"

#include "sdkconfig.h"

#if CONFIG_TINYUSB_NET_MODE_ECM_RNDIS
/* TinyUSB's ECM/RNDIS class calls the same tud_network_*_cb, and nothing here
 * speaks it: the firmware would not link. */
#error "ESP-KVM's USB network speaks NCM only: set TinyUSB's network mode to NCM (CONFIG_TINYUSB_NET_MODE_NCM) or none"
#endif

#if CONFIG_KVM_ENABLE_USB_NET

#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "class/net/net_device.h"
#include "device/usbd_pvt.h"
#include "esp_check.h"
#include "esp_event.h"
#include "esp_log.h"
#include "esp_mac.h"
#include "esp_netif.h"
#include "esp_timer.h"
#include "lwip/inet.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "mdns.h"
#include "tusb.h"

#include "ethernet.h"
#include "wifi.h"
#include "kvm_settings.h"

#if !CFG_TUD_NCM
#error "CONFIG_KVM_ENABLE_USB_NET needs CONFIG_TINYUSB_NET_MODE_NCM"
#endif

static const char *TAG = "usb_net";

/* Frames that can wait for a free NCM buffer: a TCP window's worth at the
 * default lwIP settings, so a burst of video does not get turned back. */
#define TX_QUEUE_DEPTH 24
/* Below Ethernet (50), the WiFi station (100) and the station as Ethernet's
 * backup in "auto" (20; esp_netif gives a tie to the newest lease), so the
 * USB link carries the default route only while none of them is up. Above
 * the rescue hotspot (10), which has no gateway. */
#define USB_NET_ROUTE_PRIO 15

typedef struct {
    uint16_t len;
    uint8_t data[];
} frame_t;

typedef struct {
    esp_netif_driver_base_t base;
} driver_t;

static driver_t s_driver;
static esp_netif_t *s_netif;
static QueueHandle_t s_tx;
static atomic_bool s_drain_pending;
static atomic_bool s_up;        /* the interface is connected: both of these */
static atomic_bool s_selected;  /* the target has the data interface on */
static atomic_bool s_suspended; /* the target has the bus suspended: asleep */
static esp_timer_handle_t s_retry_timer;
static uint32_t s_retry_us = USB_NET_RETRY_US; /* the TinyUSB task's */
static esp_timer_handle_t s_link_timer;
static char s_host_mac[13];
static const char *volatile s_dropped = ""; /* usb_net_status_t.dropped */
static bool s_mdns_on;

static void drain(void *arg);

static void schedule_drain(void)
{
    if (!atomic_exchange(&s_drain_pending, true)) {
        usbd_defer_func(drain, NULL, false);
    }
}

static void retry_cb(void *arg)
{
    (void)arg;
    schedule_drain();
}

/* TinyUSB task only: drain() holds a peeked frame without a lock. */
static void flush_tx(void)
{
    frame_t *f;
    while (xQueueReceive(s_tx, &f, 0) == pdTRUE) {
        free(f);
    }
}

static bool start_retry(uint32_t us)
{
    return esp_timer_start_once(s_retry_timer, us) == ESP_OK;
}

/* TinyUSB task. */
static void drain(void *arg)
{
    (void)arg;
    atomic_store(&s_drain_pending, false);
    if (!atomic_load(&s_up)) {
        flush_tx();
        return;
    }
    frame_t *f;
    while (xQueuePeek(s_tx, &f, 0) == pdTRUE) {
        if (!tud_network_can_xmit(f->len)) {
            s_retry_us = usb_net_retry(s_retry_us, start_retry);
            return;
        }
        s_retry_us = USB_NET_RETRY_US;
        (void)xQueueReceive(s_tx, &f, 0);
        tud_network_xmit(f, f->len); /* copies through tud_network_xmit_cb */
        free(f);
    }
}

/* Whichever task holds lwIP's core lock (LWIP_TCPIP_CORE_LOCKING). */
static esp_err_t transmit(void *h, void *buffer, size_t len)
{
    (void)h;
    if (!atomic_load(&s_up)) {
        return ESP_OK; /* like a cable with nothing at the other end */
    }
    if (len > CFG_TUD_NET_MTU) {
        return ESP_ERR_INVALID_SIZE;
    }
    frame_t *f = malloc(sizeof(*f) + len);
    if (!f) {
        return ESP_ERR_NO_MEM;
    }
    f->len = (uint16_t)len;
    memcpy(f->data, buffer, len);
    if (xQueueSend(s_tx, &f, 0) != pdTRUE) {
        free(f);
        schedule_drain();
        return ESP_ERR_NO_MEM;
    }
    schedule_drain();
    return ESP_OK;
}

static void free_rx_buffer(void *h, void *buffer)
{
    (void)h;
    free(buffer);
}

uint16_t tud_network_xmit_cb(uint8_t *dst, void *ref, uint16_t arg)
{
    const frame_t *f = ref;
    (void)arg;
    memcpy(dst, f->data, f->len);
    return f->len;
}

/* TinyUSB task. The datagram lives in an NCM buffer that is reused as soon as
 * this returns, so lwIP gets a copy; a frame that finds no memory is dropped,
 * as the Ethernet driver drops one. */
bool tud_network_recv_cb(const uint8_t *src, uint16_t size)
{
    if (s_netif && size) {
        void *copy = malloc(size);
        if (copy) {
            memcpy(copy, src, size);
            (void)esp_netif_receive(s_netif, copy, size, NULL); /* frees it on failure */
        }
    }
    tud_network_recv_renew();
    return true;
}

/* Only ECM and RNDIS call it; defined so neither driver mode leaves it out. */
void tud_network_init_cb(void)
{
}

static esp_err_t post_attach(esp_netif_t *netif, void *args)
{
    driver_t *d = args;
    d->base.netif = netif;
    const esp_netif_driver_ifconfig_t ifconfig = {
        .handle = d,
        .transmit = transmit,
        .driver_free_rx_buffer = free_rx_buffer,
    };
    return esp_netif_set_driver_config(netif, &ifconfig);
}

/*
 * Out of the USB task: bringing the interface up waits on lwIP's thread, and
 * whichever task holds lwIP's core lock (transmit runs there) can be waiting to
 * post to the USB task (schedule_drain).
 */
static void link_cb(void *arg)
{
    (void)arg;
    static bool applied;
    const bool up = atomic_load(&s_up);
    if (up == applied) {
        return;
    }
    applied = up;
    if (up) {
        ESP_LOGI(TAG, "link up; asking the target for an address");
        /* A dropped lease stopped the client (on_got_ip), and a stopped client
         * survives link down: esp_netif would take the zero address for a
         * static one and never ask again. Start it here instead. */
        esp_netif_dhcp_status_t st = ESP_NETIF_DHCP_INIT;
        (void)esp_netif_dhcpc_get_status(s_netif, &st);
        esp_netif_action_connected(s_netif, NULL, 0, NULL);
        if (st == ESP_NETIF_DHCP_STOPPED) {
            const esp_err_t err = esp_netif_dhcpc_start(s_netif);
            if (err != ESP_OK && err != ESP_ERR_ESP_NETIF_DHCP_ALREADY_STARTED) {
                ESP_LOGW(TAG, "DHCP on the USB link: %s", esp_err_to_name(err));
            }
        }
    } else {
        ESP_LOGI(TAG, "link down");
        esp_netif_action_disconnected(s_netif, NULL, 0, NULL);
        schedule_drain(); /* which drops what is left */
    }
}

static void link_update(void)
{
    const bool up = atomic_load(&s_selected) && !atomic_load(&s_suspended);
    if (!s_netif || atomic_exchange(&s_up, up) == up) {
        return;
    }
    (void)esp_timer_stop(s_link_timer);
    (void)esp_timer_start_once(s_link_timer, 0);
}

void usb_net_link(bool on)
{
    atomic_store(&s_selected, on);
    link_update();
}

/*
 * A sleeping target keeps its data interface selected and stops forwarding,
 * with no detach, reset or request to say so; only the bus going quiet does.
 * Without this a device with its own power would keep its default route over
 * a link that carries nothing until the target woke.
 */
void usb_net_suspend(bool suspended)
{
    atomic_store(&s_suspended, suspended);
    link_update();
}

/*
 * TinyUSB's NCM class, with the link following its data interface. The target
 * turns traffic on by selecting the data interface's second alternate setting
 * and off by going back to the first (CDC NCM 5.3), without a bus event, and
 * TinyUSB tells nobody; so this driver sits in front of the class, passes
 * everything through and watches that request. TinyUSB asks app drivers first,
 * and netd_open claims whatever it is offered, so open checks the class.
 */
static void ncm_init(void)
{
    /* The built-in entry for the class initialises it. */
}

static bool ncm_deinit(void)
{
    return true;
}

static void ncm_reset(uint8_t rhport)
{
    (void)rhport;
    usb_net_link(false);
    usb_net_suspend(false); /* a reset is bus activity: the target is awake */
}

static uint16_t ncm_open(uint8_t rhport, const tusb_desc_interface_t *itf, uint16_t max_len)
{
    if (itf->bInterfaceClass != TUSB_CLASS_CDC ||
        itf->bInterfaceSubClass != CDC_COMM_SUBCLASS_NETWORK_CONTROL_MODEL) {
        return 0;
    }
    return netd_open(rhport, itf, max_len);
}

static bool ncm_control(uint8_t rhport, uint8_t stage, const tusb_control_request_t *req)
{
    const bool ok = netd_control_xfer_cb(rhport, stage, req);
    if (ok && stage == CONTROL_STAGE_SETUP &&
        req->bmRequestType_bit.type == TUSB_REQ_TYPE_STANDARD &&
        req->bmRequestType_bit.recipient == TUSB_REQ_RCPT_INTERFACE &&
        req->bRequest == TUSB_REQ_SET_INTERFACE) {
        usb_net_link(req->wValue == 1);
    }
    return ok;
}

const usbd_class_driver_t usb_net_driver = {
    .name = "NCM",
    .init = ncm_init,
    .deinit = ncm_deinit,
    .reset = ncm_reset,
    .open = ncm_open,
    .control_xfer_cb = ncm_control,
    .xfer_cb = netd_xfer_cb,
    .xfer_isr = NULL,
    .sof = NULL,
};

/* The subnet @p ip / @p mask (network order) and the range @p net / @p bits
 * share an address: the wider of the two masks decides. */
static bool subnet_hits(uint32_t ip, uint32_t mask, uint32_t net, int bits)
{
    const uint32_t m = ntohl(mask) & (0xFFFFFFFFu << (32 - bits));
    return (ntohl(ip) & m) == (net & m);
}

/* The whole subnet @p ip / @p mask lies inside @p net / @p bits. */
static bool subnet_inside(uint32_t ip, uint32_t mask, uint32_t net, int bits)
{
    const uint32_t r = 0xFFFFFFFFu << (32 - bits);
    return (ntohl(mask) & r) == r && (ntohl(ip) & r) == net;
}

/* esp_netif_find_if: another interface whose subnet overlaps the lease in
 * @p ctx (an esp_netif_ip_info_t). */
static bool overlaps(esp_netif_t *netif, void *ctx)
{
    const esp_netif_ip_info_t *lease = ctx;
    esp_netif_ip_info_t info;
    /* Only a link that is up: a static address on an Ethernet port with no
     * cable in routes nothing. If it comes up later, on_got_ip lets go. */
    if (netif == s_netif || !esp_netif_is_netif_up(netif) ||
        esp_netif_get_ip_info(netif, &info) != ESP_OK || !info.ip.addr) {
        return false;
    }
    /* The wider of the two masks decides: either subnet holding the other. */
    const uint32_t mask = info.netmask.addr & lease->netmask.addr;
    return (info.ip.addr & mask) == (lease->ip.addr & mask);
}

static void on_got_ip(void *arg, esp_event_base_t base, int32_t id, void *data)
{
    (void)arg;
    (void)base;
    (void)id;
    const ip_event_got_ip_t *e = data;
    if (e->esp_netif != s_netif) {
        /* Ethernet or Wi-Fi got an address after the cable did: if it is the
         * cable's subnet, the cable lets go of its address (see below). */
        esp_netif_ip_info_t mine;
        if (s_netif && esp_netif_get_ip_info(s_netif, &mine) == ESP_OK && mine.ip.addr) {
            const uint32_t mask = mine.netmask.addr & e->ip_info.netmask.addr;
            if ((mine.ip.addr & mask) == (e->ip_info.ip.addr & mask)) {
                ESP_LOGW(TAG, "let go of " IPSTR ": Ethernet or Wi-Fi is now on the same subnet",
                         IP2STR(&mine.ip));
                s_dropped = "subnet";
                (void)esp_netif_dhcpc_stop(s_netif);
                const esp_netif_ip_info_t none = {0};
                (void)esp_netif_set_ip_info(s_netif, &none);
            }
        }
        return;
    }
    /* The target runs the DHCP server here, so it picks this address. Never
     * one the device gives a meaning: the tailnet's 100.64.0.0/10, or the
     * hotspot's 192.168.4.0/24, where the device is 192.168.4.1; and never one
     * in a subnet Ethernet or Wi-Fi is on already. Dropped, the
     * link stays up with no address, and the target's next offer is checked
     * the same way when the link comes up again. */
    /* By the whole subnet, not just the address: lwIP sends to the first
     * link whose subnet holds the destination, ahead of any default route, so
     * a lease of 1.0.0.2/1 would pull half the internet down the cable. Only
     * a private range will do. */
    const uint32_t ip = e->ip_info.ip.addr;
    const uint32_t mask = e->ip_info.netmask.addr;
    const char *why = NULL;
    if (!subnet_inside(ip, mask, 0x0A000000u, 8) && !subnet_inside(ip, mask, 0xAC100000u, 12) &&
        !subnet_inside(ip, mask, 0xC0A80000u, 16)) {
        why = "its subnet is not inside 10/8, 172.16/12 or 192.168/16";
        s_dropped = "range";
    } else if (subnet_hits(ip, mask, 0x64400000u, 10)) {
        why = "it is in the tailnet's range";
        s_dropped = "range";
    } else if (subnet_hits(ip, mask, 0xC0A80400u, 24)) {
        why = "it is in the hotspot's range";
        s_dropped = "range";
    } else if (esp_netif_find_if(overlaps, (void *)&e->ip_info)) {
        /* The same subnet on Ethernet or Wi-Fi as well: the routes would send
         * that network's traffic down the cable, or the cable's onto it. */
        why = "Ethernet or Wi-Fi is on the same subnet; give the target's sharing another range";
        s_dropped = "subnet";
    }
    if (why) {
        ESP_LOGW(TAG, "ignored the address " IPSTR " from the target: %s", IP2STR(&e->ip_info.ip),
                 why);
        (void)esp_netif_dhcpc_stop(s_netif);
        const esp_netif_ip_info_t none = {0};
        (void)esp_netif_set_ip_info(s_netif, &none);
        return;
    }
    s_dropped = "";
    const char *hostname = kvm_setting_str("net_hostname");
    if (!hostname || !hostname[0]) {
        hostname = CONFIG_KVM_MDNS_HOSTNAME;
    }
    /* The scheme the console is served on, decided as the web server does at
     * start (http_server.c): plain on a Wi-Fi hotspot, the setup one included. */
    const bool plain = !kvm_setting_bool("sec_https") ||
                       kvm_setting_int("net_mode") == KVM_NET_WIFI_AP || kvm_wifi_setup_ap_active();
    const char *scheme = plain ? "http" : "https";
    ESP_LOGI(TAG, "Got IP over USB: " IPSTR ". Open %s://" IPSTR "/ from the target",
             IP2STR(&e->ip_info.ip), scheme, IP2STR(&e->ip_info.ip));
    /* The target sees the device under its .local name too: mDNS only answers
     * on the interfaces it was told about, and this one is not predefined. */
    kvm_net_advertise(hostname);
    /* The certificate names this address from the next restart, as it does
     * Ethernet's, so https:// to it is trusted like the .local name. */
    char text[16];
    snprintf(text, sizeof(text), IPSTR, IP2STR(&e->ip_info.ip));
    kvm_net_record_ip4(text, KVM_IP4_USB);
    if (!s_mdns_on) {
        /* This file registers the interface once, so ESP_ERR_INVALID_STATE
         * means mDNS is not running yet: the next lease tries again, as
         * kvm_net_advertise does with mDNS itself. */
        const esp_err_t err = mdns_register_netif(s_netif);
        s_mdns_on = err == ESP_OK;
        if (!s_mdns_on) {
            ESP_LOGW(TAG, "mDNS on the USB link: %s", esp_err_to_name(err));
        }
    }
    if (s_mdns_on) {
        (void)mdns_netif_action(s_netif, MDNS_EVENT_ENABLE_IP4 | MDNS_EVENT_ANNOUNCE_IP4);
    }
}

const char *usb_net_host_mac(void)
{
    return s_host_mac;
}

void usb_net_status(usb_net_status_t *out)
{
    *out = (usb_net_status_t){.dropped = ""};
    if (!s_netif) {
        return;
    }
    out->dropped = s_dropped;
    out->present = true;
    out->up = atomic_load(&s_up);
    out->active = esp_netif_get_default_netif() == s_netif;
    esp_netif_ip_info_t ip;
    if (out->up && esp_netif_get_ip_info(s_netif, &ip) == ESP_OK && ip.ip.addr) {
        snprintf(out->ip4, sizeof(out->ip4), IPSTR, IP2STR(&ip.ip));
    }
}

esp_err_t usb_net_init(void)
{
    if (s_netif) {
        return ESP_OK;
    }
    esp_err_t err = esp_netif_init();
    if (err != ESP_OK && err != ESP_ERR_INVALID_STATE) {
        return err;
    }
    err = esp_event_loop_create_default();
    if (err != ESP_OK && err != ESP_ERR_INVALID_STATE) {
        return err;
    }

    /* Two locally administered addresses from the chip's own, one per end:
     * the target's interface takes the one in the descriptor's MAC string,
     * so they must differ, and they must stay the same across restarts or
     * the target's DHCP server hands out a new address every boot. */
    uint8_t base_mac[6], mac[6];
    ESP_RETURN_ON_ERROR(esp_efuse_mac_get_default(base_mac), TAG, "mac");
    ESP_RETURN_ON_ERROR(esp_derive_local_mac(mac, base_mac), TAG, "local mac");
    snprintf(s_host_mac, sizeof(s_host_mac), "%02X%02X%02X%02X%02X%02X", mac[0], mac[1], mac[2],
             mac[3], mac[4], mac[5] ^ 0x01);

    /* Nothing is kept unless every step works: s_netif is what says the
     * function is present (usb_net_status), and a later call starts over. */
    esp_err_t ret = ESP_OK;
    esp_netif_t *netif = NULL;
    bool handler = false;
    s_tx = xQueueCreate(TX_QUEUE_DEPTH, sizeof(frame_t *));
    ESP_GOTO_ON_FALSE(s_tx, ESP_ERR_NO_MEM, fail, TAG, "queue");
    const esp_timer_create_args_t retry_args = {.callback = retry_cb, .name = "usbnet_tx"};
    ESP_GOTO_ON_ERROR(esp_timer_create(&retry_args, &s_retry_timer), fail, TAG, "timer");
    const esp_timer_create_args_t link_args = {.callback = link_cb, .name = "usbnet_link"};
    ESP_GOTO_ON_ERROR(esp_timer_create(&link_args, &s_link_timer), fail, TAG, "timer");

    esp_netif_inherent_config_t base = ESP_NETIF_INHERENT_DEFAULT_ETH();
    base.if_key = "USB_NCM";
    base.if_desc = "usb";
    base.route_prio = USB_NET_ROUTE_PRIO;
    const esp_netif_config_t cfg = {
        .base = &base,
        .stack = ESP_NETIF_NETSTACK_DEFAULT_ETH,
    };
    netif = esp_netif_new(&cfg);
    ESP_GOTO_ON_FALSE(netif, ESP_FAIL, fail, TAG, "netif");
    const char *hostname = kvm_setting_str("net_hostname");
    (void)esp_netif_set_hostname(netif, hostname && hostname[0] ? hostname : CONFIG_KVM_MDNS_HOSTNAME);
    s_driver.base.post_attach = post_attach;
    ESP_GOTO_ON_ERROR(esp_netif_attach(netif, &s_driver), fail, TAG, "attach");
    /* Only this reaches lwIP's own copy, the source address of every frame
     * and the DHCP client id; the inherent config's mac field does not. */
    ESP_GOTO_ON_ERROR(esp_netif_set_mac(netif, mac), fail, TAG, "set mac");
    /* The interface is Ethernet over USB, so it reports its lease as Ethernet
     * does: WireGuard and Tailscale wait for that event to start. */
    ESP_GOTO_ON_ERROR(esp_event_handler_register(IP_EVENT, IP_EVENT_ETH_GOT_IP, on_got_ip, NULL),
                      fail, TAG, "ip ev");
    handler = true;
    /* The Wi-Fi station's lease too, for the subnet check in on_got_ip. */
    ESP_GOTO_ON_ERROR(esp_event_handler_register(IP_EVENT, IP_EVENT_STA_GOT_IP, on_got_ip, NULL),
                      fail, TAG, "ip ev");
    s_netif = netif;
    esp_netif_action_start(s_netif, NULL, 0, NULL);
    ESP_LOGI(TAG, "network over USB: this end %02X:%02X:%02X:%02X:%02X:%02X", mac[0], mac[1],
             mac[2], mac[3], mac[4], mac[5]);
    return ESP_OK;

fail:
    if (handler) {
        (void)esp_event_handler_unregister(IP_EVENT, IP_EVENT_ETH_GOT_IP, on_got_ip);
        (void)esp_event_handler_unregister(IP_EVENT, IP_EVENT_STA_GOT_IP, on_got_ip);
    }
    if (netif) {
        esp_netif_destroy(netif);
    }
    if (s_link_timer) {
        (void)esp_timer_delete(s_link_timer);
        s_link_timer = NULL;
    }
    if (s_retry_timer) {
        (void)esp_timer_delete(s_retry_timer);
        s_retry_timer = NULL;
    }
    if (s_tx) {
        vQueueDelete(s_tx);
        s_tx = NULL;
    }
    return ret;
}

#else /* !CONFIG_KVM_ENABLE_USB_NET */

#if CONFIG_TINYUSB_NET_MODE_NCM
/* TinyUSB's NCM class calls back into this file, so without it the firmware
 * does not link; the class's buffers are only worth their RAM with it. */
#error "CONFIG_KVM_ENABLE_USB_NET is off: set TinyUSB's network mode to none too (CONFIG_TINYUSB_NET_MODE_NONE), which also frees its buffers' internal RAM"
#endif

esp_err_t usb_net_init(void)
{
    return ESP_ERR_NOT_SUPPORTED;
}

const char *usb_net_host_mac(void)
{
    return "";
}

void usb_net_link(bool on)
{
    (void)on;
}

void usb_net_suspend(bool suspended)
{
    (void)suspended;
}

void usb_net_status(usb_net_status_t *out)
{
    *out = (usb_net_status_t){.dropped = ""};
}

#endif
