/*
 * SPDX-FileCopyrightText: 2026 Evgenij Spitsyn and ESP-KVM contributors
 * SPDX-License-Identifier: Apache-2.0
 *
 * The URL media task as it runs: url_media.c's own task and select over a fake
 * HTTP client, a fake media layer and a clock that moves only when a test moves
 * it. The task is a thread; a test holds it at its queue, inside an open or
 * inside a select's eject to make the interleaving it needs, then waits until
 * it is idle with nothing queued, and counts opens, inserts and the HTTP
 * clients still alive. A connection the task loses track of keeps its client.
 */
#include <errno.h>
#include <pthread.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <sys/wait.h>
#include <unistd.h>

#include "host.h"
#include "kvm_media.h"
#include "kvm_url_media.h"
#include "web_priv.h"

static int fails;
#define CHECK(c)                                                    \
    do {                                                            \
        if (!(c)) {                                                 \
            printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #c);     \
            fails++;                                                \
        }                                                           \
    } while (0)

/* One lock and one condition for everything the fakes share with the test. */
static pthread_mutex_t s_lk = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t s_cv = PTHREAD_COND_INITIALIZER;

static void wait_cv(const char *what)
{
    struct timespec until;
    clock_gettime(CLOCK_REALTIME, &until);
    until.tv_sec += 5;
    if (pthread_cond_timedwait(&s_cv, &s_lk, &until) == ETIMEDOUT) {
        printf("FAIL: the URL media task never %s\n", what);
        exit(1);
    }
}

/* ---- the clock ----------------------------------------------------------- */

static TickType_t s_tick = 1000;

TickType_t xTaskGetTickCount(void)
{
    pthread_mutex_lock(&s_lk);
    const TickType_t t = s_tick;
    pthread_mutex_unlock(&s_lk);
    return t;
}

static void advance(TickType_t ms)
{
    pthread_mutex_lock(&s_lk);
    s_tick += ms;
    pthread_cond_broadcast(&s_cv);
    pthread_mutex_unlock(&s_lk);
}

void vTaskDelay(TickType_t ticks)
{
    (void)ticks;
}

/* Only reads wait for a notification, and these tests make none. */
TaskHandle_t xTaskGetCurrentTaskHandle(void)
{
    return NULL;
}

uint32_t ulTaskNotifyTake(BaseType_t clear, TickType_t wait)
{
    (void)clear;
    (void)wait;
    printf("FAIL: a read was made\n");
    exit(1);
}

BaseType_t xTaskNotifyGive(TaskHandle_t task)
{
    (void)task;
    printf("FAIL: a read was answered\n");
    exit(1);
}

/* ---- tasks and mutexes --------------------------------------------------- */

typedef struct {
    void (*fn)(void *);
    void *arg;
} start_t;

static void *run_task(void *p)
{
    const start_t s = *(start_t *)p;
    free(p);
    s.fn(s.arg);
    return NULL;
}

static int s_tasks; /* started */

BaseType_t xTaskCreateWithCaps(void (*fn)(void *), const char *name, uint32_t stack, void *arg,
                               UBaseType_t prio, TaskHandle_t *out, uint32_t caps)
{
    pthread_mutex_lock(&s_lk);
    s_tasks++;
    pthread_mutex_unlock(&s_lk);
    (void)name;
    (void)stack;
    (void)prio;
    (void)caps;
    start_t *s = malloc(sizeof(*s));
    s->fn = fn;
    s->arg = arg;
    pthread_t t;
    if (pthread_create(&t, NULL, run_task, s) != 0) {
        free(s);
        return pdFALSE;
    }
    pthread_detach(t);
    if (out) {
        *out = NULL;
    }
    return pdPASS;
}

struct stub_mutex {
    pthread_mutex_t m;
    bool held;
    pthread_t owner;
};

static void run_hook(void (**hook)(void));
static void (*s_on_create_mutex)(void); /* run once, from the next create */

SemaphoreHandle_t xSemaphoreCreateMutex(void)
{
    run_hook(&s_on_create_mutex);
    SemaphoreHandle_t m = calloc(1, sizeof(*m));
    pthread_mutex_init(&m->m, NULL);
    return m;
}

void vSemaphoreDelete(SemaphoreHandle_t m)
{
    pthread_mutex_destroy(&m->m);
    free(m);
}

static int s_contended; /* takes waiting for a mutex someone else holds */
static int s_bad_gives; /* gives of a mutex the giver does not hold */

static void took(SemaphoreHandle_t m)
{
    m->held = true;
    m->owner = pthread_self();
}

BaseType_t xSemaphoreTake(SemaphoreHandle_t m, TickType_t wait)
{
    (void)wait;
    if (pthread_mutex_trylock(&m->m) == 0) {
        took(m);
        return pdTRUE;
    }
    pthread_mutex_lock(&s_lk);
    s_contended++;
    pthread_cond_broadcast(&s_cv);
    pthread_mutex_unlock(&s_lk);
    pthread_mutex_lock(&m->m);
    pthread_mutex_lock(&s_lk);
    s_contended--;
    pthread_mutex_unlock(&s_lk);
    took(m);
    return pdTRUE;
}

BaseType_t xSemaphoreGive(SemaphoreHandle_t m)
{
    if (!m->held || !pthread_equal(m->owner, pthread_self())) {
        pthread_mutex_lock(&s_lk);
        s_bad_gives++;
        pthread_mutex_unlock(&s_lk);
        return pdFALSE;
    }
    m->held = false;
    pthread_mutex_unlock(&m->m);
    return pdTRUE;
}

/* ---- the queue, and where the task is ------------------------------------ */

struct stub_queue {
    size_t len, size, head, count;
    unsigned char *buf;
};

static QueueHandle_t s_q;     /* the task's */
static bool s_hold;           /* the task waits at its queue */
static bool s_idle;           /* the task waits at its queue with nothing to do */
static unsigned s_idles;      /* times it has come to wait so */

static void (*s_on_create_queue)(void); /* run once, from the next create */

QueueHandle_t xQueueCreate(UBaseType_t len, UBaseType_t size)
{
    run_hook(&s_on_create_queue);
    QueueHandle_t q = calloc(1, sizeof(*q));
    q->len = len;
    q->size = size;
    q->buf = calloc(len, size);
    s_q = q;
    return q;
}

void vQueueDelete(QueueHandle_t q)
{
    free(q->buf);
    free(q);
}

BaseType_t xQueueSend(QueueHandle_t q, const void *item, TickType_t wait)
{
    pthread_mutex_lock(&s_lk);
    while (q->count == q->len) {
        if (wait == 0) {
            pthread_mutex_unlock(&s_lk);
            return pdFALSE;
        }
        wait_cv("took a command off a full queue");
    }
    memcpy(q->buf + ((q->head + q->count) % q->len) * q->size, item, q->size);
    q->count++;
    pthread_cond_broadcast(&s_cv);
    pthread_mutex_unlock(&s_lk);
    return pdTRUE;
}

BaseType_t xQueueReceive(QueueHandle_t q, void *item, TickType_t wait)
{
    pthread_mutex_lock(&s_lk);
    const TickType_t start = s_tick;
    for (;;) {
        if (!s_hold && q->count) {
            memcpy(item, q->buf + q->head * q->size, q->size);
            q->head = (q->head + 1) % q->len;
            q->count--;
            s_idle = false;
            pthread_cond_broadcast(&s_cv);
            pthread_mutex_unlock(&s_lk);
            return pdTRUE;
        }
        if (!s_hold && wait != portMAX_DELAY && s_tick - start >= wait) {
            s_idle = false;
            pthread_mutex_unlock(&s_lk);
            return pdFALSE;
        }
        if (!s_hold && !s_idle) {
            s_idle = true;
            s_idles++;
            pthread_cond_broadcast(&s_cv);
        }
        pthread_cond_wait(&s_cv, &s_lk);
    }
}

UBaseType_t uxQueueMessagesWaiting(QueueHandle_t q)
{
    pthread_mutex_lock(&s_lk);
    const UBaseType_t n = (UBaseType_t)q->count;
    pthread_mutex_unlock(&s_lk);
    return n;
}

static unsigned idles(void)
{
    pthread_mutex_lock(&s_lk);
    const unsigned n = s_idles;
    pthread_mutex_unlock(&s_lk);
    return n;
}

/* Waits until the task has come to wait at its queue with nothing queued,
 * after the since'th time it did. */
static void settle(unsigned since)
{
    pthread_mutex_lock(&s_lk);
    while (!(s_idle && s_idles > since && s_q && s_q->count == 0)) {
        wait_cv("came to rest");
    }
    pthread_mutex_unlock(&s_lk);
}

static void hold(bool on)
{
    pthread_mutex_lock(&s_lk);
    s_hold = on;
    pthread_cond_broadcast(&s_cv);
    pthread_mutex_unlock(&s_lk);
}

/* ---- memory -------------------------------------------------------------- */

void *heap_caps_calloc(size_t n, size_t size, uint32_t caps)
{
    (void)caps;
    return calloc(n, size);
}

void *heap_caps_malloc(size_t size, uint32_t caps)
{
    (void)caps;
    return malloc(size);
}

/* ---- HTTP: every URL is a 1 MB image that answers Range requests ---------- */

struct stub_http {
    esp_err_t (*on_event)(esp_http_client_event_t *e);
    void *user;
};

static int s_clients;      /* alive */
static int s_opens;
static int s_open_fails;   /* opens still to refuse */
static bool s_pause_open;  /* an open waits until this is cleared */
static bool s_in_open;

esp_http_client_handle_t esp_http_client_init(const esp_http_client_config_t *cfg)
{
    esp_http_client_handle_t h = calloc(1, sizeof(*h));
    h->on_event = cfg->event_handler;
    h->user = cfg->user_data;
    pthread_mutex_lock(&s_lk);
    s_clients++;
    pthread_mutex_unlock(&s_lk);
    return h;
}

esp_err_t esp_http_client_cleanup(esp_http_client_handle_t h)
{
    free(h);
    pthread_mutex_lock(&s_lk);
    s_clients--;
    pthread_mutex_unlock(&s_lk);
    return ESP_OK;
}

esp_err_t esp_http_client_open(esp_http_client_handle_t h, int len)
{
    (void)h;
    (void)len;
    pthread_mutex_lock(&s_lk);
    s_opens++;
    if (s_pause_open) {
        s_in_open = true;
        pthread_cond_broadcast(&s_cv);
        while (s_pause_open) {
            pthread_cond_wait(&s_cv, &s_lk);
        }
        s_in_open = false;
    }
    const bool refuse = s_open_fails > 0;
    s_open_fails -= refuse;
    pthread_mutex_unlock(&s_lk);
    return refuse ? ESP_FAIL : ESP_OK;
}

static void wait_in_open(void)
{
    pthread_mutex_lock(&s_lk);
    while (!s_in_open) {
        wait_cv("started an open");
    }
    pthread_mutex_unlock(&s_lk);
}

static void pause_open(bool on)
{
    pthread_mutex_lock(&s_lk);
    s_pause_open = on;
    pthread_cond_broadcast(&s_cv);
    pthread_mutex_unlock(&s_lk);
}

int64_t esp_http_client_fetch_headers(esp_http_client_handle_t h)
{
    static char key[] = "Content-Range";
    static char value[] = "bytes 0-0/1048576";
    esp_http_client_event_t e = {
        .event_id = HTTP_EVENT_ON_HEADER, .user_data = h->user, .header_key = key, .header_value = value};
    h->on_event(&e);
    return 1;
}

int esp_http_client_read(esp_http_client_handle_t h, char *buf, int len)
{
    (void)h;
    memset(buf, 0, (size_t)len);
    return len;
}

esp_err_t esp_http_client_close(esp_http_client_handle_t h)
{
    (void)h;
    return ESP_OK;
}

esp_err_t esp_http_client_set_header(esp_http_client_handle_t h, const char *k, const char *v)
{
    (void)h;
    (void)k;
    (void)v;
    return ESP_OK;
}

esp_err_t esp_http_client_prepare(esp_http_client_handle_t h)
{
    (void)h;
    return ESP_OK;
}

esp_err_t esp_http_client_request_send(esp_http_client_handle_t h, int len)
{
    (void)h;
    (void)len;
    return ESP_OK;
}

int esp_http_client_get_socket(esp_http_client_handle_t h)
{
    (void)h;
    return -1;
}

int esp_http_client_get_status_code(esp_http_client_handle_t h)
{
    (void)h;
    return 206;
}

esp_err_t esp_http_client_set_redirection(esp_http_client_handle_t h)
{
    (void)h;
    return ESP_OK;
}

bool esp_http_client_is_persistent_connection(esp_http_client_handle_t h)
{
    (void)h;
    return true;
}

esp_err_t esp_transport_destroy(esp_transport_handle_t t)
{
    (void)t;
    return ESP_OK;
}

esp_err_t esp_crt_bundle_attach(void *conf)
{
    (void)conf;
    return ESP_OK;
}

esp_transport_handle_t kvm_web_chacha_transport(void)
{
    return NULL;
}

/* ---- the media layer ----------------------------------------------------- */

static const kvm_media_ops_t *s_in_ops; /* inserted, or NULL */
static void *s_in_ctx;
static char s_in_name[64];
static int s_inserts;
static int s_ejecting;  /* ejects entered */
static int s_in_eject;  /* ejects under way */
static int s_most_in_eject;
/* Run once, from the next eject, before it takes anything out or after. */
static void (*s_before_eject)(void);
static void (*s_after_eject)(void);

esp_err_t kvm_media_insert(const kvm_media_source_t *src)
{
    pthread_mutex_lock(&s_lk);
    const kvm_media_ops_t *ops = s_in_ops;
    void *ctx = s_in_ctx;
    s_in_ops = src->ops;
    s_in_ctx = src->ctx;
    strcpy(s_in_name, src->name);
    s_inserts++;
    pthread_mutex_unlock(&s_lk);
    if (ops && ops->close) {
        ops->close(ctx); /* closing what was there */
    }
    return ESP_OK;
}

static void run_hook(void (**hook)(void))
{
    pthread_mutex_lock(&s_lk);
    void (*h)(void) = *hook;
    *hook = NULL;
    pthread_mutex_unlock(&s_lk);
    if (h) {
        h();
    }
}

void kvm_media_eject_ops(const kvm_media_ops_t *ops)
{
    pthread_mutex_lock(&s_lk);
    s_ejecting++;
    if (++s_in_eject > s_most_in_eject) {
        s_most_in_eject = s_in_eject;
    }
    pthread_cond_broadcast(&s_cv);
    pthread_mutex_unlock(&s_lk);
    run_hook(&s_before_eject);
    pthread_mutex_lock(&s_lk);
    const bool match = s_in_ops == ops;
    void *ctx = s_in_ctx;
    if (match) {
        s_in_ops = NULL;
    }
    pthread_mutex_unlock(&s_lk);
    if (match && ops->close) {
        ops->close(ctx);
    }
    pthread_mutex_lock(&s_lk);
    s_in_eject--;
    pthread_cond_broadcast(&s_cv);
    pthread_mutex_unlock(&s_lk);
    run_hook(&s_after_eject);
}

/* ---- the tests ----------------------------------------------------------- */

#define URL_A "http://192.0.2.1/a.iso"
#define URL_B "http://192.0.2.1/b.iso"

static void reset_counts(void)
{
    pthread_mutex_lock(&s_lk);
    s_opens = 0;
    s_inserts = 0;
    pthread_mutex_unlock(&s_lk);
}

static const char *inserted(void)
{
    return s_in_ops ? s_in_name : "";
}

static const char *state(void)
{
    static kvm_url_media_status_t st;
    kvm_url_media_status(&st);
    return st.state;
}

/* Select nothing: what was inserted goes, and so does its connection. */
static void off(void)
{
    const unsigned n = idles();
    kvm_url_media_select("", false);
    settle(n);
    CHECK(strcmp(inserted(), "") == 0);
    CHECK(s_clients == 0);
    CHECK(strcmp(state(), "off") == 0);
    reset_counts();
}

/* A save that changes the image and its CD-ROM flag selects twice; both
 * commands are queued before the task gets to either. The image is opened and
 * inserted once. */
static void two_selects_queued(void)
{
    hold(true);
    kvm_url_media_select(URL_A, false);
    kvm_url_media_select(URL_A, true);
    const unsigned n = idles();
    hold(false);
    settle(n);
    CHECK(s_opens == 1);
    CHECK(s_inserts == 1);
    CHECK(strcmp(inserted(), "a.iso") == 0);
    CHECK(s_clients == 1);
    CHECK(strcmp(state(), "ready") == 0);
    off();
}

/* Picking the same URL again opens it again, in place of the old connection. */
static void same_url_again(void)
{
    unsigned n = idles();
    kvm_url_media_select(URL_A, false);
    settle(n);
    n = idles();
    kvm_url_media_select(URL_A, false);
    settle(n);
    CHECK(s_opens == 2);
    CHECK(s_inserts == 2);
    CHECK(strcmp(inserted(), "a.iso") == 0);
    CHECK(s_clients == 1);
    off();
}

/* An open that fails is tried again later, until it works. */
static void retried(void)
{
    s_open_fails = 1;
    unsigned n = idles();
    kvm_url_media_select(URL_A, false);
    settle(n);
    CHECK(s_opens == 1);
    CHECK(s_inserts == 0);
    CHECK(strcmp(state(), "error") == 0);
    n = idles();
    advance(3000);
    settle(n);
    CHECK(s_opens == 2);
    CHECK(s_inserts == 1);
    CHECK(strcmp(state(), "ready") == 0);
    off();
}

/* A new selection while the old one is still opening: the old open finishes
 * right after the new select's eject. It is not inserted, and the new image
 * is opened once. */
static void release_old_open(void)
{
    const unsigned n = idles();
    pause_open(false);
    settle(n);
}

static void open_overtaken(void)
{
    pause_open(true);
    kvm_url_media_select(URL_A, false);
    wait_in_open();
    s_after_eject = release_old_open;
    const unsigned n = idles();
    kvm_url_media_select(URL_B, false);
    settle(n);
    CHECK(s_opens == 2);
    CHECK(s_inserts == 1);
    CHECK(strcmp(inserted(), "b.iso") == 0);
    CHECK(s_clients == 1);
    off();
}

/* The task gets to a replaced selection's command while the new select is
 * still ejecting. It waits for the new select's own command, which comes after
 * the eject, so the eject cannot take out the new image. */
static void release_held(void)
{
    const unsigned n = idles();
    hold(false);
    settle(n);
}

static void command_before_eject(void)
{
    hold(true);
    kvm_url_media_select(URL_A, false);
    s_before_eject = release_held;
    const unsigned n = idles();
    kvm_url_media_select(URL_B, false);
    settle(n);
    CHECK(s_opens == 1);
    CHECK(s_inserts == 1);
    CHECK(strcmp(inserted(), "b.iso") == 0);
    CHECK(s_clients == 1);
    CHECK(strcmp(state(), "ready") == 0);
    off();
}

/* An open that fails comes due again between a new select and its command.
 * The retry is not made with the new URL: the new image is opened once, from
 * its own command. */
static void retry_now(void)
{
    const unsigned n = idles();
    advance(3000);
    settle(n);
}

static void retry_overtaken(void)
{
    s_open_fails = 1;
    unsigned n = idles();
    kvm_url_media_select(URL_A, false);
    settle(n);
    CHECK(s_opens == 1);
    s_before_eject = retry_now;
    n = idles();
    kvm_url_media_select(URL_B, false);
    settle(n);
    CHECK(s_opens == 2);
    CHECK(s_inserts == 1);
    CHECK(strcmp(inserted(), "b.iso") == 0);
    CHECK(s_clients == 1);
    off();
}

/* Two tasks select at once, the second while the first is in its eject. The
 * second waits for the first, so its image is the one left in. */
static bool s_second_done;

static void *second_select(void *arg)
{
    (void)arg;
    kvm_url_media_select(URL_B, false);
    pthread_mutex_lock(&s_lk);
    s_second_done = true;
    pthread_cond_broadcast(&s_cv);
    pthread_mutex_unlock(&s_lk);
    return NULL;
}

static pthread_t s_second;

static void start_second(void)
{
    const unsigned n = idles();
    pthread_create(&s_second, NULL, second_select, NULL);
    pthread_mutex_lock(&s_lk);
    while (!s_second_done && !s_contended) {
        wait_cv("let the second select run or wait");
    }
    const bool done = s_second_done;
    pthread_mutex_unlock(&s_lk);
    if (done) {
        settle(n); /* let the task take its selection up before this eject */
    }
}

static void selects_at_once(void)
{
    const unsigned n = idles();
    s_before_eject = start_second;
    kvm_url_media_select(URL_A, false);
    pthread_join(s_second, NULL);
    settle(n);
    CHECK(strcmp(inserted(), "b.iso") == 0);
    CHECK(s_clients == 1);
    CHECK(strcmp(state(), "ready") == 0);
    off();
}

/* The very first two selects, at once: a second select starts while the first
 * is making the select lock, or starting the task, and runs as far as it can.
 * They share one lock and one task, never eject at the same time, and the one
 * that waited has its image left in. */
static bool s_first_done;

static void *first_select_b(void *arg)
{
    (void)arg;
    kvm_url_media_select(URL_B, false);
    return NULL;
}

/* In the earlier eject: until the other select waits or catches up. */
static void wait_for_other(void)
{
    pthread_mutex_lock(&s_lk);
    while (!s_contended && s_in_eject < 2 && !s_first_done) {
        wait_cv("let the other select catch up");
    }
    pthread_mutex_unlock(&s_lk);
}

/* In the first select: run the second until it ejects or waits. */
static void start_first_second(void)
{
    s_before_eject = wait_for_other;
    pthread_create(&s_second, NULL, first_select_b, NULL);
    pthread_mutex_lock(&s_lk);
    while (s_ejecting < 1 && !s_contended) {
        wait_cv("let the second select reach its eject");
    }
    pthread_mutex_unlock(&s_lk);
}

static void first_selects_at_once(void (**hook)(void), const char *left_in)
{
    *hook = start_first_second;
    kvm_url_media_select(URL_A, false);
    pthread_mutex_lock(&s_lk);
    s_first_done = true;
    pthread_cond_broadcast(&s_cv);
    pthread_mutex_unlock(&s_lk);
    pthread_join(s_second, NULL);
    settle(0);
    CHECK(s_tasks == 1);
    CHECK(s_bad_gives == 0);
    CHECK(s_most_in_eject == 1);
    CHECK(strcmp(inserted(), left_in) == 0);
    CHECK(s_clients == 1);
    off();
}

/* Runs a first-selects scenario in a process of its own, where no select has
 * run yet. */
static void first_selects_alone(void (**hook)(void), const char *left_in)
{
    fflush(stdout);
    const pid_t pid = fork();
    if (pid == 0) {
        alarm(30);
        first_selects_at_once(hook, left_in);
        fflush(stdout);
        _exit(fails ? 1 : 0);
    }
    int status = 0;
    CHECK(pid > 0 && waitpid(pid, &status, 0) == pid && WIFEXITED(status) && WEXITSTATUS(status) == 0);
}

/* What the image list and Redfish show of msc_url: never a password. */
static void shown_url(void)
{
    char out[160];
    kvm_url_media_shown("https://nas.lan/iso/debian.iso?token=abc#x", out, sizeof(out));
    CHECK(strcmp(out, "https://nas.lan/iso/debian.iso") == 0);
    kvm_url_media_shown("https://bob:secret@nas.lan/a.iso", out, sizeof(out));
    CHECK(strcmp(out, "https://nas.lan/a.iso") == 0);
    /* A '/' in the password ended the host part early and left it on show. */
    kvm_url_media_shown("https://bob:se/cr@et@nas.lan/a.iso", out, sizeof(out));
    CHECK(strcmp(out, "https://nas.lan/a.iso") == 0);
    /* Cut short only after the password is out. */
    char url[400];
    snprintf(url, sizeof(url), "https://bob:%0300d@nas.lan/a.iso", 7);
    kvm_url_media_shown(url, out, sizeof(out));
    CHECK(strcmp(out, "https://nas.lan/a.iso") == 0);
    kvm_url_media_shown("", out, sizeof(out));
    CHECK(out[0] == '\0');
}

int main(void)
{
    shown_url();
    alarm(60);
    /* The first waits on the second's select lock... */
    first_selects_alone(&s_on_create_mutex, "a.iso");
    /* ...or the second waits while the first starts the task. */
    first_selects_alone(&s_on_create_queue, "b.iso");
    two_selects_queued();
    same_url_again();
    retried();
    retry_overtaken();
    open_overtaken();
    command_before_eject();
    selects_at_once();
    CHECK(s_tasks == 1);
    CHECK(s_bad_gives == 0);
    CHECK(s_most_in_eject == 1);
    if (fails) {
        printf("url_media: %d failed\n", fails);
        return 1;
    }
    printf("url_media: ok\n");
    return 0;
}
