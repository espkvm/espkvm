/*
 * SPDX-FileCopyrightText: 2026 Evgenij Spitsyn and ESP-KVM contributors
 * SPDX-License-Identifier: Apache-2.0
 *
 * Fetching a published release and writing it to the spare slot.
 *
 * The shape is deliberately the same as the upload path in http_server.c - open
 * the slot, stream into it, verify, arm the boot partition, restart - so the two
 * fail the same way and the rollback protection that already exists covers this
 * as well: the image boots as pending, and confirms itself once the web server
 * is up. An image that cannot get that far is reverted by the bootloader with
 * nothing for the operator to do.
 */
#include "cJSON.h"
#include "fw_install.h"
#include "fw_sig.h"
#include "fw_version.h"

#include "esp_app_desc.h"
#include "esp_crt_bundle.h"
#include "esp_heap_caps.h"
#include "esp_http_client.h"
#include "esp_tls_errors.h"
#include "esp_transport.h"
#include "esp_log.h"
#include "esp_ota_ops.h"
#include "kvm_ota_trial.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "kvm_board_header.h"
#include "kvm_display.h"
#include "kvm_install_via.h"
#include "kvm_notify.h"
#include "kvm_settings.h"
#include "web_priv.h"

#include <ctype.h>
#include <stdio.h>
#include <string.h>

#include "mbedtls/ssl.h"
#include "psa/crypto.h"

static const char *TAG = "fw_install";

/* Where the images live. Not a setting: this points the device at somewhere to
 * download and run code from, so it is a compile-time constant and the only
 * thing the operator supplies is which published tag to take. */
#define RELEASE_FILE_FMT "https://github.com/espkvm/espkvm/releases/download/%s/%s"

/* Long enough for the URL above with the longest tag and board id. */
#define URL_MAX 256
#define CHUNK 2048
#define TASK_STACK 8192
#define TASK_PRIO 5
/* How long to wait on a socket that has gone quiet before giving up. The image
 * is ~1.8 MB and GitHub is not always brisk about starting one. */
#define HTTP_TIMEOUT_MS 20000
/* github.com -> the storage host is one hop; a couple spare costs nothing. */
#define MAX_REDIRECTS 5
/* Header buffers, both ways - see the note in the client config below. */
#define HTTP_BUF 2048
/* Silences in a row before the download is called dead, each HTTP_TIMEOUT_MS
 * long. Generous on purpose: the far end is a CDN, not the LAN. */
#define MAX_STALLS 3

static portMUX_TYPE s_lock = portMUX_INITIALIZER_UNLOCKED;
static fw_install_status_t s_status;
static char s_version[FW_INSTALL_VERSION_MAX];
static const char *s_title = "UPDATE"; /* on the display: "ROLLBACK" to an older one */
static uint32_t s_trial_s; /* see kvm_ota_trial.h; 0 = none */
/* The download's SHA-256, when the release is signed. */
static psa_hash_operation_t s_hash;

/*
 * The lock is a spinlock, so what happens under it has to be short - it runs
 * with interrupts off on this core. The string is therefore laid out first and
 * only copied inside; formatting in there would hold interrupts for as long as
 * snprintf takes, on a device that is meanwhile decoding video and serving a
 * web interface.
 */
static void set_state(fw_install_state_t state, int percent, const char *message)
{
    char text[sizeof(s_status.message)];
    const size_t len = message ? strlcpy(text, message, sizeof(text)) + 1 : 0;
    portENTER_CRITICAL(&s_lock);
    s_status.state = state;
    s_status.percent = percent;
    if (len) {
        memcpy(s_status.message, text, len < sizeof(text) ? len : sizeof(text));
    }
    portEXIT_CRITICAL(&s_lock);
}

void fw_install_get_status(fw_install_status_t *out)
{
    if (!out) {
        return;
    }
    portENTER_CRITICAL(&s_lock);
    *out = s_status;
    portEXIT_CRITICAL(&s_lock);
}

bool fw_install_busy(void)
{
    portENTER_CRITICAL(&s_lock);
    const bool busy = s_status.state == FW_INSTALL_RUNNING;
    portEXIT_CRITICAL(&s_lock);
    return busy;
}

/*
 * A tag, and nothing else.
 *
 * This string is pasted into a URL that the device then downloads and boots, so
 * the check is a whitelist rather than a search for bad characters: "v." then
 * digits, dots and dashes. No slashes, no dots doubled up - nothing that can
 * climb out of the release path or reach a different host.
 */
static bool version_ok(const char *v)
{
    if (!v || strncmp(v, "v.", 2) != 0) {
        return false;
    }
    const size_t n = strlen(v);
    if (n < 4 || n >= FW_INSTALL_VERSION_MAX) {
        return false;
    }
    if (!isdigit((unsigned char)v[2])) {
        return false;
    }
    for (size_t i = 2; i < n; i++) {
        const char c = v[i];
        const bool allowed = isdigit((unsigned char)c) || c == '.' || c == '-' ||
                             (c >= 'a' && c <= 'z');
        if (!allowed) {
            return false;
        }
        if (c == '.' && v[i - 1] == '.') {
            return false;
        }
    }
    return true;
}

/* The install's ChaCha20 transport; freed after the client that used it. */
static esp_transport_handle_t s_tls;

static void drop_tls(void)
{
    if (s_tls) {
        esp_transport_destroy(s_tls);
        s_tls = NULL;
    }
}

/*
 * The flash work runs in its own small task with an internal stack, and the
 * install task, which reads the download, runs from PSRAM. One task could not
 * do both: a flash write turns the cache off, so its stack must be internal,
 * but left to the default allocator an internal stack can land in the chip's
 * slow LP RAM, where the TLS decrypt (state on the stack) ran six times slower.
 * The upload does the same split (storage_api.c).
 */
#define FLASH_STACK 4096

typedef struct {
    esp_err_t (*fn)(void *arg);
    void *arg;
    esp_err_t ret;
} flash_job_t;

static QueueHandle_t s_flash_q;
static SemaphoreHandle_t s_flash_done;

static void flash_task(void *arg)
{
    (void)arg;
    flash_job_t *job;
    while (xQueueReceive(s_flash_q, &job, portMAX_DELAY) == pdTRUE && job) {
        job->ret = job->fn(job->arg);
        xSemaphoreGive(s_flash_done);
    }
    xSemaphoreGive(s_flash_done);
    vTaskDelete(NULL);
}

static bool flash_start(void)
{
    if (!s_flash_q) {
        s_flash_q = xQueueCreate(1, sizeof(flash_job_t *));
        s_flash_done = xSemaphoreCreateBinary();
    }
    return s_flash_q && s_flash_done &&
           xTaskCreate(flash_task, "fw_flash", FLASH_STACK, NULL, TASK_PRIO, NULL) == pdPASS;
}

static esp_err_t flash_run(esp_err_t (*fn)(void *), void *arg)
{
    flash_job_t job = {.fn = fn, .arg = arg};
    flash_job_t *p = &job;
    xQueueSend(s_flash_q, &p, portMAX_DELAY);
    xSemaphoreTake(s_flash_done, portMAX_DELAY);
    return job.ret;
}

static void flash_stop(void)
{
    flash_job_t *none = NULL;
    xQueueSend(s_flash_q, &none, portMAX_DELAY);
    xSemaphoreTake(s_flash_done, portMAX_DELAY);
}

typedef struct {
    const esp_partition_t *part;
    size_t size;
    esp_ota_handle_t *handle;
} ota_begin_args_t;

static esp_err_t do_ota_begin(void *a)
{
    ota_begin_args_t *b = a;
    return esp_ota_begin(b->part, b->size, b->handle);
}

typedef struct {
    esp_ota_handle_t handle;
    const void *data;
    size_t len;
} ota_write_args_t;

static esp_err_t do_ota_write(void *a)
{
    ota_write_args_t *w = a;
    return esp_ota_write(w->handle, w->data, w->len);
}

static esp_err_t do_ota_end(void *a)
{
    return esp_ota_end(*(esp_ota_handle_t *)a);
}

static esp_err_t do_ota_abort(void *a)
{
    return esp_ota_abort(*(esp_ota_handle_t *)a);
}

static esp_err_t do_arm_and_boot(void *a)
{
    const esp_partition_t *target = a;
    if (kvm_ota_trial_arm(target, s_trial_s) != ESP_OK) {
        return ESP_ERR_INVALID_STATE; /* reported as "could not store the trial" */
    }
    esp_app_desc_t d;
    if (esp_ota_get_partition_description(target, &d) == ESP_OK) {
        kvm_install_via_mark("url", d.version);
    }
    return esp_ota_set_boot_partition(target);
}

static esp_err_t do_restart(void *a)
{
    (void)a;
    esp_restart();
    return ESP_OK;
}

/* The install task was made in PSRAM, or, without room there, the usual way. */
static bool s_task_with_caps;

static void install_task_end(void)
{
    flash_stop();
    if (s_task_with_caps) {
        vTaskDeleteWithCaps(NULL);
    } else {
        vTaskDelete(NULL);
    }
}

/* The TLS session could not get its memory (MBEDTLS_ERR_SSL_ALLOC_FAILED, the
 * PSA "insufficient memory" code). Internal RAM runs short for a moment on a
 * busy device, and mem_guard.c then closes idle connections, so a little later
 * the same connection opens. It is not a refusal of the cipher. */
#define TLS_MEM_RETRIES 3
#define TLS_MEM_WAIT_MS 3000

static bool tls_out_of_memory(void)
{
    if (!s_tls) {
        return false;
    }
    const esp_tls_error_handle_t e = esp_transport_get_error_handle(s_tls);
    /* esp-tls keeps the mbedTLS code negated (it stores -ret). */
    return e && e->esp_tls_error_code == -MBEDTLS_ERR_SSL_ALLOC_FAILED;
}

static void fail(esp_http_client_handle_t http, esp_ota_handle_t ota, const char *why)
{
    if (ota) {
        (void)flash_run(do_ota_abort, &ota);
    }
    if (http) {
        esp_http_client_close(http);
        esp_http_client_cleanup(http);
    }
    drop_tls();
    psa_hash_abort(&s_hash);
    ESP_LOGE(TAG, "%s", why);
    kvm_display_notice(s_title, "failed", -1, 10000);
    set_state(FW_INSTALL_FAILED, -1, why);
}

/*
 * Open a release download, following GitHub's redirect to its storage host.
 *
 * On success *http is open on the final answer, with *status and *total (the
 * length, or -1) read from it. Otherwise the reason comes back for fail(), and
 * *http is whatever is left to clean up (or NULL).
 */
static const char *open_release(const char *url, esp_http_client_handle_t *http, int *status,
                                int64_t *total)
{
    esp_http_client_config_t cfg = {
        .url = url,
        .timeout_ms = HTTP_TIMEOUT_MS,
        .crt_bundle_attach = esp_crt_bundle_attach,
        /*
         * Room for the redirect.
         *
         * The client's default header buffer is 512 bytes, and the Location
         * GitHub sends is a signed storage URL several hundred characters long -
         * with CONFIG_ESP_HTTP_CLIENT_STRICT_HEADER_BUFFER on, that is a hard
         * "Out of buffer" rather than a truncation. The transmit side needs the
         * room too: after the redirect, that whole URL goes back out in the
         * request line.
         */
        .buffer_size = HTTP_BUF,
        .buffer_size_tx = HTTP_BUF,
        /* Redirects are followed in the loop below, not here: this setting
         * only reaches esp_http_client_perform(), which this path does not use. */
        .disable_auto_redirect = true,
        .keep_alive_enable = false,
        /* ChaCha20, not the hardware AES (see kvm_web_chacha_transport). */
        .transport = (s_tls = kvm_web_chacha_transport()),
    };
    *http = esp_http_client_init(&cfg);
    if (!*http) {
        return "could not start an HTTPS client";
    }

    /*
     * Follow the redirect by hand.
     *
     * The download URL answers 302 and the bytes live on a storage host, and
     * `disable_auto_redirect` only means anything to esp_http_client_perform().
     * This path opens the connection itself and reads from it, so nothing
     * follows the hop for us - the first attempt at this got a 302 and stopped
     * there. set_redirection() takes the Location and re-points the client;
     * the connection has to be reopened onto the new host.
     */
    int mem_retries = 0;
    for (int hop = 0; hop <= MAX_REDIRECTS; hop++) {
        esp_err_t err = esp_http_client_open(*http, 0);
        if (err != ESP_OK && cfg.transport && tls_out_of_memory() && mem_retries < TLS_MEM_RETRIES) {
            mem_retries++;
            ESP_LOGW(TAG, "TLS out of memory; trying again in %d s (%d/%d)", TLS_MEM_WAIT_MS / 1000,
                     mem_retries, TLS_MEM_RETRIES);
            esp_http_client_close(*http);
            vTaskDelay(pdMS_TO_TICKS(TLS_MEM_WAIT_MS));
            hop--;
            continue;
        }
        if (err != ESP_OK && cfg.transport) {
            /* A host without ChaCha20: start over with the default suites. */
            ESP_LOGI(TAG, "no ChaCha20 there; trying the default cipher suites");
            esp_http_client_cleanup(*http);
            drop_tls();
            cfg.transport = NULL;
            *http = esp_http_client_init(&cfg);
            if (!*http) {
                return "could not start an HTTPS client";
            }
            hop = -1;
            continue;
        }
        if (err != ESP_OK) {
            return "could not reach GitHub - is the device online?";
        }
        *total = esp_http_client_fetch_headers(*http);
        *status = esp_http_client_get_status_code(*http);
        if (*status != 301 && *status != 302 && *status != 303 && *status != 307 &&
            *status != 308) {
            return NULL;
        }
        if (hop == MAX_REDIRECTS) {
            return "the download redirected too many times";
        }
        esp_http_client_set_redirection(*http);
        esp_http_client_close(*http);
    }
    return "the download redirected too many times";
}

static void close_release(esp_http_client_handle_t http)
{
    if (http) {
        esp_http_client_close(http);
        esp_http_client_cleanup(http);
    }
    drop_tls();
}

/* A small file of the release, whole, NUL-terminated. NULL when it went right. */
static const char *fetch_release_file(const char *name, char *buf, size_t cap, size_t *len)
{
    char url[URL_MAX];
    snprintf(url, sizeof(url), RELEASE_FILE_FMT, s_version, name);
    esp_http_client_handle_t http = NULL;
    int status = 0;
    int64_t total = 0;
    const char *why = open_release(url, &http, &status, &total);
    if (!why && status == 404) {
        why = "this release has no signature";
    } else if (!why && status != 200) {
        why = "the signature download failed";
    }
    size_t n = 0;
    int stalls = 0;
    while (!why) {
        if (n + 1 >= cap) {
            why = "the signature files are too large";
            break;
        }
        const int got = esp_http_client_read(http, buf + n, cap - 1 - n);
        if (got == -ESP_ERR_HTTP_EAGAIN && ++stalls <= MAX_STALLS) {
            continue;
        }
        if (got < 0) {
            why = "the signature download broke off";
        } else if (got == 0) {
            break;
        }
        stalls = 0;
        n += got > 0 ? (size_t)got : 0;
    }
    close_release(http);
    if (!why && total > 0 && (int64_t)n != total) {
        why = "the signature download stopped part-way";
    }
    buf[why ? 0 : n] = '\0';
    *len = n;
    return why;
}

/*
 * Check the release's signature and take the image's SHA-256 from it.
 *
 * Releases older than 0.88.0 were published without one: those install as
 * before, and the panel says so. Everything newer must carry a good signature
 * from the project's key, for the release asked for, with a line for this
 * board's image.
 */
static const char *check_release(const char *image, bool *checked, uint8_t sha256[32])
{
    *checked = false;
    if (!fw_sig_expected(s_version)) {
        ESP_LOGW(TAG, "%s was released before signing; no signature to check", s_version);
        return NULL;
    }
    set_state(FW_INSTALL_RUNNING, -1, "checking the release signature");
    char *sums = heap_caps_malloc(FW_SIG_SUMS_MAX, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    char *sig = heap_caps_malloc(FW_SIG_MINISIG_MAX, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    const char *why = NULL;
    size_t sums_len = 0, sig_len = 0;
    if (!sums || !sig) {
        why = "out of memory";
    }
    if (!why) {
        why = fetch_release_file("sha256sums.txt.minisig", sig, FW_SIG_MINISIG_MAX, &sig_len);
    }
    if (!why) {
        why = fetch_release_file("sha256sums.txt", sums, FW_SIG_SUMS_MAX, &sums_len);
    }
    if (!why) {
        const fw_sig_result_t r = fw_sig_check(FW_SIG_PUBKEY, sums, sums_len, sig, s_version, image, sha256);
        if (r != FW_SIG_OK) {
            why = fw_sig_why(r);
        }
    }
    free(sums);
    free(sig);
    *checked = !why;
    if (*checked) {
        ESP_LOGI(TAG, "%s: signature checked", s_version);
    }
    return why;
}

static void install_task(void *arg)
{
    (void)arg;

    char image[128];
    snprintf(image, sizeof(image), "espkvm-%s-%s.bin", s_version, kvm_board_id());
    char url[URL_MAX];
    snprintf(url, sizeof(url), RELEASE_FILE_FMT, s_version, image);
    ESP_LOGW(TAG, "installing %s from %s", s_version, url);
    kvm_display_notice(s_title, "fetching", 0, 60000);
    set_state(FW_INSTALL_RUNNING, -1, "asking GitHub for the image");

    const esp_partition_t *target = esp_ota_get_next_update_partition(NULL);
    if (!target) {
        fail(NULL, 0, "no second app slot to write into");
        install_task_end();
        return;
    }

    bool checked = false;
    uint8_t want[32];
    const char *why = check_release(image, &checked, want);
    if (why) {
        fail(NULL, 0, why);
        install_task_end();
        return;
    }
    s_hash = psa_hash_operation_init();
    if (checked && (psa_crypto_init() != PSA_SUCCESS || psa_hash_setup(&s_hash, PSA_ALG_SHA_256) != PSA_SUCCESS)) {
        fail(NULL, 0, "could not start the image check");
        install_task_end();
        return;
    }

    esp_http_client_handle_t http = NULL;
    int64_t total = 0;
    int status = 0;
    why = open_release(url, &http, &status, &total);
    if (why) {
        fail(http, 0, why);
        install_task_end();
        return;
    }
    esp_err_t err = ESP_OK;

    if (status == 404) {
        fail(http, 0, "that release has no image for this board");
        install_task_end();
        return;
    }
    if (status != 200) {
        char text[64];
        snprintf(text, sizeof(text), "the download answered %d", status);
        fail(http, 0, text);
        install_task_end();
        return;
    }
    if (total > 0 && (size_t)total > target->size) {
        fail(http, 0, "that image is larger than the app slot");
        install_task_end();
        return;
    }

    esp_ota_handle_t ota = 0;
    ota_begin_args_t begin = {target, total > 0 ? (size_t)total : OTA_WITH_SEQUENTIAL_WRITES, &ota};
    err = flash_run(do_ota_begin, &begin);
    if (err != ESP_OK) {
        fail(http, 0, esp_err_to_name(err));
        install_task_end();
        return;
    }
    ESP_LOGW(TAG, "writing %lld bytes into %s", (long long)total, target->label);
    set_state(FW_INSTALL_RUNNING, total > 0 ? 0 : -1, "downloading");

    char *chunk = malloc(CHUNK);
    if (!chunk) {
        fail(http, ota, "out of memory");
        install_task_end();
        return;
    }

    int64_t received = 0;
    int shown = -1;
    int stalls = 0;
    while (total <= 0 || received < total) {
        const int n = esp_http_client_read(http, chunk, CHUNK);
        if (n < 0) {
            /*
             * A read that timed out with nothing to show is "not yet", not
             * "gone". esp_http_client_read returns -ESP_ERR_HTTP_EAGAIN for
             * that and ESP_FAIL for a transport that has actually broken -
             * both negative. Taking the first for the second is what cut a
             * download short with "the download broke off" on a link that was
             * merely quiet for a moment; the upload path has guarded the same
             * distinction all along (kvm_recv_stalled).
             */
            if (n == -ESP_ERR_HTTP_EAGAIN && ++stalls <= MAX_STALLS) {
                ESP_LOGW(TAG, "quiet at %lld of %lld bytes (%d/%d)", (long long)received,
                         (long long)total, stalls, MAX_STALLS);
                continue;
            }
            free(chunk);
            char text[80];
            snprintf(text, sizeof(text), "the download broke off after %lld of %lld bytes",
                     (long long)received, (long long)total);
            fail(http, ota, text);
            install_task_end();
            return;
        }
        stalls = 0;
        if (n == 0) {
            /* A clean end. With a known length that is short, and short means
             * a truncated image - esp_ota_end would refuse it anyway, but the
             * reason is clearer said here. */
            if (total > 0 && received < total) {
                free(chunk);
                fail(http, ota, "the download stopped part-way");
                install_task_end();
                return;
            }
            break;
        }
        ota_write_args_t wr = {ota, chunk, (size_t)n};
        err = flash_run(do_ota_write, &wr);
        if (err != ESP_OK) {
            free(chunk);
            fail(http, ota, esp_err_to_name(err));
            install_task_end();
            return;
        }
        if (checked && psa_hash_update(&s_hash, (const uint8_t *)chunk, (size_t)n) != PSA_SUCCESS) {
            free(chunk);
            fail(http, ota, "could not check the image");
            install_task_end();
            return;
        }
        received += n;
        if (total > 0) {
            const int pct = (int)(received * 100 / total);
            if (pct / 5 != shown) {
                shown = pct / 5;
                set_state(FW_INSTALL_RUNNING, pct, "downloading");
                kvm_display_notice(s_title, "fetching", pct, 60000);
            }
        }
    }
    free(chunk);
    esp_http_client_close(http);
    esp_http_client_cleanup(http);
    drop_tls();

    set_state(FW_INSTALL_RUNNING, 100, "checking the image");
    kvm_display_notice(s_title, "verifying", 100, 30000);
    /* The bytes against the signed list, before the image can ever boot. */
    if (checked && psa_hash_verify(&s_hash, want, sizeof(want)) != PSA_SUCCESS) {
        fail(NULL, ota, "the image does not match the signed release");
        install_task_end();
        return;
    }
    err = flash_run(do_ota_end, &ota);
    if (err != ESP_OK) {
        fail(NULL, 0, err == ESP_ERR_OTA_VALIDATE_FAILED
                          ? "what arrived is not a valid firmware image"
                          : esp_err_to_name(err));
        install_task_end();
        return;
    }
    err = flash_run(do_arm_and_boot, (void *)target);
    if (err != ESP_OK) {
        fail(NULL, 0, err == ESP_ERR_INVALID_STATE ? "could not store the trial" : esp_err_to_name(err));
        install_task_end();
        return;
    }

    ESP_LOGW(TAG, "%s written to %s, restarting", s_version, target->label);
    kvm_display_notice(s_title, "restarting", 100, 20000);
    set_state(FW_INSTALL_DONE, 100,
              checked ? "installed, signature checked; restarting"
                      : "installed, released before signing; restarting");
    /*
     * Time for the console to read the status above and put its restart screen
     * up. Nothing is lost if it does not - the image is armed either way, and
     * an image that will not run is reverted by the bootloader.
     */
    vTaskDelay(pdMS_TO_TICKS(1500));
    (void)flash_run(do_restart, NULL);
}

/*
 * Read the update manifest and hand back the version it names.
 *
 * The console has always done this from the browser, which is fine while
 * somebody is looking at it. Home Assistant is not: for the device to say "a
 * newer build exists" on its own, the device has to ask. Same URL as the
 * console reads (the upd_url setting). The device only asks when fw_fetch says
 * it may, or when the update check is on and a notification channel wants to
 * hear of a new release (fw_watch.c).
 *
 * Small answer. Redirects are followed by hand, as for the download: when the
 * update host moved, 0.56 and older stopped here on a 301 and never heard of a
 * newer build again.
 */
bool fw_may_check(void)
{
    return kvm_setting_bool("fw_fetch") ||
           (kvm_setting_bool("upd_check") && kvm_notify_routes(KVM_NOTIFY_RELEASE));
}

esp_err_t fw_latest_version(char *out, size_t out_len)
{
    if (!out || out_len == 0) {
        return ESP_ERR_INVALID_ARG;
    }
    out[0] = '\0';
    if (!fw_may_check()) {
        return ESP_ERR_NOT_ALLOWED;
    }
    const char *url = kvm_setting_str("upd_url");
    if (!url || !url[0]) {
        return ESP_ERR_INVALID_ARG;
    }

    esp_http_client_config_t cfg = {
        .url = url,
        .timeout_ms = HTTP_TIMEOUT_MS,
        .crt_bundle_attach = esp_crt_bundle_attach,
        .buffer_size = HTTP_BUF,
        .buffer_size_tx = HTTP_BUF,
        .disable_auto_redirect = true,
        .keep_alive_enable = false,
    };
    esp_http_client_handle_t http = esp_http_client_init(&cfg);
    if (!http) {
        return ESP_ERR_NO_MEM;
    }

    esp_err_t res = ESP_FAIL;
    char body[512] = {0};
    bool open = false;
    int status = 0;
    for (int hop = 0; hop <= MAX_REDIRECTS; hop++) {
        if (esp_http_client_open(http, 0) != ESP_OK) {
            break;
        }
        open = true;
        (void)esp_http_client_fetch_headers(http);
        status = esp_http_client_get_status_code(http);
        if (status != 301 && status != 302 && status != 303 && status != 307 &&
            status != 308) {
            break;
        }
        esp_http_client_set_redirection(http);
        esp_http_client_close(http);
        open = false;
    }
    if (open) {
        if (status == 200) {
            const int n = esp_http_client_read(http, body, sizeof(body) - 1);
            if (n > 0) {
                body[n] = '\0';
                cJSON *j = cJSON_Parse(body);
                if (j) {
                    const cJSON *v = cJSON_GetObjectItem(j, "version");
                    if (cJSON_IsString(v) && v->valuestring && v->valuestring[0]) {
                        snprintf(out, out_len, "%s", v->valuestring);
                        res = ESP_OK;
                    }
                    cJSON_Delete(j);
                }
            }
        }
        esp_http_client_close(http);
    }
    esp_http_client_cleanup(http);
    if (res != ESP_OK) {
        ESP_LOGW(TAG, "update check failed (%s)", url);
    }
    return res;
}

esp_err_t fw_install_start(const char *version, uint32_t trial_s)
{
    if (!version_ok(version)) {
        return ESP_ERR_INVALID_ARG;
    }
    /* During a trial the spare slot holds the image it falls back to. */
    if (fw_install_busy() || kvm_ota_trial_left()) {
        return ESP_ERR_INVALID_STATE;
    }
    /* The device reaching the internet by itself is opt-in, because for most of
     * the places one of these lives it is the wrong thing to do. */
    if (!kvm_setting_bool("fw_fetch")) {
        return ESP_ERR_NOT_ALLOWED;
    }
    strlcpy(s_version, version, sizeof(s_version));
    s_trial_s = trial_s;
    const esp_app_desc_t *app = esp_app_get_description();
    int cmp = 0;
    s_title = app && fw_version_cmp(version, app->version, &cmp) && cmp < 0 ? "ROLLBACK" : "UPDATE";
    char ver[sizeof(s_status.version)];
    const size_t vlen = strlcpy(ver, version, sizeof(ver)) + 1;
    portENTER_CRITICAL(&s_lock);
    s_status.state = FW_INSTALL_RUNNING;
    s_status.percent = -1;
    memcpy(s_status.version, ver, vlen < sizeof(ver) ? vlen : sizeof(ver));
    portEXIT_CRITICAL(&s_lock);
    set_state(FW_INSTALL_RUNNING, -1, "starting");

    if (!flash_start()) {
        set_state(FW_INSTALL_FAILED, -1, "could not start the flash task");
        return ESP_ERR_NO_MEM;
    }
    s_task_with_caps = true; /* set first: the task may end before the call returns */
    if (xTaskCreateWithCaps(install_task, "fw_install", TASK_STACK, NULL, TASK_PRIO, NULL,
                            MALLOC_CAP_SPIRAM) != pdPASS) {
        s_task_with_caps = false;
        if (xTaskCreate(install_task, "fw_install", TASK_STACK, NULL, TASK_PRIO, NULL) != pdPASS) {
            flash_stop();
            set_state(FW_INSTALL_FAILED, -1, "could not start the download task");
            return ESP_ERR_NO_MEM;
        }
    }
    return ESP_OK;
}
