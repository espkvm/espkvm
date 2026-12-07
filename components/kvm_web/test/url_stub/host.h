/*
 * SPDX-FileCopyrightText: 2026 Evgenij Spitsyn and ESP-KVM contributors
 * SPDX-License-Identifier: Apache-2.0
 *
 * Host stand-ins for the ESP-IDF and FreeRTOS pieces url_media.c uses. Every
 * header it includes from there is one line that includes this file; the
 * functions are in test_url_media.c.
 */
#pragma once

#include <netinet/in.h>
#include <netinet/tcp.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <sys/socket.h>

typedef int esp_err_t;
#define ESP_OK 0
#define ESP_FAIL -1
#define ESP_ERR_NO_MEM 0x101
#define ESP_ERR_INVALID_STATE 0x103
#define ESP_ERR_INVALID_SIZE 0x104
#define ESP_ERR_TIMEOUT 0x107
static inline const char *esp_err_to_name(esp_err_t e)
{
    (void)e;
    return "error";
}

#define ESP_LOGE(tag, ...) ((void)(tag))
#define ESP_LOGW(tag, ...) ((void)(tag))
#define ESP_LOGI(tag, ...) ((void)(tag))

#define MALLOC_CAP_SPIRAM 1
#define MALLOC_CAP_8BIT 2
void *heap_caps_calloc(size_t n, size_t size, uint32_t caps);
void *heap_caps_malloc(size_t size, uint32_t caps);

typedef uint32_t TickType_t;
typedef int BaseType_t;
typedef unsigned UBaseType_t;
#define pdTRUE 1
#define pdFALSE 0
#define pdPASS 1
#define portMAX_DELAY 0xffffffffu
#define pdMS_TO_TICKS(ms) ((TickType_t)(ms))
typedef struct stub_task *TaskHandle_t;
typedef struct stub_queue *QueueHandle_t;
typedef struct stub_mutex *SemaphoreHandle_t;
TickType_t xTaskGetTickCount(void);
void vTaskDelay(TickType_t ticks);
TaskHandle_t xTaskGetCurrentTaskHandle(void);
uint32_t ulTaskNotifyTake(BaseType_t clear, TickType_t wait);
BaseType_t xTaskNotifyGive(TaskHandle_t task);
BaseType_t xTaskCreateWithCaps(void (*fn)(void *), const char *name, uint32_t stack, void *arg,
                               UBaseType_t prio, TaskHandle_t *out, uint32_t caps);
QueueHandle_t xQueueCreate(UBaseType_t len, UBaseType_t size);
void vQueueDelete(QueueHandle_t q);
BaseType_t xQueueSend(QueueHandle_t q, const void *item, TickType_t wait);
BaseType_t xQueueReceive(QueueHandle_t q, void *item, TickType_t wait);
UBaseType_t uxQueueMessagesWaiting(QueueHandle_t q);
SemaphoreHandle_t xSemaphoreCreateMutex(void);
void vSemaphoreDelete(SemaphoreHandle_t m);
BaseType_t xSemaphoreTake(SemaphoreHandle_t m, TickType_t wait);
BaseType_t xSemaphoreGive(SemaphoreHandle_t m);

typedef struct stub_transport *esp_transport_handle_t;
esp_err_t esp_transport_destroy(esp_transport_handle_t t);
esp_err_t esp_crt_bundle_attach(void *conf);

typedef struct stub_http *esp_http_client_handle_t;
typedef enum { HTTP_EVENT_ERROR, HTTP_EVENT_ON_HEADER, HTTP_EVENT_ON_DATA } esp_http_client_event_id_t;
typedef struct {
    esp_http_client_event_id_t event_id;
    void *user_data;
    char *header_key;
    char *header_value;
} esp_http_client_event_t;
typedef struct {
    const char *url;
    int timeout_ms;
    esp_err_t (*crt_bundle_attach)(void *conf);
    int buffer_size;
    int buffer_size_tx;
    bool disable_auto_redirect;
    esp_transport_handle_t transport;
    esp_err_t (*event_handler)(esp_http_client_event_t *e);
    void *user_data;
} esp_http_client_config_t;
esp_http_client_handle_t esp_http_client_init(const esp_http_client_config_t *cfg);
esp_err_t esp_http_client_cleanup(esp_http_client_handle_t h);
esp_err_t esp_http_client_close(esp_http_client_handle_t h);
esp_err_t esp_http_client_set_header(esp_http_client_handle_t h, const char *key, const char *value);
esp_err_t esp_http_client_prepare(esp_http_client_handle_t h);
esp_err_t esp_http_client_request_send(esp_http_client_handle_t h, int len);
esp_err_t esp_http_client_open(esp_http_client_handle_t h, int len);
int esp_http_client_get_socket(esp_http_client_handle_t h);
int64_t esp_http_client_fetch_headers(esp_http_client_handle_t h);
int esp_http_client_get_status_code(esp_http_client_handle_t h);
esp_err_t esp_http_client_set_redirection(esp_http_client_handle_t h);
int esp_http_client_read(esp_http_client_handle_t h, char *buf, int len);
bool esp_http_client_is_persistent_connection(esp_http_client_handle_t h);

/* web_priv.h names these server types; url_media.c uses none of them. */
typedef struct stub_httpd_req httpd_req_t;
typedef struct stub_httpd_uri httpd_uri_t;
typedef struct stub_ssl mbedtls_ssl_context;
typedef struct stub_https_arg esp_https_server_user_cb_arg_t;
