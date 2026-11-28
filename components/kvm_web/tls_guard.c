/*
 * SPDX-FileCopyrightText: 2026 Evgenij Spitsyn and ESP-KVM contributors
 * SPDX-License-Identifier: Apache-2.0
 *
 * A full TLS handshake costs this chip about a third of a second, all of it in
 * the web server task. A client that keeps opening new connections kept a core
 * busy with them, and with video going on the other core the task watchdog
 * reset the device, again and again. So handshake time is metered: once the
 * budget is spent, a new handshake is turned away at its first message, before
 * any of the expensive work. A resumed session takes milliseconds and barely
 * touches the budget, so the console's own connections are not affected.
 */
#include "web_priv.h"

#include "esp_log.h"
#include "esp_timer.h"
#include "kvm_acme.h"

static const char *TAG = "tls";

#define BUDGET_US_PER_S 300000 /* 30% of a core, about one full handshake a second */
#define BURST_US 3000000       /* about ten full handshakes in a row */
#define RESUME_US 1000000      /* once turning away, wait for this much */
#define MAX_CHARGE_US 1000000  /* a client that stalls mid-handshake */
#define QUIET_US 10000000      /* no refusals this long ends the episode in the log */

/* Only the web server task runs these, one handshake at a time. */
static int64_t s_credit_us = BURST_US;
static int64_t s_refill_at;
static int64_t s_start_us;
static int64_t s_refused_at;
static uint32_t s_refused;
static bool s_refusing;

/* Each refused handshake is four error lines from these; the count says it all. */
static const char *const s_quiet_tags[] = {"esp-tls-mbedtls", "esp_https_server", "httpd"};
static esp_log_level_t s_saved[sizeof(s_quiet_tags) / sizeof(s_quiet_tags[0])];

static void quiet(bool on)
{
    for (size_t i = 0; i < sizeof(s_quiet_tags) / sizeof(s_quiet_tags[0]); i++) {
        if (on) {
            s_saved[i] = esp_log_level_get(s_quiet_tags[i]);
        }
        esp_log_level_set(s_quiet_tags[i], on ? ESP_LOG_NONE : s_saved[i]);
    }
}

static void refill(int64_t now)
{
    if (s_refill_at) {
        s_credit_us += (now - s_refill_at) * BUDGET_US_PER_S / 1000000;
        if (s_credit_us > BURST_US) {
            s_credit_us = BURST_US;
        }
    }
    s_refill_at = now;
}

int web_tls_hello_cb(mbedtls_ssl_context *ssl)
{
    const int64_t now = esp_timer_get_time();
    refill(now);
    if (s_credit_us <= 0 || (s_refusing && s_credit_us < RESUME_US)) {
        if (s_refused++ == 0) {
            ESP_LOGW(TAG, "too many new connections, turning some away");
            quiet(true);
        }
        s_refusing = true;
        s_refused_at = now;
        return MBEDTLS_ERR_SSL_HANDSHAKE_FAILURE;
    }
    s_refusing = false;
    if (s_refused && now - s_refused_at > QUIET_US) {
        quiet(false);
        ESP_LOGW(TAG, "new connections back to normal (%lu turned away)", (unsigned long)s_refused);
        s_refused = 0;
    }
    s_start_us = now;
    return kvm_acme_sni_cb(ssl);
}

void web_tls_session_cb(esp_https_server_user_cb_arg_t *arg)
{
    if (!s_start_us || (arg->user_cb_state != HTTPD_SSL_USER_CB_SESS_CREATE &&
                        arg->user_cb_state != HTTPD_SSL_USER_CB_SESS_ERROR)) {
        return;
    }
    int64_t spent = esp_timer_get_time() - s_start_us;
    s_start_us = 0;
    s_credit_us -= spent < MAX_CHARGE_US ? spent : MAX_CHARGE_US;
}
