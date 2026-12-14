/*
 * SPDX-FileCopyrightText: 2026 Evgenij Spitsyn and ESP-KVM contributors
 * SPDX-License-Identifier: Apache-2.0
 *
 * MCP on the device: POST /mcp, so an agent (Claude Code, Claude Desktop, any
 * MCP client) reaches the target's screen, keyboard and power with no program
 * in between. The protocol is mcp_rpc.c; this file is the HTTP side, the agent
 * token's endpoints and the tools themselves.
 *
 * Who may: the agent API has to be on, as for every machine-facing endpoint.
 * Then either the agent token, with the scopes it was made with, or a console
 * session with all of them. A client that is a browser has to come from this
 * device (Origin), which keeps a page elsewhere from driving it.
 *
 * The HTTP server answers one request at a time, so nothing here waits long
 * on its task: waiting for text and typing a long string run on a task of
 * their own (web_async_begin), the way an audio clip does.
 */
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

#include "cJSON.h"
#include "esp_app_desc.h"
#include "esp_heap_caps.h"
#include "esp_http_server.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "mbedtls/base64.h"

#include "capture.h"
#include "ethernet.h"
#include "http_priv.h"
#include "http_recv.h"
#include "kvm_atx.h"
#include "kvm_auth.h"
#include "kvm_profiles.h"
#include "kvm_settings.h"
#include "kvm_storage.h"
#include "kvm_thermal.h"
#include "kvm_url_media.h"
#include "mcp_rpc.h"
#include "runbook_script.h"
#include "screentext.h"
#include "screentext_store.h"
#include "usb_hid.h"
#include "web_priv.h"

static const char *TAG = "mcp";

#define BODY_MAX 16384   /* type_text's 2000 characters with room to spare */
#define TYPE_NOW 80      /* typed on the server's task; longer goes to a worker */
#define TYPE_MAX 2000
#define WAIT_MAX_S 120
#define WORKER_STACK 6144
#define ABS_MAX 32767

/* ---- answering ------------------------------------------------------------ */

static esp_err_t send_reply(httpd_req_t *req, char *json)
{
    if (!json) {
        return send_json_error(req, "500 Internal Server Error", "out of memory");
    }
    httpd_resp_set_type(req, "application/json");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    const esp_err_t r = httpd_resp_send(req, json, HTTPD_RESP_USE_STRLEN);
    free(json);
    return r;
}

static esp_err_t send_text(httpd_req_t *req, const cJSON *id, const char *text, bool error)
{
    return send_reply(req, mcp_text_result(id, text, error));
}

/* ---- reading -------------------------------------------------------------- */

/*
 * The screen as text, or NULL when it is a picture. Waits up to a second for
 * the first reading of a wide mode, as GET /api/v1/screen/text does.
 */
static char *screen_text_now(int *cols, int *rows, uint32_t *age_ms)
{
    screentext_request();
    screentext_grid_t *grid = heap_caps_malloc(sizeof(*grid), MALLOC_CAP_SPIRAM);
    if (!grid) {
        return NULL;
    }
    kvm_video_status_t vs;
    capture_status_get(&vs);
    const bool wakes_on_ask = vs.signal && screentext_mode_supported(vs.hres, vs.vres) &&
                              !screentext_mode_unprompted(vs.hres, vs.vres);
    for (int waited = 0; !screentext_latest(grid, age_ms); waited += 100) {
        if (!wakes_on_ask || waited >= 1200) {
            free(grid);
            return NULL;
        }
        vTaskDelay(pdMS_TO_TICKS(100));
    }
    *cols = grid->cols;
    *rows = grid->rows;
    char *text = screentext_utf8_alloc(grid);
    free(grid);
    return text;
}

static esp_err_t tool_read_screen(httpd_req_t *req, const cJSON *id)
{
    int cols = 0, rows = 0;
    uint32_t age = 0;
    char *text = screen_text_now(&cols, &rows, &age);
    if (!text) {
        return send_text(req, id,
                         "The screen is not made of text right now: it is a picture (a desktop, "
                         "or a graphical UEFI setup). Use screenshot to look at it.",
                         false);
    }
    const size_t n = strlen(text) + 96;
    char *out = heap_caps_malloc(n, MALLOC_CAP_SPIRAM);
    if (out) {
        snprintf(out, n, "%dx%d characters, read %u ms ago:\n\n%s", rows, cols, (unsigned)age, text);
    }
    free(text);
    const esp_err_t r = send_text(req, id, out ? out : "out of memory", !out);
    free(out);
    return r;
}

/* The JPEG goes out base64 in pieces: at 1080p it is a few hundred KB, too big to
 * build as one JSON string next to everything else in memory. */
static double frac(const cJSON *args, const char *key, double dflt)
{
    const cJSON *v = cJSON_GetObjectItemCaseSensitive(args, key);
    const double f = cJSON_IsNumber(v) ? v->valuedouble : dflt;
    return f < 0 ? 0 : f > 1 ? 1 : f;
}

static esp_err_t tool_screenshot(httpd_req_t *req, const cJSON *id, const cJSON *args)
{
    /* An area, when one is given: in the screen's pixels for the capture. */
    uint32_t x = 0, y = 0, w = 0, h = 0;
    if (cJSON_GetObjectItemCaseSensitive(args, "width") || cJSON_GetObjectItemCaseSensitive(args, "height")) {
        kvm_video_status_t vs;
        capture_status_get(&vs);
        const double fx = frac(args, "x", 0), fy = frac(args, "y", 0);
        const double fw = frac(args, "width", 1 - fx), fh = frac(args, "height", 1 - fy);
        x = (uint32_t)(fx * vs.hres);
        y = (uint32_t)(fy * vs.vres);
        w = (uint32_t)(fw * vs.hres + 0.5);
        h = (uint32_t)(fh * vs.vres + 0.5);
        if (w < 16 || h < 16) {
            return send_text(req, id, "The area is too small: at least 16 pixels each way.", true);
        }
    }
    uint8_t *jpeg = NULL;
    size_t len = 0;
    const esp_err_t err = capture_snapshot_jpeg_region(x, y, w, h, &jpeg, &len, 3000);
    if (err != ESP_OK) {
        return send_text(req, id,
                         err == ESP_ERR_NOT_FOUND ? "No video signal from the target."
                         : err == ESP_ERR_NOT_SUPPORTED ? CAPTURE_USB_JPEG_UNAVAILABLE
                                                        : "No frame came.",
                         true);
    }
    char *head = mcp_image_result_head(id, "image/jpeg");
    char *chunk = malloc(4097);
    if (!head || !chunk) {
        free(jpeg);
        free(head);
        free(chunk);
        return send_json_error(req, "500 Internal Server Error", "out of memory");
    }
    esp_err_t r;
    {
        httpd_resp_set_type(req, "application/json");
        httpd_resp_set_hdr(req, "Cache-Control", "no-store");
        r = httpd_resp_send_chunk(req, head, HTTPD_RESP_USE_STRLEN);
        for (size_t off = 0; r == ESP_OK && off < len; off += 3072) {
            const size_t part = len - off < 3072 ? len - off : 3072;
            size_t olen = 0;
            if (mbedtls_base64_encode((unsigned char *)chunk, 4097, &olen, jpeg + off, part) != 0) {
                r = ESP_FAIL;
                break;
            }
            r = httpd_resp_send_chunk(req, chunk, (ssize_t)olen);
        }
        if (r == ESP_OK) {
            r = httpd_resp_send_chunk(req, mcp_image_result_tail(), HTTPD_RESP_USE_STRLEN);
        }
        if (r == ESP_OK) {
            r = httpd_resp_send_chunk(req, NULL, 0);
        }
    }
    free(jpeg);
    free(chunk);
    free(head);
    return r;
}

static esp_err_t tool_device_status(httpd_req_t *req, const cJSON *id)
{
    kvm_video_status_t vs;
    capture_status_get(&vs);
    char video[96];
    if (vs.signal) {
        snprintf(video, sizeof(video), "%ux%u at %u.%02u fps", (unsigned)vs.hres, (unsigned)vs.vres,
                 (unsigned)(vs.fps_x100 / 100), (unsigned)(vs.fps_x100 % 100));
    } else {
        snprintf(video, sizeof(video), "no signal from the target");
    }
    char profile[48] = "";
    kvm_profiles_active_name(profile, sizeof(profile));
    char out[384];
    snprintf(out, sizeof(out),
             "Target video: %s\nCodec: %s\nUSB: %s\nFirmware %s, chip at %.0f C\nDevice profile: %s%s",
             video, kvm_setting_int("vid_codec") == 1 ? "H.264" : "MJPEG",
             usb_hid_ready() ? "the target has the keyboard and mouse" : "no USB target attached",
             esp_app_get_description()->version, (double)kvm_thermal_celsius(),
             profile[0] ? profile : "Default",
             kvm_profiles_active() == 0 ? "" : kvm_profiles_manual() ? " (by hand)" : " (picked by itself)");
    return send_text(req, id, out, false);
}

/* ---- acting --------------------------------------------------------------- */

static bool need_usb(httpd_req_t *req, const cJSON *id, esp_err_t *out)
{
    if (usb_hid_ready()) {
        return true;
    }
    *out = send_text(req, id, "No USB target attached: the target has not taken the keyboard.", true);
    return false;
}

static esp_err_t tool_press_key(httpd_req_t *req, const cJSON *id, const cJSON *args)
{
    const cJSON *key = cJSON_GetObjectItemCaseSensitive(args, "key");
    if (!cJSON_IsString(key) || !key->valuestring[0] || strlen(key->valuestring) > 24) {
        return send_text(req, id, "key is required: a name like f2, del, enter or a.", true);
    }
    /* The runbooks' chord syntax, "ctrl+alt+del", which knows every key name. */
    char chord[96] = "";
    const cJSON *mods = cJSON_GetObjectItemCaseSensitive(args, "modifiers");
    const cJSON *m;
    const cJSON *mod_list = cJSON_IsArray(mods) ? mods : NULL;
    cJSON_ArrayForEach(m, mod_list)
    {
        if (cJSON_IsString(m) && strlen(m->valuestring) <= 8 && strlen(chord) < 60) {
            strlcat(chord, m->valuestring, sizeof(chord));
            strlcat(chord, "+", sizeof(chord));
        }
    }
    strlcat(chord, key->valuestring, sizeof(chord));
    uint8_t mod = 0, code = 0;
    if (!rb_chord(chord, &mod, &code)) {
        char msg[128];
        snprintf(msg, sizeof(msg), "Unknown key '%s'.", chord);
        return send_text(req, id, msg, true);
    }
    esp_err_t gate;
    if (!need_usb(req, id, &gate)) {
        return gate;
    }
    const uint8_t kc[6] = {code, 0, 0, 0, 0, 0};
    const uint8_t none[6] = {0};
    usb_hid_keyboard(mod, kc);
    usb_hid_keyboard(0, none);
    char msg[128];
    snprintf(msg, sizeof(msg), "Pressed %s.", chord);
    return send_text(req, id, msg, false);
}

/* Press and let go of each character, the console's paste. Returns how many
 * the US layout could type. */
static size_t type_chars(const char *text, size_t len)
{
    const uint8_t none[6] = {0};
    size_t typed = 0;
    for (size_t i = 0; i < len; i++) {
        uint8_t usage;
        bool shift;
        if (!rb_ascii_usage(text[i], &usage, &shift)) {
            continue;
        }
        const uint8_t kc[6] = {usage, 0, 0, 0, 0, 0};
        usb_hid_keyboard(shift ? 0x02 : 0x00, kc);
        usb_hid_keyboard(0, none);
        typed++;
    }
    return typed;
}

static bool xy(const cJSON *args, uint16_t *x, uint16_t *y)
{
    const cJSON *jx = cJSON_GetObjectItemCaseSensitive(args, "x");
    const cJSON *jy = cJSON_GetObjectItemCaseSensitive(args, "y");
    if (!cJSON_IsNumber(jx) || !cJSON_IsNumber(jy)) {
        return false;
    }
    const double fx = jx->valuedouble < 0 ? 0 : jx->valuedouble > 1 ? 1 : jx->valuedouble;
    const double fy = jy->valuedouble < 0 ? 0 : jy->valuedouble > 1 ? 1 : jy->valuedouble;
    *x = (uint16_t)(fx * ABS_MAX + 0.5);
    *y = (uint16_t)(fy * ABS_MAX + 0.5);
    return true;
}

static esp_err_t tool_pointer(httpd_req_t *req, const cJSON *id, const cJSON *args, bool click)
{
    uint16_t x, y;
    if (!xy(args, &x, &y)) {
        return send_text(req, id, "x and y are required, each from 0 to 1.", true);
    }
    esp_err_t gate;
    if (!need_usb(req, id, &gate)) {
        return gate;
    }
    if (!click) {
        usb_hid_mouse_abs(0, x, y, 0, 0);
        return send_text(req, id, "Moved.", false);
    }
    const cJSON *b = cJSON_GetObjectItemCaseSensitive(args, "button");
    const char *name = cJSON_IsString(b) ? b->valuestring : "left";
    const uint8_t btn = strcmp(name, "right") == 0 ? 0x02 : strcmp(name, "middle") == 0 ? 0x04 : 0x01;
    usb_hid_mouse_abs(btn, x, y, 0, 0);
    usb_hid_mouse_abs(0, x, y, 0, 0);
    return send_text(req, id, "Clicked.", false);
}

/* ---- virtual media ---------------------------------------------------------- */

typedef struct {
    char *text;
    size_t cap, len;
    int count;
} media_list_t;

static void add_media_line(const char *name, uint64_t size, void *ctx)
{
    media_list_t *l = ctx;
    if (l->len < l->cap) {
        const int n = snprintf(l->text + l->len, l->cap - l->len, "\n- %s (%.1f MB)", name,
                               (double)size / (1024.0 * 1024.0));
        l->len += n > 0 ? (size_t)n : 0;
    }
    l->count++;
}

static esp_err_t tool_list_media(httpd_req_t *req, const cJSON *id)
{
    const size_t cap = 6144;
    char *text = heap_caps_malloc(cap, MALLOC_CAP_SPIRAM);
    if (!text) {
        return send_text(req, id, "Out of memory.", true);
    }
    media_list_t l = {.text = text, .cap = cap};
    static const char *const k_types[] = {"auto (.iso as a CD-ROM, other files as a disk)",
                                          "CD-ROM", "disk"};
    const int32_t type = kvm_setting_int("msc_mode");
    const char *active = kvm_setting_str("msc_image");
    char in_drive[200];
    if (!active[0]) {
        snprintf(in_drive, sizeof(in_drive), "nothing");
    } else if (strcmp(active, "@url") == 0) {
        char shown[160];
        kvm_url_media_shown(kvm_setting_str("msc_url"), shown, sizeof(shown));
        kvm_url_media_status_t us;
        kvm_url_media_status(&us);
        snprintf(in_drive, sizeof(in_drive), "the image at %s (%s)", shown, us.state);
    } else if (strcmp(active, "@rescue") == 0) {
        snprintf(in_drive, sizeof(in_drive), "the rescue image");
    } else if (strcmp(active, "@wholesd") == 0) {
        snprintf(in_drive, sizeof(in_drive), "the whole microSD card");
    } else if (strcmp(active, "@browser") == 0) {
        snprintf(in_drive, sizeof(in_drive), "a file served by a console tab");
    } else {
        snprintf(in_drive, sizeof(in_drive), "%s", active);
    }
    l.len = (size_t)snprintf(text, cap, "Virtual media: %s. Type: %s.\nIn the drive: %s.",
                             kvm_setting_bool("msc_enable")
                                 ? "on"
                                 : "off (Settings > Storage > Expose virtual media, then a restart)",
                             type >= 0 && type <= 2 ? k_types[type] : k_types[0], in_drive);
    kvm_rescue_t rescue;
    kvm_storage_rescue_status(&rescue);
    if (rescue.has_image && l.len < cap) {
        l.len += (size_t)snprintf(text + l.len, cap - l.len, "\nRescue image in flash: yes (image: rescue).");
    }
    if (l.len < cap) {
        l.len += (size_t)snprintf(text + l.len, cap - l.len, "\nOn the microSD card:");
    }
    if (kvm_storage_list_images(add_media_line, &l) < 0) {
        if (l.len < cap) {
            snprintf(text + l.len, cap - l.len, " no card, or it is handed to the target whole.");
        }
    } else if (l.count == 0 && l.len < cap) {
        snprintf(text + l.len, cap - l.len, " no images.");
    }
    const esp_err_t r = send_text(req, id, text, false);
    free(text);
    return r;
}

static esp_err_t tool_select_media(httpd_req_t *req, const cJSON *id, const cJSON *args)
{
    const cJSON *jimage = cJSON_GetObjectItemCaseSensitive(args, "image");
    const cJSON *jurl = cJSON_GetObjectItemCaseSensitive(args, "url");
    const char *image = cJSON_IsString(jimage) ? jimage->valuestring : NULL;
    const char *url = cJSON_IsString(jurl) ? jurl->valuestring : NULL;
    if ((image == NULL) == (url == NULL)) {
        return send_text(req, id, "Give one of image or url.", true);
    }
    if (!kvm_setting_bool("msc_enable")) {
        return send_text(req, id,
                         "Virtual media is off: turn on Settings > Storage > Expose virtual media and "
                         "restart the device.",
                         true);
    }
    if (url) {
        if ((strncmp(url, "http://", 7) != 0 && strncmp(url, "https://", 8) != 0) || strlen(url) > 500) {
            return send_text(req, id, "url must be an http:// or https:// link of at most 500 characters.",
                             true);
        }
        if (kvm_setting_set_str("msc_url", url) != ESP_OK ||
            kvm_setting_set_str("msc_image", "@url") != ESP_OK) {
            return send_text(req, id, "Could not save the link.", true);
        }
        ESP_LOGW(TAG, "virtual media: a URL picked over MCP");
        return send_text(req, id,
                         "The drive now reads the image at that link. list_virtual_media shows whether "
                         "the server answered.",
                         false);
    }
    const char *pick = strcasecmp(image, "none") == 0     ? ""
                       : strcasecmp(image, "rescue") == 0 ? "@rescue"
                                                          : image;
    char why[64] = "";
    if (!kvm_storage_choose_image(pick, why, sizeof(why))) {
        char msg[160];
        snprintf(msg, sizeof(msg), "Not changed: %s. list_virtual_media shows the images.", why);
        return send_text(req, id, msg, true);
    }
    ESP_LOGW(TAG, "virtual media: '%s' picked over MCP", pick[0] ? pick : "none");
    return send_text(req, id, pick[0] ? "In the drive now." : "The drive is empty now.", false);
}

static esp_err_t tool_select_profile(httpd_req_t *req, const cJSON *id, const cJSON *args)
{
    const cJSON *want = cJSON_GetObjectItemCaseSensitive(args, "profile");
    if (!cJSON_IsString(want)) {
        return send_text(req, id, "profile is required: a profile's name.", true);
    }
    char *json = kvm_profiles_json();
    cJSON *all = json ? cJSON_Parse(json) : NULL;
    free(json);
    int found = -1;
    char names[256] = "";
    const cJSON *p;
    const cJSON *list = all ? cJSON_GetObjectItemCaseSensitive(all, "profiles") : NULL;
    cJSON_ArrayForEach(p, list)
    {
        const cJSON *name = cJSON_GetObjectItemCaseSensitive(p, "name");
        const cJSON *pid = cJSON_GetObjectItemCaseSensitive(p, "id");
        if (!cJSON_IsString(name) || !cJSON_IsNumber(pid)) {
            continue;
        }
        if (strcasecmp(name->valuestring, want->valuestring) == 0) {
            found = pid->valueint;
        }
        if (names[0]) {
            strlcat(names, ", ", sizeof(names));
        }
        strlcat(names, name->valuestring, sizeof(names));
    }
    cJSON_Delete(all);
    if (found < 0) {
        char msg[320];
        snprintf(msg, sizeof(msg), "No profile with that name. There are: %s.", names);
        return send_text(req, id, msg, true);
    }
    bool reboot = false;
    if (kvm_profiles_select((uint8_t)found, true, &reboot) != ESP_OK) {
        return send_text(req, id, "Could not switch the profile.", true);
    }
    ESP_LOGW(TAG, "profile %d picked over MCP", found);
    return send_text(req, id,
                     reboot ? "Selected. Its gamepad or EDID setting applies after the device restarts."
                            : "Selected.",
                     false);
}

static esp_err_t tool_power(httpd_req_t *req, const cJSON *id, const cJSON *args)
{
    const cJSON *a = cJSON_GetObjectItemCaseSensitive(args, "action");
    const char *action = cJSON_IsString(a) ? a->valuestring : "";
    esp_err_t err;
    if (strcmp(action, "wake") == 0) {
        const char *mac = kvm_setting_str("pwr_wol_mac");
        if (!mac || !mac[0]) {
            return send_text(req, id, "No target MAC address is set for Wake-on-LAN (Settings > Power).", true);
        }
        err = kvm_wol_send(mac);
    } else if (strcmp(action, "click") == 0) {
        err = kvm_atx_power_click();
    } else if (strcmp(action, "hold") == 0) {
        err = kvm_atx_power_hold();
    } else if (strcmp(action, "reset") == 0) {
        err = kvm_atx_reset();
    } else {
        return send_text(req, id, "action must be click, hold, reset or wake.", true);
    }
    if (err == ESP_ERR_INVALID_STATE) {
        return send_text(req, id, "Power control is off or its pins are not set (Settings > Power).", true);
    }
    if (err == ESP_ERR_TIMEOUT) {
        return send_text(req, id, "A power action is already running.", true);
    }
    if (err != ESP_OK) {
        return send_text(req, id, "The action could not be sent.", true);
    }
    ESP_LOGW(TAG, "power %s over MCP", action);
    return send_text(req, id, "Sent.", false);
}

/* ---- the slow tools, on a task of their own ------------------------------- */

/* One slow tool at a time: each has a task with its stack in internal RAM,
 * which is the memory this device is short of. */
static atomic_bool s_slow_busy;

typedef struct {
    httpd_req_t *req;
    cJSON *id;
    char *text; /* waiting: the words; typing: the characters */
    int timeout_s;
    bool typing;
} slow_t;

static void slow_task(void *arg)
{
    slow_t *s = arg;
    char *reply = NULL;
    if (s->typing) {
        /* In pieces the HID queue holds, each given time to go out: a key is a
         * press and a release, each at least one USB poll. */
        const size_t len = strlen(s->text);
        size_t typed = 0;
        for (size_t off = 0; off < len; off += TYPE_NOW) {
            const size_t part = len - off < TYPE_NOW ? len - off : TYPE_NOW;
            typed += type_chars(s->text + off, part);
            vTaskDelay(pdMS_TO_TICKS(part * 2 * 12));
        }
        char msg[64];
        snprintf(msg, sizeof(msg), "Typed %u characters.", (unsigned)typed);
        reply = mcp_text_result(s->id, msg, false);
    } else {
        const int64_t end = (int64_t)xTaskGetTickCount() + pdMS_TO_TICKS(s->timeout_s * 1000);
        char *last = NULL;
        bool found = false;
        while (!found && (int64_t)xTaskGetTickCount() < end) {
            int cols, rows;
            uint32_t age;
            char *now = screen_text_now(&cols, &rows, &age);
            if (now) {
                free(last);
                last = now;
                found = mcp_contains_nocase(last, s->text);
            }
            if (!found) {
                vTaskDelay(pdMS_TO_TICKS(700));
            }
        }
        const size_t n = (last ? strlen(last) : 0) + strlen(s->text) + 128;
        char *msg = heap_caps_malloc(n, MALLOC_CAP_SPIRAM);
        if (msg) {
            if (found) {
                snprintf(msg, n, "Found '%s'. The screen now says:\n\n%s", s->text, last);
            } else {
                snprintf(msg, n, "'%s' did not appear within %d s. The screen now says:\n\n%s",
                         s->text, s->timeout_s, last ? last : "nothing readable");
            }
        }
        reply = mcp_text_result(s->id, msg ? msg : "out of memory", !msg);
        free(msg);
        free(last);
    }
    if (reply) {
        httpd_resp_set_type(s->req, "application/json");
        httpd_resp_set_hdr(s->req, "Cache-Control", "no-store");
        (void)httpd_resp_send(s->req, reply, HTTPD_RESP_USE_STRLEN);
        free(reply);
    } else {
        (void)send_json_error(s->req, "500 Internal Server Error", "out of memory");
    }
    web_async_complete(s->req);
    cJSON_Delete(s->id);
    free(s->text);
    free(s);
    atomic_store(&s_slow_busy, false);
    vTaskDelete(NULL);
}

static esp_err_t go_slow(httpd_req_t *req, const cJSON *id, const char *text, int timeout_s, bool typing)
{
    if (atomic_exchange(&s_slow_busy, true)) {
        return send_text(req, id, "Another wait or long typing is still running; try again when it ends.",
                         true);
    }
    slow_t *s = calloc(1, sizeof(*s));
    if (!s || !(s->text = strdup(text)) || !(s->id = cJSON_Duplicate(id, true))) {
        if (s) {
            free(s->text);
            free(s);
        }
        atomic_store(&s_slow_busy, false);
        return send_text(req, id, "out of memory", true);
    }
    s->timeout_s = timeout_s;
    s->typing = typing;
    if (web_async_begin(req, &s->req) != ESP_OK) {
        cJSON_Delete(s->id);
        free(s->text);
        free(s);
        atomic_store(&s_slow_busy, false);
        return send_text(req, id, "The device is busy. Try again.", true);
    }
    if (xTaskCreate(slow_task, "mcp_slow", WORKER_STACK, s, 4, NULL) != pdPASS) {
        (void)send_json_error(s->req, "503 Service Unavailable", "no task for it");
        web_async_complete(s->req);
        cJSON_Delete(s->id);
        free(s->text);
        free(s);
        atomic_store(&s_slow_busy, false);
    }
    return ESP_OK;
}

static esp_err_t tool_wait(httpd_req_t *req, const cJSON *id, const cJSON *args)
{
    const cJSON *want = cJSON_GetObjectItemCaseSensitive(args, "contains");
    if (!cJSON_IsString(want) || !want->valuestring[0] || strlen(want->valuestring) > 200) {
        return send_text(req, id, "contains is required: the text to wait for.", true);
    }
    const cJSON *t = cJSON_GetObjectItemCaseSensitive(args, "timeout_seconds");
    int timeout = cJSON_IsNumber(t) ? t->valueint : 30;
    timeout = timeout < 1 ? 1 : timeout > WAIT_MAX_S ? WAIT_MAX_S : timeout;
    return go_slow(req, id, want->valuestring, timeout, false);
}

static esp_err_t tool_type(httpd_req_t *req, const cJSON *id, const cJSON *args)
{
    const cJSON *t = cJSON_GetObjectItemCaseSensitive(args, "text");
    if (!cJSON_IsString(t)) {
        return send_text(req, id, "text is required.", true);
    }
    const size_t len = strlen(t->valuestring);
    if (len > TYPE_MAX) {
        return send_text(req, id, "At most 2000 characters at a time.", true);
    }
    esp_err_t gate;
    if (!need_usb(req, id, &gate)) {
        return gate;
    }
    if (len > TYPE_NOW) {
        return go_slow(req, id, t->valuestring, 0, true);
    }
    char msg[64];
    snprintf(msg, sizeof(msg), "Typed %u characters.", (unsigned)type_chars(t->valuestring, len));
    return send_text(req, id, msg, false);
}

static esp_err_t run(httpd_req_t *req, const mcp_step_t *s)
{
    const char *name = s->tool->name;
    if (strcmp(name, "read_screen") == 0) {
        return tool_read_screen(req, s->id);
    }
    if (strcmp(name, "screenshot") == 0) {
        return tool_screenshot(req, s->id, s->args);
    }
    if (strcmp(name, "wait_for_screen_text") == 0) {
        return tool_wait(req, s->id, s->args);
    }
    if (strcmp(name, "device_status") == 0) {
        return tool_device_status(req, s->id);
    }
    if (strcmp(name, "press_key") == 0) {
        return tool_press_key(req, s->id, s->args);
    }
    if (strcmp(name, "type_text") == 0) {
        return tool_type(req, s->id, s->args);
    }
    if (strcmp(name, "click") == 0 || strcmp(name, "move_pointer") == 0) {
        return tool_pointer(req, s->id, s->args, name[0] == 'c');
    }
    if (strcmp(name, "list_virtual_media") == 0) {
        return tool_list_media(req, s->id);
    }
    if (strcmp(name, "select_virtual_media") == 0) {
        return tool_select_media(req, s->id, s->args);
    }
    if (strcmp(name, "select_profile") == 0) {
        return tool_select_profile(req, s->id, s->args);
    }
    if (strcmp(name, "power") == 0) {
        return tool_power(req, s->id, s->args);
    }
    return send_text(req, s->id, "This tool is not on this firmware.", true);
}

/* ---- /mcp ----------------------------------------------------------------- */

esp_err_t api_mcp_post(httpd_req_t *req)
{
    if (!kvm_auth_origin_ok(req)) {
        return send_json_error(req, "403 Forbidden", "not from this device");
    }
    uint8_t scopes = 0;
    if (!kvm_auth_agent_token_ok(req, &scopes)) {
        if (!kvm_auth_check(req)) {
            httpd_resp_set_hdr(req, "WWW-Authenticate", "Bearer");
            return send_json_error(req, "401 Unauthorized",
                                   "send the agent token as Authorization: Bearer (Settings > Security)");
        }
        scopes = KVM_AGENT_SCOPES; /* a signed-in console can do all of it anyway */
    }
    if (!kvm_setting_bool("agent_api")) {
        return send_json_error(req, "403 Forbidden",
                               "the agent API is off (enable it in Settings > Security)");
    }
    if (req->content_len == 0 || req->content_len > BODY_MAX) {
        return send_json_error(req, "413 Content Too Large", "one JSON-RPC message, up to 16 KB");
    }
    char *body = heap_caps_malloc(req->content_len + 1, MALLOC_CAP_SPIRAM);
    if (!body) {
        return send_json_error(req, "500 Internal Server Error", "out of memory");
    }
    if (kvm_recv_all(req, body, (int)req->content_len) != (int)req->content_len) {
        free(body);
        return ESP_FAIL;
    }
    body[req->content_len] = '\0';
    mcp_step_t s;
    mcp_take(body, scopes, esp_app_get_description()->version, &s);
    free(body);
    esp_err_t r;
    if (s.kind == MCP_NONE) {
        httpd_resp_set_status(req, "202 Accepted");
        r = httpd_resp_send(req, NULL, 0);
    } else if (s.kind == MCP_REPLY) {
        r = send_reply(req, s.reply);
        s.reply = NULL;
    } else {
        r = run(req, &s);
    }
    mcp_step_free(&s);
    return r;
}

/* No server-sent stream: the spec lets a server answer GET with 405. */
esp_err_t api_mcp_other(httpd_req_t *req)
{
    httpd_resp_set_status(req, "405 Method Not Allowed");
    httpd_resp_set_hdr(req, "Allow", "POST");
    return httpd_resp_send(req, NULL, 0);
}

/* ---- the agent token ------------------------------------------------------ */

esp_err_t api_agent_token_get(httpd_req_t *req)
{
    if (!kvm_auth_check(req)) {
        return kvm_auth_challenge(req);
    }
    uint8_t scopes = 0;
    const bool exists = kvm_auth_agent_token_info(&scopes);
    char body[96];
    snprintf(body, sizeof(body), "{\"exists\":%s,\"input\":%s,\"power\":%s}", exists ? "true" : "false",
             exists && (scopes & KVM_AGENT_SCOPE_INPUT) ? "true" : "false",
             exists && (scopes & KVM_AGENT_SCOPE_POWER) ? "true" : "false");
    httpd_resp_set_type(req, "application/json");
    return httpd_resp_sendstr(req, body);
}

/* POST {input, power}: make one, and say what it is - once. */
esp_err_t api_agent_token_post(httpd_req_t *req)
{
    if (!kvm_auth_check(req)) {
        return kvm_auth_challenge(req);
    }
    cJSON *j = read_json_body(req);
    uint8_t scopes = 0;
    if (cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(j, "input"))) {
        scopes |= KVM_AGENT_SCOPE_INPUT;
    }
    if (cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(j, "power"))) {
        scopes |= KVM_AGENT_SCOPE_POWER;
    }
    cJSON_Delete(j);
    char token[KVM_AUTH_AGENT_TOKEN_CHARS + 1];
    if (kvm_auth_agent_token_create(scopes, token, sizeof(token)) != ESP_OK) {
        return send_json_error(req, "500 Internal Server Error", "could not store the token");
    }
    ESP_LOGW(TAG, "an agent token was made (input %s, power %s)",
             scopes & KVM_AGENT_SCOPE_INPUT ? "yes" : "no", scopes & KVM_AGENT_SCOPE_POWER ? "yes" : "no");
    char body[128];
    snprintf(body, sizeof(body), "{\"token\":\"%s\"}", token);
    httpd_resp_set_type(req, "application/json");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    return httpd_resp_send(req, body, HTTPD_RESP_USE_STRLEN);
}

esp_err_t api_agent_token_delete(httpd_req_t *req)
{
    if (!kvm_auth_check(req)) {
        return kvm_auth_challenge(req);
    }
    if (kvm_auth_agent_token_revoke() != ESP_OK) {
        return send_json_error(req, "500 Internal Server Error", "could not revoke the token");
    }
    ESP_LOGW(TAG, "the agent token was revoked");
    return send_ok(req);
}
