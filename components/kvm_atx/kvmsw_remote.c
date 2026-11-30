/*
 * SPDX-FileCopyrightText: 2026 Evgenij Spitsyn and ESP-KVM contributors
 * SPDX-License-Identifier: Apache-2.0
 *
 * A KVM switch told the machine by command, over the network or a serial port.
 *
 * TESmart switches take 6-byte commands, on TCP port 5000 with no sign-in, and
 * the same bytes on their RS-232 port:
 *
 *   AA BB 03 01 CH EE   select machine CH, from 1
 *   AA BB 03 10 00 EE   which machine is selected? The reply is 6 bytes, the
 *                       machine in byte 4, from 0
 *
 * The bytes follow PiKVM's TESmart driver (kvmd/plugins/ugpio/tesmart.py),
 * which opens a connection for each command and closes it after, as here. A
 * switch may also send reports of its own, so the reply is looked for in what
 * comes back rather than taken as the first six bytes.
 *
 * Other switches with a serial port each have their own commands, mostly a
 * line of text such as "sw i02". Those get a command from the settings,
 * expanded by kvmsw_expand(), and no query: the machine shown is the one last
 * asked for.
 *
 * A switch with no control port at all usually has a hotkey, such as Scroll
 * Lock twice and the machine's number. The device types it on its own USB
 * keyboard, which the switch sees on its console port. Not every switch
 * listens to a keyboard that is also a mouse and a disk.
 *
 * Not tried on a real switch yet.
 */
#include "kvmsw_remote.h"
#include "kvmsw_expand.h"

#include <errno.h>
#include <stdio.h>
#include <string.h>
#include <sys/time.h>

#include "driver/uart.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/task.h"
#include "lwip/netdb.h"
#include "lwip/sockets.h"
#include "kvm_task.h"

static const char *TAG = "kvmsw";

/* UART0 is the log, UART1 the serial console (kvm_serial.c). */
#define SW_UART UART_NUM_2
#define TIMEOUT_MS 3000
#define POLL_MS 10000
/* A switch takes a moment to settle after a change, PiKVM waits 1 s. */
#define AFTER_SWITCH_MS 1000

static QueueHandle_t s_q; /* int: the machine to select, from 0 */
static portMUX_TYPE s_mux = portMUX_INITIALIZER_UNLOCKED;
static kvmsw_remote_cfg_t s_cfg;
static bool s_on;
static uint32_t s_gen;    /* bumped on every change of s_cfg */
static int s_machine;     /* from 0, as the switch last said */
static bool s_known;      /* the switch has answered, or been told, at least once */
static bool s_error;      /* the last command got no answer */
static volatile int s_pending;
static kvmsw_keys_fn s_keys;

/* ---- transports ----------------------------------------------------------- */

static int connect_to(const char *host, int port)
{
    struct addrinfo hints = {.ai_family = AF_UNSPEC, .ai_socktype = SOCK_STREAM};
    struct addrinfo *res = NULL;
    char port_s[8];
    snprintf(port_s, sizeof(port_s), "%d", port);
    if (lwip_getaddrinfo(host, port_s, &hints, &res) != 0 || !res) {
        ESP_LOGW(TAG, "cannot resolve %s", host);
        return -1;
    }
    int fd = socket(res->ai_family, res->ai_socktype, res->ai_protocol);
    if (fd < 0) {
        lwip_freeaddrinfo(res);
        return -1;
    }
    /* A connect to an address where nothing answers would wait far too long:
       non-blocking, with a timeout. */
    int fl = fcntl(fd, F_GETFL, 0);
    fcntl(fd, F_SETFL, fl | O_NONBLOCK);
    int r = connect(fd, res->ai_addr, res->ai_addrlen);
    lwip_freeaddrinfo(res);
    if (r != 0 && errno != EINPROGRESS) {
        close(fd);
        return -1;
    }
    if (r != 0) {
        fd_set wr;
        FD_ZERO(&wr);
        FD_SET(fd, &wr);
        struct timeval tv = {.tv_sec = TIMEOUT_MS / 1000, .tv_usec = 0};
        int err = 0;
        socklen_t len = sizeof(err);
        if (select(fd + 1, NULL, &wr, NULL, &tv) != 1 ||
            getsockopt(fd, SOL_SOCKET, SO_ERROR, &err, &len) != 0 || err != 0) {
            close(fd);
            return -1;
        }
    }
    fcntl(fd, F_SETFL, fl);
    struct timeval tv = {.tv_sec = TIMEOUT_MS / 1000, .tv_usec = 0};
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
    int one = 1;
    setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));
    return fd;
}

static bool s_uart_open;

static void uart_close(void)
{
    if (s_uart_open) {
        (void)uart_driver_delete(SW_UART);
        s_uart_open = false;
    }
}

static bool uart_open(const kvmsw_remote_cfg_t *c)
{
    uart_close();
    if (c->tx < 0) {
        return false;
    }
    const uart_config_t cfg = {
        .baud_rate = (int)c->baud,
        .data_bits = UART_DATA_8_BITS,
        .parity = UART_PARITY_DISABLE,
        .stop_bits = UART_STOP_BITS_1,
        .flow_ctrl = UART_HW_FLOWCTRL_DISABLE,
        .source_clk = UART_SCLK_DEFAULT,
    };
    esp_err_t err = uart_driver_install(SW_UART, 256, 0, 0, NULL, 0);
    if (err == ESP_OK) {
        err = uart_param_config(SW_UART, &cfg);
    }
    if (err == ESP_OK) {
        err = uart_set_pin(SW_UART, c->tx, c->rx >= 0 ? c->rx : UART_PIN_NO_CHANGE,
                           UART_PIN_NO_CHANGE, UART_PIN_NO_CHANGE);
    }
    if (err != ESP_OK) {
        (void)uart_driver_delete(SW_UART);
        ESP_LOGW(TAG, "serial port on GPIO %d/%d: %s", c->tx, c->rx, esp_err_to_name(err));
        return false;
    }
    s_uart_open = true;
    ESP_LOGI(TAG, "serial port: TX GPIO %d, RX GPIO %d, %u baud", c->tx, c->rx, (unsigned)c->baud);
    return true;
}

/* Look for a TESmart answer, AA BB 03 .. M EE, in what came back: any such
   frame, machine in byte 4, as PiKVM reads it too, without looking at byte 3. */
static bool find_reply(const uint8_t *buf, int got, int *reply)
{
    for (int i = 0; i + 6 <= got; i++) {
        if (buf[i] == 0xAA && buf[i + 1] == 0xBB && buf[i + 2] == 0x03 && buf[i + 5] == 0xEE) {
            *reply = buf[i + 4];
            return true;
        }
    }
    return false;
}

/* Send @p cmd. With @p reply, wait for a TESmart answer and put its machine
   byte there. False when the switch did not take it. */
static bool exchange(const kvmsw_remote_cfg_t *c, const uint8_t *cmd, int len, int *reply)
{
    uint8_t buf[64];
    int got = 0;
    bool ok;
    if (c->serial) {
        if (!s_uart_open) {
            return false;
        }
        if (reply) {
            (void)uart_flush_input(SW_UART);
        }
        ok = uart_write_bytes(SW_UART, cmd, len) == len &&
             uart_wait_tx_done(SW_UART, pdMS_TO_TICKS(TIMEOUT_MS)) == ESP_OK;
        if (ok && reply) {
            ok = false;
            const TickType_t until = xTaskGetTickCount() + pdMS_TO_TICKS(TIMEOUT_MS);
            while (!ok && got < (int)sizeof(buf) && (int32_t)(until - xTaskGetTickCount()) > 0) {
                int n = uart_read_bytes(SW_UART, buf + got, sizeof(buf) - got, pdMS_TO_TICKS(100));
                if (n > 0) {
                    got += n;
                    ok = find_reply(buf, got, reply);
                }
            }
        }
        return ok;
    }
    int fd = connect_to(c->host, c->port);
    if (fd < 0) {
        return false;
    }
    ok = send(fd, cmd, len, 0) == len;
    if (ok && reply) {
        /* Up to 64 bytes: the answer may come split, or after a report. */
        ok = false;
        while (!ok && got < (int)sizeof(buf)) {
            int n = recv(fd, buf + got, sizeof(buf) - got, 0);
            if (n <= 0) {
                break;
            }
            got += n;
            ok = find_reply(buf, got, reply);
        }
    }
    shutdown(fd, SHUT_RDWR);
    close(fd);
    return ok;
}

/* Whether the switch can be asked which machine it is on. */
static bool can_query(const kvmsw_remote_cfg_t *c)
{
    return !c->text && !c->keys && (!c->serial || c->rx >= 0);
}

static const char *where(const kvmsw_remote_cfg_t *c, char *buf, size_t cap)
{
    if (c->keys) {
        snprintf(buf, cap, "the hotkey");
    } else if (c->serial) {
        snprintf(buf, cap, "the serial port");
    } else {
        snprintf(buf, cap, "%s:%d", c->host, c->port);
    }
    return buf;
}

static void query(const kvmsw_remote_cfg_t *c)
{
    static const uint8_t q[6] = {0xAA, 0xBB, 0x03, 0x10, 0x00, 0xEE};
    int m = -1;
    const bool ok = exchange(c, q, sizeof(q), &m);
    taskENTER_CRITICAL(&s_mux);
    s_error = !ok;
    if (ok && m >= 0 && m < c->ports) {
        s_machine = m;
        s_known = true;
    }
    taskEXIT_CRITICAL(&s_mux);
    if (!ok) {
        char w[80];
        ESP_LOGW(TAG, "%s does not answer", where(c, w, sizeof(w)));
    }
}

static bool select_machine(const kvmsw_remote_cfg_t *c, int want)
{
    uint8_t cmd[128];
    int len;
    if (c->text || c->keys) {
        len = kvmsw_expand(c->cmd, want, cmd, sizeof(cmd) - 1);
        if (len <= 0) {
            ESP_LOGW(TAG, "the switch command is empty or too long");
            return false;
        }
    } else {
        const uint8_t t[6] = {0xAA, 0xBB, 0x03, 0x01, (uint8_t)(want + 1), 0xEE};
        memcpy(cmd, t, sizeof(t));
        len = sizeof(t);
    }
    if (c->keys) {
        cmd[len] = '\0';
        return s_keys((const char *)cmd);
    }
    return exchange(c, cmd, len, NULL);
}

static void done_pending(void)
{
    taskENTER_CRITICAL(&s_mux);
    s_pending = 0;
    taskEXIT_CRITICAL(&s_mux);
}

static void task(void *arg)
{
    (void)arg;
    kvmsw_remote_cfg_t c = {0};
    uint32_t gen = 0;
    bool on = false;
    for (;;) {
        int want = -1;
        const bool can_poll = on && can_query(&c);
        const bool woke =
            xQueueReceive(s_q, &want, can_poll ? pdMS_TO_TICKS(POLL_MS) : portMAX_DELAY) == pdTRUE;
        /* -1 is the nudge from apply: new settings, no machine asked for. */
        bool got = woke && want >= 0;
        taskENTER_CRITICAL(&s_mux);
        const bool changed = s_gen != gen;
        if (changed) {
            c = s_cfg;
            gen = s_gen;
        }
        on = s_on;
        taskEXIT_CRITICAL(&s_mux);
        /* The UART is opened and closed here only, so a command never meets a
           port being torn down. */
        if (changed) {
            uart_close();
            if (on && c.serial) {
                (void)uart_open(&c);
            }
        }
        on = on && (c.keys ? s_keys != NULL : c.serial ? s_uart_open : c.host[0] != '\0');
        if (!on) {
            done_pending();
            continue;
        }
        if (woke && !got && !changed) {
            continue;
        }
        if (got) {
            /* Only the newest wish counts. */
            int newer;
            while (xQueueReceive(s_q, &newer, 0) == pdTRUE) {
                if (newer >= 0) {
                    want = newer;
                }
            }
            ESP_LOGI(TAG, "machine %d", want + 1);
            if (!select_machine(&c, want)) {
                taskENTER_CRITICAL(&s_mux);
                s_error = true;
                s_pending = 0;
                taskEXIT_CRITICAL(&s_mux);
                char w[80];
                ESP_LOGW(TAG, "%s did not take the command", where(&c, w, sizeof(w)));
                continue;
            }
            vTaskDelay(pdMS_TO_TICKS(AFTER_SWITCH_MS));
            taskENTER_CRITICAL(&s_mux);
            s_machine = want; /* until a query says otherwise */
            s_known = true;
            s_error = false;
            taskEXIT_CRITICAL(&s_mux);
        }
        if (can_query(&c)) {
            query(&c);
        }
        if (got) {
            done_pending();
        }
    }
}

void kvmsw_remote_set_keys(kvmsw_keys_fn fn)
{
    s_keys = fn;
}

esp_err_t kvmsw_remote_apply(const kvmsw_remote_cfg_t *cfg)
{
    if (!s_q) {
        if (!cfg) {
            return ESP_OK;
        }
        s_q = xQueueCreate(4, sizeof(int));
        if (!s_q || kvm_task_create_quiet(task, "kvmsw", 3072, NULL, 4, NULL) != pdPASS) {
            return ESP_ERR_NO_MEM;
        }
    }
    taskENTER_CRITICAL(&s_mux);
    const bool on = cfg != NULL;
    const bool changed = on != s_on || (on && memcmp(cfg, &s_cfg, sizeof(s_cfg)) != 0);
    if (changed) {
        if (on) {
            s_cfg = *cfg;
        }
        s_on = on;
        s_gen++;
        s_known = false;
        s_error = false;
    }
    taskEXIT_CRITICAL(&s_mux);
    if (changed) {
        /* Wake the task for the new settings: -1 is "no machine", only a nudge. */
        const int nudge = -1;
        (void)xQueueSend(s_q, &nudge, 0);
    }
    return ESP_OK;
}

void kvmsw_remote_status(int *machine, bool *busy, bool *error)
{
    taskENTER_CRITICAL(&s_mux);
    *machine = s_known ? s_machine : -1;
    *busy = s_pending > 0;
    *error = s_error;
    taskEXIT_CRITICAL(&s_mux);
}

esp_err_t kvmsw_remote_select(int machine)
{
    if (!s_q) {
        return ESP_ERR_INVALID_STATE;
    }
    taskENTER_CRITICAL(&s_mux);
    s_pending = 1;
    taskEXIT_CRITICAL(&s_mux);
    if (xQueueSend(s_q, &machine, 0) != pdTRUE) {
        return ESP_ERR_TIMEOUT;
    }
    return ESP_OK;
}
