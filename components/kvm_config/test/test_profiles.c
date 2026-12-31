/*
 * SPDX-FileCopyrightText: 2026 Evgenij Spitsyn and ESP-KVM contributors
 * SPDX-License-Identifier: Apache-2.0
 *
 * Device profiles over the real settings store and table, on a fake NVS.
 * Each boot() is a forked child, so a restart starts from what is stored.
 */
#include <pthread.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#include "cJSON.h"
#include "kvm_profiles.h"
#include "kvm_settings.h"
#include "usb_budget.h"
#include "nvs.h"
#include "settings_priv.h"

/* Atomic: a race test checks from a second thread too. */
static _Atomic int failures;

#define CHECK(cond)                                                 \
    do {                                                            \
        if (!(cond)) {                                              \
            printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); \
            failures++;                                             \
        }                                                           \
    } while (0)

/* What the real build gets from kvm_caps.c and kvm_board. */
const char *kvm_cap_key(kvm_cap_t cap)
{
    (void)cap;
    return "cap";
}

const char *kvm_board_reserved_by(int gpio)
{
    (void)gpio;
    return NULL;
}

static int s_notified;
static char s_last_key[32];
/* A race test's two threads can both notify. */
static pthread_mutex_t s_notify_mu = PTHREAD_MUTEX_INITIALIZER;

static void on_change(const char *key, void *user)
{
    (void)user;
    /* As main.c's subscriber may: a setter, here one that changes nothing. A
     * subscriber told with the save's lock still held would hang on it. */
    CHECK(kvm_setting_set_int("jiggle_s", kvm_setting_int("jiggle_s")) == ESP_OK);
    pthread_mutex_lock(&s_notify_mu);
    s_notified++;
    strncpy(s_last_key, key, sizeof(s_last_key) - 1);
    pthread_mutex_unlock(&s_notify_mu);
}

static void boot(void)
{
    CHECK(kvm_settings_init() == ESP_OK);
    CHECK(kvm_settings_subscribe(on_change, NULL) == ESP_OK);
    s_notified = 0;
}

static int run(void (*phase)(void))
{
    fflush(stdout);
    pid_t pid = fork();
    if (pid == 0) {
        alarm(60); /* a phase that hangs is ended, and counts as failed */
        boot();
        phase();
        fflush(stdout);
        _exit(failures ? 1 : 0);
    }
    int status = 0;
    waitpid(pid, &status, 0);
    if (WIFSIGNALED(status)) {
        printf("FAIL a phase ended on signal %d (%s)\n", WTERMSIG(status),
               WTERMSIG(status) == SIGALRM ? "it hung" : "it crashed");
    }
    return WIFEXITED(status) && WEXITSTATUS(status) == 0 ? 0 : 1;
}

static int stored_i32(const char *ns, const char *key, int32_t *out)
{
    nvs_handle_t h;
    if (nvs_open(ns, NVS_READONLY, &h) != ESP_OK) {
        return -1;
    }
    esp_err_t e = nvs_get_i32(h, key, out);
    nvs_close(h);
    return e == ESP_OK ? 0 : -1;
}

static cJSON *profiles(void)
{
    char *s = kvm_profiles_json();
    cJSON *o = cJSON_Parse(s);
    free(s);
    return o;
}

static uint8_t create(const char *body, bool *reboot)
{
    uint8_t id = 0;
    char err[96];
    esp_err_t e = kvm_profiles_create(body, &id, reboot, err, sizeof(err));
    if (e != ESP_OK) {
        printf("create %s: %s\n", body, err);
    }
    CHECK(e == ESP_OK);
    return id;
}

/* No profile made: settings live where they always did, nothing new in NVS. */
static void fresh(void)
{
    CHECK(kvm_setting_int("mouse_mode") == 0);
    CHECK(kvm_setting_set_int("mouse_mode", 1) == ESP_OK);
    int32_t v = -1;
    CHECK(stored_i32("kvm", "mouse_mode", &v) == 0 && v == 1);
    CHECK(fake_nvs_keys("kvm_prof") == -1);
    CHECK(kvm_profiles_active() == KVM_PROFILE_DEFAULT);

    cJSON *p = profiles();
    CHECK(cJSON_GetArraySize(cJSON_GetObjectItem(p, "profiles")) == 1);
    /* Every preset names values the table takes. */
    const cJSON *pre;
    cJSON_ArrayForEach(pre, cJSON_GetObjectItem(p, "presets"))
    {
        CHECK(cJSON_GetArraySize(cJSON_GetObjectItem(pre, "set")) > 0);
    }
    cJSON_Delete(p);
}

static void deck(void)
{
    bool reboot = true;
    uint8_t id = create("{\"from\":\"steamdeck\"}", &reboot);
    CHECK(id == 1);
    CHECK(!reboot);
    CHECK(kvm_profiles_active() == 1 && kvm_profiles_manual());
    CHECK(kvm_setting_int("target_os") == 3);
    /* target_os and the hidden buttons changed; mouse_mode and the desk did not
       (the defaults already). */
    CHECK(s_notified == 2);
    CHECK(strcmp(kvm_setting_str("ui_hidden"), "netlog,serial") == 0);

    /* A profile key goes to the profile, anything else to Default. */
    CHECK(kvm_setting_set_int("mouse_sens", 250) == ESP_OK);
    int32_t v;
    CHECK(stored_i32("kvm", "mouse_sens", &v) == -1);
    CHECK(kvm_setting_set_int("jiggle_s", 30) == ESP_OK);
    CHECK(stored_i32("kvm", "jiggle_s", &v) == 0 && v == 30);
    /* The same value as in effect makes no value of the profile's own. */
    CHECK(kvm_setting_set_int("scroll_inv", 0) == ESP_OK);

    cJSON *p = profiles();
    const cJSON *set = cJSON_GetObjectItem(cJSON_GetArrayItem(cJSON_GetObjectItem(p, "profiles"), 1), "set");
    CHECK(cJSON_GetObjectItem(set, "mouse_sens") != NULL);
    CHECK(cJSON_GetObjectItem(set, "mouse_mode")->valueint == 1);
    CHECK(cJSON_GetObjectItem(set, "scroll_inv") == NULL);
    cJSON_Delete(p);
}

/* After a restart the active profile is in effect before anyone reads. */
static void deck_again(void)
{
    CHECK(kvm_profiles_active() == 1);
    CHECK(kvm_setting_int("target_os") == 3);
    CHECK(kvm_setting_int("mouse_sens") == 250);
    CHECK(kvm_setting_int("jiggle_s") == 30);

    bool reboot = false;
    uint8_t id = create("{\"from\":\"switch\",\"name\":\"Switch\"}", &reboot);
    CHECK(id == 2);
    CHECK(reboot); /* usb_pad moved */
    CHECK(kvm_setting_int("usb_pad") == 2);
    /* Values the Switch profile does not hold come from Default. */
    CHECK(kvm_setting_int("target_os") == 0);
    CHECK(kvm_setting_int("mouse_mode") == 1);
}

static void delete_and_select(void)
{
    bool reboot;
    CHECK(kvm_profiles_delete(KVM_PROFILE_DEFAULT, &reboot) == ESP_ERR_NOT_ALLOWED);
    CHECK(kvm_profiles_delete(2, &reboot) == ESP_OK);
    CHECK(reboot);
    CHECK(kvm_profiles_active() == KVM_PROFILE_DEFAULT);
    CHECK(kvm_setting_int("usb_pad") == 0);
    CHECK(kvm_profiles_delete(2, &reboot) == ESP_ERR_NOT_FOUND);

    CHECK(kvm_profiles_select(1, true, &reboot) == ESP_OK);
    char err[96];
    CHECK(kvm_profiles_update("{\"id\":1,\"unset\":[\"target_os\"],\"set\":{\"ptr_engage\":\"hover\"}}",
                              &reboot, err, sizeof(err)) == ESP_OK);
    CHECK(kvm_setting_int("target_os") == 0);
    CHECK(kvm_setting_int("ptr_engage") == 1);

    /* Refused whole: one bad value leaves the profile as it was. */
    CHECK(kvm_profiles_update("{\"id\":1,\"set\":{\"ptr_engage\":0,\"jiggle_s\":5}}", &reboot, err,
                              sizeof(err)) == ESP_ERR_INVALID_ARG);
    CHECK(kvm_setting_int("ptr_engage") == 1);
    CHECK(kvm_profiles_update("{\"id\":1,\"set\":{\"mouse_mode\":\"sideways\"}}", &reboot, err,
                              sizeof(err)) == ESP_ERR_INVALID_ARG);
    CHECK(kvm_profiles_update("{\"id\":0,\"name\":\"x\"}", &reboot, err, sizeof(err)) ==
          ESP_ERR_NOT_ALLOWED);

    /* Default's own value is under the profile, not lost. */
    CHECK(kvm_profiles_select(KVM_PROFILE_DEFAULT, true, &reboot) == ESP_OK);
    CHECK(kvm_setting_int("mouse_sens") != 250);
    CHECK(kvm_setting_int("ptr_engage") == 0);
}

static void pick(void)
{
    bool reboot;
    uint8_t tv = create("{\"from\":\"androidtv\",\"select\":false}", &reboot);
    CHECK(kvm_profiles_active() == KVM_PROFILE_DEFAULT);

    CHECK(kvm_profiles_pick(&(kvm_prof_seen_t){"STEAM DECK", "", "linux"}) == 1);
    CHECK(kvm_profiles_pick(&(kvm_prof_seen_t){"", "e0319e", ""}) == 1);
    CHECK(kvm_profiles_pick(&(kvm_prof_seen_t){"", "", "linux"}) == KVM_PROFILE_DEFAULT);
    CHECK(kvm_profiles_pick(&(kvm_prof_seen_t){"", "", "android"}) == tv);
    CHECK(kvm_profiles_pick(&(kvm_prof_seen_t){"SHIELD", "", "android"}) == tv);
    /* A stick seen over CEC only, and a Xiaomi that is not one. */
    uint8_t stick = create("{\"from\":\"mitvstick\",\"select\":false}", &reboot);
    CHECK(kvm_profiles_pick(&(kvm_prof_seen_t){"Mi TV Stick", "00ec0a", ""}) == stick);
    CHECK(kvm_profiles_pick(&(kvm_prof_seen_t){"Mi Soundbar", "00ec0a", ""}) == KVM_PROFILE_DEFAULT);
    CHECK(kvm_profiles_delete(stick, &reboot) == ESP_OK);

    /* "current" from Default is empty; from a profile, a copy of its values. */
    CHECK(create("{\"name\":\"blank\",\"select\":false}", &reboot) != 0);
    CHECK(kvm_profiles_select(1, true, &reboot) == ESP_OK);
    uint8_t copy = create("{\"name\":\"copy\"}", &reboot);
    CHECK(kvm_profiles_active() == copy);
    CHECK(kvm_setting_int("mouse_sens") == 250);

    /* Default as it is under a profile: what an export writes. */
    char *def = kvm_settings_default_values_json();
    cJSON *dv = cJSON_Parse(def);
    free(def);
    CHECK(cJSON_GetObjectItem(dv, "mouse_sens")->valueint != 250);
    cJSON_Delete(dv);

    /* An import gives a new profile its values in one go. */
    uint8_t imp = create("{\"name\":\"imp\",\"from\":\"empty\",\"select\":false,"
                         "\"set\":{\"mouse_mode\":\"relative\",\"usb_pad\":3}}",
                         &reboot);
    cJSON *p = profiles();
    const cJSON *it;
    int found = 0;
    cJSON_ArrayForEach(it, cJSON_GetObjectItem(p, "profiles"))
    {
        if (cJSON_GetObjectItem(it, "id")->valueint == imp) {
            const cJSON *set = cJSON_GetObjectItem(it, "set");
            found = cJSON_GetObjectItem(set, "mouse_mode")->valueint == 1 &&
                    cJSON_GetObjectItem(set, "usb_pad")->valueint == 3;
        }
    }
    CHECK(found);
    cJSON_Delete(p);
    CHECK(kvm_profiles_delete(imp, &reboot) == ESP_OK);
}

/* The device picks for itself, once per device, and a choice by hand holds. */
static void auto_pick(void)
{
    const kvm_prof_seen_t deck = {"Steam Deck", "e0319e", "linux"};
    const char *deck_fp = "Steam Deck|e0319e|linux";
    CHECK(kvm_profiles_manual());
    kvm_profiles_note_seen(&deck, deck_fp);
    CHECK(kvm_profiles_device_settled(&deck, deck_fp));
    CHECK(kvm_profiles_active() == 1 && !kvm_profiles_manual());
    CHECK(!kvm_profiles_device_settled(&deck, deck_fp));

    bool reboot;
    CHECK(kvm_profiles_select(3, true, &reboot) == ESP_OK); /* "blank" */
    CHECK(!kvm_profiles_device_settled(&deck, deck_fp));
    CHECK(kvm_profiles_active() == 3);

    const kvm_prof_seen_t tv = {"", "", "android"};
    kvm_profiles_note_seen(&tv, "||android");
    CHECK(kvm_profiles_device_settled(&tv, "||android"));
    CHECK(kvm_profiles_active() == 2); /* tv was made second, in pick() */

    cJSON *p = profiles();
    CHECK(strcmp(cJSON_GetObjectItem(cJSON_GetObjectItem(p, "seen"), "usbOs")->valuestring, "android") == 0);
    cJSON_Delete(p);

    /* The same device after a restart: a profile made for it since is picked,
       a choice by hand is not undone. */
    const kvm_prof_seen_t stick = {"Mi TV Stick", "00ec0a", ""};
    const char *stick_fp = "Mi TV Stick|00ec0a|";
    kvm_profiles_note_seen(&stick, stick_fp);
    CHECK(kvm_profiles_device_settled(&stick, stick_fp));
    CHECK(kvm_profiles_active() == KVM_PROFILE_DEFAULT);
    uint8_t sid = 0;
    CHECK(kvm_profiles_create("{\"from\":\"mitvstick\",\"select\":false}", &sid, &reboot, NULL, 0) == ESP_OK);
    CHECK(kvm_profiles_active() == KVM_PROFILE_DEFAULT);
    CHECK(kvm_profiles_device_settled(&stick, stick_fp));
    CHECK(kvm_profiles_active() == sid && !kvm_profiles_manual());
    CHECK(!kvm_profiles_device_settled(&stick, stick_fp));
    CHECK(kvm_profiles_select(KVM_PROFILE_DEFAULT, true, &reboot) == ESP_OK);
    CHECK(!kvm_profiles_device_settled(&stick, stick_fp));
    CHECK(kvm_profiles_active() == KVM_PROFILE_DEFAULT);
    CHECK(kvm_profiles_delete(sid, &reboot) == ESP_OK);
    CHECK(kvm_profiles_select(2, false, &reboot) == ESP_OK); /* as reset() expects */

    CHECK(kvm_profiles_restart_allowed());
    CHECK(kvm_profiles_restart_allowed());
    CHECK(!kvm_profiles_restart_allowed());
    kvm_profiles_uptime_ok();
    CHECK(kvm_profiles_restart_allowed());

    /* Restarts for a Switch, then the stick put in its place: a person
       swapping sources, so the count starts again. The same Switch with
       another USB guess (what its own gamepad mode does) is not. */
    kvm_profiles_uptime_ok();
    const kvm_prof_seen_t sw = {"NintendoSwitch", "0009bf", "android"};
    kvm_profiles_note_seen(&sw, "NintendoSwitch|0009bf|android");
    (void)kvm_profiles_device_settled(&sw, "NintendoSwitch|0009bf|android");
    CHECK(kvm_profiles_restart_allowed());
    CHECK(kvm_profiles_restart_allowed());
    CHECK(!kvm_profiles_restart_allowed());
    const kvm_prof_seen_t sw2 = {"NintendoSwitch", "0009bf", "linux"};
    kvm_profiles_note_seen(&sw2, "NintendoSwitch|0009bf|linux");
    (void)kvm_profiles_device_settled(&sw2, "NintendoSwitch|0009bf|linux");
    CHECK(!kvm_profiles_restart_allowed());
    const kvm_prof_seen_t none = {"", "", "linux"};
    kvm_profiles_note_seen(&none, "||linux");
    (void)kvm_profiles_device_settled(&none, "||linux");
    CHECK(!kvm_profiles_restart_allowed());
    const kvm_prof_seen_t st = {"Mi TV Stick", "00ec0a", ""};
    kvm_profiles_note_seen(&st, "Mi TV Stick|00ec0a|");
    (void)kvm_profiles_device_settled(&st, "Mi TV Stick|00ec0a|");
    CHECK(kvm_profiles_restart_allowed());
    kvm_profiles_uptime_ok();
    bool rb;
    CHECK(kvm_profiles_select(2, false, &rb) == ESP_OK); /* as reset() expects */
}

static void reset(void)
{
    char id_before[KVM_INSTALL_ID_LEN + 1], id_after[KVM_INSTALL_ID_LEN + 1];
    kvm_install_id(id_before);
    CHECK(strlen(id_before) == KVM_INSTALL_ID_LEN);
    CHECK(kvm_profiles_active() != KVM_PROFILE_DEFAULT);
    CHECK(kvm_settings_reset() == ESP_OK);
    kvm_install_id(id_after);
    CHECK(strcmp(id_before, id_after) == 0); /* a reset device is not a new one */
    CHECK(kvm_profiles_active() == KVM_PROFILE_DEFAULT);
    CHECK(fake_nvs_keys("kvm_prof") <= 0);
    CHECK(kvm_setting_int("mouse_mode") == 0);
    cJSON *p = profiles();
    CHECK(cJSON_GetArraySize(cJSON_GetObjectItem(p, "profiles")) == 1);
    cJSON_Delete(p);
}

static void after_reset(void)
{
    CHECK(kvm_profiles_active() == KVM_PROFILE_DEFAULT);
    CHECK(kvm_setting_int("mouse_sens") != 250);
}

/* What "suggest" says in the list now, or "" for nothing. */
static const char *suggested(cJSON *p)
{
    const cJSON *s = cJSON_GetObjectItem(p, "suggest");
    return cJSON_IsString(s) ? s->valuestring : "";
}

static bool welcome_on(void)
{
    cJSON *p = profiles();
    const bool on = cJSON_IsTrue(cJSON_GetObjectItem(p, "welcome"));
    cJSON_Delete(p);
    return on;
}

/* The version the overview was last closed on, "" never. */
static bool tour_seen(const char *want)
{
    cJSON *p = profiles();
    const cJSON *v = cJSON_GetObjectItem(p, "tourSeen");
    const bool same = cJSON_IsString(v) && strcmp(v->valuestring, want) == 0;
    cJSON_Delete(p);
    return same;
}

/* The first-run question and the offer for an attached device. */
static void asks(void)
{
    CHECK(!welcome_on());
    kvm_profiles_welcome();
    CHECK(welcome_on());

    /* The overview is owed until the console says it was shown, on a device
       that never had the question as well. */
    char tour_err[96];
    CHECK(tour_seen(""));
    CHECK(kvm_profiles_dismiss("{\"tour\":\"0.76.0\"}", tour_err, sizeof(tour_err)) == ESP_OK);
    CHECK(tour_seen("0.76.0"));
    CHECK(kvm_profiles_dismiss("{\"tour\":true}", tour_err, sizeof(tour_err)) == ESP_ERR_INVALID_ARG);
    CHECK(kvm_profiles_dismiss("{\"tour\":\"0123456789012345678901234\"}", tour_err, sizeof(tour_err)) ==
          ESP_ERR_INVALID_ARG);
    CHECK(tour_seen("0.76.0"));
    CHECK(welcome_on());

    const kvm_prof_seen_t deck = {"Steam Deck", "e0319e", "linux"};
    kvm_profiles_note_seen(&deck, "Steam Deck|e0319e|linux");
    cJSON *p = profiles();
    CHECK(strcmp(suggested(p), "steamdeck") == 0);
    cJSON_Delete(p);

    /* The USB guess alone offers nothing: a phone says android too. */
    const kvm_prof_seen_t phone = {"", "", "android"};
    kvm_profiles_note_seen(&phone, "||android");
    p = profiles();
    CHECK(strcmp(suggested(p), "") == 0);
    cJSON_Delete(p);

    /* Said no to the Deck: not offered again. */
    char err[96];
    CHECK(kvm_profiles_dismiss("{\"preset\":\"steamdeck\"}", err, sizeof(err)) == ESP_OK);
    CHECK(kvm_profiles_dismiss("{\"preset\":\"nope\"}", err, sizeof(err)) == ESP_ERR_INVALID_ARG);
    kvm_profiles_note_seen(&deck, "Steam Deck|e0319e|linux");
    p = profiles();
    CHECK(strcmp(suggested(p), "") == 0);
    cJSON_Delete(p);

    /* A Switch is, until it has a profile of its own. */
    const kvm_prof_seen_t sw = {"NintendoSwitch", "0009bf", "linux"};
    kvm_profiles_note_seen(&sw, "NintendoSwitch|0009bf|linux");
    p = profiles();
    CHECK(strcmp(suggested(p), "switch") == 0);
    cJSON_Delete(p);
    bool reboot;
    (void)create("{\"from\":\"switch\",\"select\":false}", &reboot);
    p = profiles();
    CHECK(strcmp(suggested(p), "") == 0);
    cJSON_Delete(p);
}

/* The answers survive a restart; a reset forgets them. */
static void asks_after(void)
{
    CHECK(welcome_on());
    const kvm_prof_seen_t deck = {"Steam Deck", "e0319e", "linux"};
    kvm_profiles_note_seen(&deck, "Steam Deck|e0319e|linux");
    cJSON *p = profiles();
    CHECK(strcmp(suggested(p), "") == 0);
    cJSON_Delete(p);
    char err[96];
    CHECK(kvm_profiles_dismiss("{\"welcome\":true}", err, sizeof(err)) == ESP_OK);
    CHECK(!welcome_on());
    CHECK(tour_seen("0.76.0"));

    kvm_profiles_welcome();
    CHECK(kvm_settings_reset() == ESP_OK);
    CHECK(!welcome_on());
    CHECK(tour_seen(""));
    p = profiles();
    CHECK(strcmp(suggested(p), "steamdeck") == 0);
    cJSON_Delete(p);
}

/* A table saved before "New firmware" existed: seeded below, before boot. */
static void seed_old_table(void)
{
    nvs_handle_t h;
    CHECK(nvs_open("kvm", NVS_READWRITE, &h) == ESP_OK);
    (void)nvs_erase_key(h, "nev_release");
    CHECK(nvs_set_i32(h, "notify_tg_ev", 63) == ESP_OK);  /* everything that existed */
    CHECK(nvs_set_i32(h, "notify_push_ev", 0) == ESP_OK); /* every box cleared */
    (void)nvs_erase_key(h, "notify_hook_ev");               /* never saved */
    nvs_commit(h);
    nvs_close(h);
}

static void release_row(void)
{
    CHECK(kvm_setting_int("notify_tg_ev") == 127);  /* the new row joins a channel in use */
    CHECK(kvm_setting_int("notify_push_ev") == 0);  /* a cleared channel stays cleared */
    CHECK(kvm_setting_int("notify_hook_ev") & (1 << 6)); /* the default has it */
    int32_t v = 0;
    CHECK(stored_i32("kvm", "notify_tg_ev", &v) == 0 && v == 127);
    /* Once only: a box cleared after the migration stays cleared. */
    CHECK(kvm_setting_set_int("notify_tg_ev", 63) == ESP_OK);
}

static void release_row_again(void)
{
    CHECK(kvm_setting_int("notify_tg_ev") == 63);
}

/* A printable-ASCII setting (the VNC password) refuses anything else, over
 * the API and from code, and keeps what it had. */
static void ascii_only(void)
{
    char err[96] = "";
    CHECK(kvm_settings_apply_json("{\"vnc_pass\":\"Pa$s 9~\"}", err, sizeof(err)) == ESP_OK);
    CHECK(strcmp(kvm_setting_str("vnc_pass"), "Pa$s 9~") == 0);
    CHECK(kvm_settings_apply_json("{\"vnc_pass\":\"\u043f\u0430\u0440\"}", err, sizeof(err)) ==
          ESP_ERR_INVALID_ARG);
    CHECK(strstr(err, "printable ASCII") != NULL);
    CHECK(kvm_setting_set_str("vnc_pass", "tab\there") == ESP_ERR_INVALID_ARG);
    CHECK(strcmp(kvm_setting_str("vnc_pass"), "Pa$s 9~") == 0);
}

/* The username changes only through the password call (#121): a settings
 * save may repeat it, not change it, and the rest of that save is not written. */
static void username_needs_password(void)
{
    char err[160] = "";
    const char *was = kvm_setting_str("sec_user");
    char body[96];
    snprintf(body, sizeof(body), "{\"sec_user\":\"%s\"}", was);
    CHECK(kvm_settings_apply_json(body, err, sizeof(err)) == ESP_OK);
    CHECK(kvm_settings_apply_json("{\"usb_pad\":3,\"sec_user\":\"mallory\"}", err, sizeof(err)) ==
          ESP_ERR_INVALID_ARG);
    CHECK(strstr(err, "current password") != NULL);
    CHECK(strcmp(kvm_setting_str("sec_user"), was) == 0);
    CHECK(kvm_setting_int("usb_pad") != 3);
    CHECK(kvm_setting_set_str("sec_user", "owner") == ESP_OK); /* what the password call does */
    CHECK(strcmp(kvm_setting_str("sec_user"), "owner") == 0);
}

static bool ends_with(const char *s, const char *tail)
{
    const size_t n = strlen(s), t = strlen(tail);
    return n >= t && strcmp(s + n - t, tail) == 0;
}

/* A request's refusal, with the reason in err. */
static bool refused(const char *body, char *err, size_t cap)
{
    /* Either wording: turning the network on names the profile to change, a
     * change with the network on names the network. */
    return kvm_settings_apply_json(body, err, cap) == ESP_ERR_INVALID_ARG &&
           (strstr(err, "USB network does not fit") != NULL ||
            strstr(err, "take the whole USB port") != NULL);
}

/* With the USB network on, Default may not leave it out, but other profiles
 * may: while one with the old BIOS keyboard or a pad-only gamepad is active,
 * the network is left out of the port, and it comes back with the next one. */
static void usb_net_room(void)
{
    /* The size the web server gives: the reason must arrive whole. */
    char err[KVM_SETTINGS_ERR_LEN] = "";
    bool reboot = false;
    uint8_t id = 0;
    CHECK(kvm_settings_apply_json("{\"usb_legacy\":true}", err, sizeof(err)) == ESP_OK);
    CHECK(refused("{\"usb_net\":true}", err, sizeof(err)));
    /* Turning the network on, Default is what to change. */
    CHECK(strstr(err, "Default") != NULL);
    CHECK(ends_with(err, "then turn the USB network on."));
    CHECK(kvm_settings_apply_json("{\"usb_legacy\":false,\"usb_net\":true}", err, sizeof(err)) ==
          ESP_OK);

    /* Default itself: refused while the network is on. */
    CHECK(refused("{\"usb_legacy\":true}", err, sizeof(err)));
    CHECK(refused("{\"usb_pad\":2}", err, sizeof(err)));
    CHECK(ends_with(err, "pick that mode in another profile."));
    CHECK(kvm_setting_int("usb_pad") == 0);
    CHECK(kvm_settings_apply_json("{\"usb_pad\":3}", err, sizeof(err)) == ESP_OK);
    CHECK(kvm_settings_apply_json("{\"usb_pad\":0}", err, sizeof(err)) == ESP_OK);

    /* A pad-only profile is no blocker: made with the network on, and the
       network can be turned on with it saved. */
    CHECK(kvm_profiles_create("{\"from\":\"switch\",\"select\":false}", &id, &reboot, err,
                              sizeof(err)) == ESP_OK);
    char blocker[48] = "x";
    CHECK(!kvm_profiles_usb_net_blocker(blocker, sizeof(blocker)));
    CHECK(blocker[0] == '\0');
    CHECK(kvm_settings_apply_json("{\"usb_net\":false}", err, sizeof(err)) == ESP_OK);
    CHECK(kvm_settings_apply_json("{\"usb_net\":true}", err, sizeof(err)) == ESP_OK);

    /* A profile edited into the old BIOS keyboard, and a request while it is
       active, which goes into it: both fine. */
    id = create("{\"from\":\"empty\",\"name\":\"A name of the longest kind, 31!\",\"select\":false}", &reboot);
    char body[96];
    snprintf(body, sizeof(body), "{\"id\":%u,\"set\":{\"usb_legacy\":true}}", id);
    CHECK(kvm_profiles_update(body, &reboot, err, sizeof(err)) == ESP_OK);
    CHECK(kvm_profiles_select(id, true, &reboot) == ESP_OK);
    CHECK(kvm_settings_apply_json("{\"usb_pad\":4}", err, sizeof(err)) == ESP_OK);
    /* And the port it gives leaves the network out. */
    CHECK((kvm_usb_fns_from_settings(kvm_setting_int("usb_legacy"), kvm_setting_int("usb_pad"), 0, 0,
                                     0, false, kvm_setting_int("usb_net"), 0) &
           KVM_USB_FN_BIT(KVM_USB_FN_NET)) == 0);
    CHECK(kvm_profiles_select(KVM_PROFILE_DEFAULT, true, &reboot) == ESP_OK);
}

/* Default's own values keep the USB network off even while a custom profile
 * that hides them is active, and the console is told so. */
static void usb_net_default_blocks(void)
{
    char err[KVM_SETTINGS_ERR_LEN] = "";
    bool reboot = false;
    CHECK(kvm_settings_apply_json("{\"usb_legacy\":true}", err, sizeof(err)) == ESP_OK);
    const uint8_t id = create("{\"from\":\"empty\",\"name\":\"Modern\",\"select\":false}", &reboot);
    char body[96];
    snprintf(body, sizeof(body), "{\"id\":%u,\"set\":{\"usb_legacy\":false}}", id);
    CHECK(kvm_profiles_update(body, &reboot, err, sizeof(err)) == ESP_OK);
    CHECK(kvm_profiles_select(id, true, &reboot) == ESP_OK);
    CHECK(kvm_setting_int("usb_legacy") == 0);

    CHECK(refused("{\"usb_net\":true}", err, sizeof(err)));
    CHECK(strstr(err, "Default") != NULL);
    char blocker[48] = "";
    CHECK(kvm_profiles_usb_net_blocker(blocker, sizeof(blocker)));
    CHECK(strcmp(blocker, "Default") == 0);

    /* Default changed while it is not active: nothing blocks any more. */
    CHECK(kvm_profiles_select(KVM_PROFILE_DEFAULT, true, &reboot) == ESP_OK);
    CHECK(kvm_settings_apply_json("{\"usb_legacy\":false}", err, sizeof(err)) == ESP_OK);
    CHECK(kvm_profiles_select(id, true, &reboot) == ESP_OK);
    CHECK(!kvm_profiles_usb_net_blocker(blocker, sizeof(blocker)));
    CHECK(blocker[0] == '\0');
    CHECK(kvm_settings_apply_json("{\"usb_net\":true}", err, sizeof(err)) == ESP_OK);
}

/* What net_guard says: undoing the change on trial would turn the USB network on. */
static _Atomic bool s_restores;
static bool restores(void)
{
    return s_restores;
}

static bool held(esp_err_t res, const char *err)
{
    return res == ESP_ERR_INVALID_ARG && strstr(err, "need the USB network off for good") != NULL;
}

/* Turning the USB network off makes room only once that is settled: not in
 * the same save, and not while undoing a change on trial would turn it back
 * on and leave the device with the USB mode that leaves it out. */
static void usb_net_settled(void)
{
    char err[KVM_SETTINGS_ERR_LEN] = "";
    bool reboot = false;
    uint8_t id = 0;
    kvm_settings_usb_net_trial(restores);
    CHECK(kvm_settings_apply_json("{\"usb_net\":true}", err, sizeof(err)) == ESP_OK);

    CHECK(held(kvm_settings_apply_json("{\"usb_net\":false,\"usb_legacy\":true}", err,
                                       sizeof(err)),
               err));
    CHECK(held(kvm_settings_apply_json("{\"usb_net\":false,\"usb_pad\":2}", err, sizeof(err)),
               err));
    CHECK(kvm_setting_int("usb_net") == 1 && kvm_setting_int("usb_legacy") == 0);

    /* Off, with the change on trial. */
    CHECK(kvm_settings_apply_json("{\"usb_net\":false}", err, sizeof(err)) == ESP_OK);
    s_restores = true;
    CHECK(held(kvm_settings_apply_json("{\"usb_legacy\":true}", err, sizeof(err)), err));
    /* A profile is never held: it only leaves the network out while active. */
    CHECK(kvm_profiles_create("{\"from\":\"switch\",\"select\":false}", &id, &reboot, err,
                              sizeof(err)) == ESP_OK);
    CHECK(kvm_settings_apply_json("{\"usb_pad\":3}", err, sizeof(err)) == ESP_OK);

    /* Settled. */
    s_restores = false;
    CHECK(kvm_settings_apply_json("{\"usb_legacy\":true}", err, sizeof(err)) == ESP_OK);
    CHECK(kvm_profiles_create("{\"from\":\"switch\",\"select\":false}", &id, &reboot, err,
                              sizeof(err)) == ESP_OK);
    kvm_settings_usb_net_trial(NULL);
}

/* Default only, with the USB network, the old BIOS keyboard and the gamepad off. */
static void usb_slate(void)
{
    bool reboot = false;
    CHECK(kvm_profiles_select(KVM_PROFILE_DEFAULT, true, &reboot) == ESP_OK);
    for (int id = 1; id < 32; id++) {
        (void)kvm_profiles_delete((uint8_t)id, &reboot);
    }
    CHECK(kvm_setting_set_int("usb_net", 0) == ESP_OK);
    CHECK(kvm_setting_set_int("usb_legacy", 0) == ESP_OK);
    CHECK(kvm_setting_set_int("usb_pad", 0) == ESP_OK);
}

/*
 * A second task that acts in the middle of a write: started from a hook, it
 * runs until it is done or waits for a lock, and only then does the write go
 * on. A write that holds the settings until it is kept makes the task wait for
 * it, so the task goes after.
 */
static void (*s_other)(void);
static pthread_mutex_t s_ev_mu = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t s_ev_cv = PTHREAD_COND_INITIALIZER;
static bool s_other_done, s_other_waits;
static _Thread_local bool t_is_other;
static pthread_t s_other_thread;
static bool s_other_started;
/* The hook's call that starts it: 1 in the USB check, 2 in the login check. */
static int s_other_at = 1, s_hook_calls;
/* Start it at the next mutex let go of on this thread instead. */
static _Atomic bool s_at_give;

void stub_mutex_contended(void)
{
    if (t_is_other) {
        pthread_mutex_lock(&s_ev_mu);
        s_other_waits = true;
        pthread_cond_broadcast(&s_ev_cv);
        pthread_mutex_unlock(&s_ev_mu);
    }
}

static void *other_task(void *arg)
{
    (void)arg;
    t_is_other = true;
    s_other();
    pthread_mutex_lock(&s_ev_mu);
    s_other_done = true;
    pthread_cond_broadcast(&s_ev_cv);
    pthread_mutex_unlock(&s_ev_mu);
    return NULL;
}

static void start_other_now(void)
{
    s_other_started = true;
    s_other_done = s_other_waits = false;
    CHECK(pthread_create(&s_other_thread, NULL, other_task, NULL) == 0);
    struct timespec until;
    clock_gettime(CLOCK_REALTIME, &until);
    until.tv_sec += 10;
    pthread_mutex_lock(&s_ev_mu);
    int rc = 0;
    while (!s_other_done && !s_other_waits && rc == 0) {
        rc = pthread_cond_timedwait(&s_ev_cv, &s_ev_mu, &until);
    }
    CHECK(s_other_done || s_other_waits);
    pthread_mutex_unlock(&s_ev_mu);
}

/* Set while every state the store lets go of is checked for both VPNs on. */
static _Atomic int s_both_on;
static bool s_watch_gives;
/* Set to start the other task once a save has written the USB network on. */
static bool s_at_net_on;

void stub_mutex_given(void)
{
    static _Thread_local bool t_checking;
    if (t_checking) {
        return;
    }
    t_checking = true;
    if (s_watch_gives) {
        s_both_on += kvm_setting_int("wg_enable") && kvm_setting_int("ts_enable");
    }
    const bool net_on = !t_is_other && s_at_net_on && kvm_setting_int("usb_net") == 1;
    t_checking = false;
    if (!t_is_other && (s_at_give || net_on) && s_other && !s_other_started) {
        s_at_give = s_at_net_on = false;
        start_other_now();
    }
}

/* The trial hook: starts the other task at its turn, then says whether a
 * network change on trial would put the USB network back on. */
static bool start_other(void)
{
    if (s_other && !s_other_started && ++s_hook_calls == s_other_at) {
        start_other_now();
    }
    return s_restores;
}

/* Waits for the other task and checks that it ran. */
static void join_other(void)
{
    CHECK(s_other_started);
    if (s_other_started) {
        pthread_join(s_other_thread, NULL);
        CHECK(s_other_done);
    }
    s_other = NULL;
    s_other_started = false;
    s_other_at = 1;
    s_hook_calls = 0;
    s_at_give = false;
    kvm_settings_usb_net_trial(NULL);
}

/* A put-back that finishes while a save is being checked: it writes the USB
 * network back on, then lets go of the hold, as net_snap_put_back does. */
static void put_back(void)
{
    CHECK(kvm_setting_set_int("usb_net", 1) == ESP_OK);
    s_restores = false;
}

/* A put-back during the check cannot leave the network back on next to the
 * old BIOS keyboard. */
static void usb_net_put_back_race(void)
{
    char err[KVM_SETTINGS_ERR_LEN] = "";
    usb_slate();
    s_other = put_back;
    kvm_settings_usb_net_trial(start_other);
    s_restores = true;
    CHECK(kvm_settings_apply_json("{\"usb_legacy\":true}", err, sizeof(err)) != ESP_OK);
    join_other();
    CHECK(kvm_setting_int("usb_net") == 1 && kvm_setting_int("usb_legacy") == 0);
    CHECK(!s_restores);
    usb_slate();
}

/* Default's own USB network next to its own keyboard and gamepad modes. */
static bool default_usb_sound(void)
{
    return !settings_default_int("usb_net") ||
           kvm_usb_net_fits(settings_default_int("usb_legacy"), settings_default_int("usb_pad"));
}

static uint8_t s_switch_to;

static void select_switch_to(void)
{
    bool reboot = false;
    CHECK(kvm_profiles_select(s_switch_to, false, &reboot) == ESP_OK);
}

/* A profile picked while a save is checked: the save is weighed in Default,
 * which clears its pad-only gamepad, and must not be written half into the
 * new profile, leaving Default with the network and the gamepad together. */
static void save_across_switch(void)
{
    char err[KVM_SETTINGS_ERR_LEN] = "";
    bool reboot = false;
    usb_slate();
    CHECK(kvm_setting_set_int("usb_pad", 2) == ESP_OK);
    CHECK(kvm_profiles_create("{\"from\":\"empty\",\"select\":false}", &s_switch_to, &reboot,
                              err, sizeof(err)) == ESP_OK);
    s_other = select_switch_to;
    kvm_settings_usb_net_trial(start_other);
    CHECK(kvm_settings_apply_json("{\"usb_net\":true,\"usb_pad\":0}", err, sizeof(err)) ==
          ESP_OK);
    join_other();
    CHECK(kvm_profiles_active() == s_switch_to);
    CHECK(default_usb_sound());
    CHECK(settings_default_int("usb_pad") == 0);
    usb_slate();
}

/* The same switch, started between the save's two writes: it waits for the
 * second one too. */
static void switch_mid_save(void)
{
    char err[KVM_SETTINGS_ERR_LEN] = "";
    bool reboot = false;
    usb_slate();
    CHECK(kvm_setting_set_int("usb_pad", 2) == ESP_OK);
    CHECK(kvm_profiles_create("{\"from\":\"empty\",\"select\":false}", &s_switch_to, &reboot,
                              err, sizeof(err)) == ESP_OK);
    s_other = select_switch_to;
    s_at_net_on = true;
    CHECK(kvm_settings_apply_json("{\"usb_net\":true,\"usb_pad\":0}", err, sizeof(err)) ==
          ESP_OK);
    join_other();
    CHECK(kvm_profiles_active() == s_switch_to);
    CHECK(default_usb_sound());
    CHECK(settings_default_int("usb_pad") == 0);
    usb_slate();
}

static void save_pad_alone(void)
{
    char err[KVM_SETTINGS_ERR_LEN] = "";
    (void)kvm_settings_apply_json("{\"usb_pad\":2}", err, sizeof(err));
}

/* Two saves at once, each sound on its own: the second is weighed against
 * the first, not against what was there before either. */
static void saves_at_once(void)
{
    char err[KVM_SETTINGS_ERR_LEN] = "";
    usb_slate();
    s_other = save_pad_alone;
    s_other_at = 2; /* past the USB check, which has weighed the gamepad off */
    kvm_settings_usb_net_trial(start_other);
    CHECK(kvm_settings_apply_json("{\"usb_net\":true}", err, sizeof(err)) == ESP_OK);
    join_other();
    CHECK(default_usb_sound());
    CHECK(kvm_setting_int("usb_net") == 1 && kvm_setting_int("usb_pad") == 0);
    usb_slate();
}

/* A profile picked while a single value is being kept: the value stays in the
 * profile that was active when it was set. */
static void setter_across_switch(void)
{
    char err[KVM_SETTINGS_ERR_LEN] = "";
    bool reboot = false;
    uint8_t first = 0;
    usb_slate();
    CHECK(kvm_profiles_create("{\"from\":\"empty\"}", &first, &reboot, err, sizeof(err)) ==
          ESP_OK);
    CHECK(kvm_profiles_create("{\"from\":\"empty\",\"select\":false}", &s_switch_to, &reboot,
                              err, sizeof(err)) == ESP_OK);
    CHECK(kvm_profiles_active() == first);
    s_other = select_switch_to;
    s_at_give = true;
    CHECK(kvm_setting_set_int("usb_pad", 3) == ESP_OK);
    join_other();
    CHECK(kvm_profiles_active() == s_switch_to && kvm_setting_int("usb_pad") == 0);
    CHECK(kvm_profiles_select(first, false, &reboot) == ESP_OK);
    CHECK(kvm_setting_int("usb_pad") == 3);
    usb_slate();
}

/* The same for a string: a profile picked while the setter stores a value
 * waits for it, so the value lands in the profile it was set in. */
static void str_setter_across_switch(void)
{
    char err[KVM_SETTINGS_ERR_LEN] = "";
    bool reboot = false;
    uint8_t first = 0;
    CHECK(kvm_profiles_create("{\"from\":\"empty\"}", &first, &reboot, err, sizeof(err)) ==
          ESP_OK);
    CHECK(kvm_profiles_create("{\"from\":\"empty\",\"select\":false}", &s_switch_to, &reboot,
                              err, sizeof(err)) == ESP_OK);
    CHECK(kvm_profiles_active() == first);
    s_other = select_switch_to;
    s_at_give = true;
    CHECK(kvm_setting_set_str("ui_hidden", "serial") == ESP_OK);
    join_other();
    CHECK(kvm_profiles_active() == s_switch_to && strcmp(kvm_setting_str("ui_hidden"), "") == 0);
    CHECK(kvm_profiles_select(first, false, &reboot) == ESP_OK);
    CHECK(strcmp(kvm_setting_str("ui_hidden"), "serial") == 0);
}

/* One WireGuard stack: a save that turns both on is refused, and one that
 * turns one on leaves the other to main.c to turn off. */
static void both_vpns(void)
{
    char err[KVM_SETTINGS_ERR_LEN] = "";
    CHECK(kvm_settings_apply_json("{\"wg_enable\":true,\"ts_enable\":true}", err, sizeof(err)) ==
          ESP_ERR_INVALID_ARG);
    CHECK(strstr(err, "WireGuard and Tailscale") != NULL);
    CHECK(kvm_settings_apply_json("{\"wg_enable\":1,\"ts_enable\":1}", err, sizeof(err)) ==
          ESP_ERR_INVALID_ARG);
    CHECK(kvm_setting_int("wg_enable") == 0 && kvm_setting_int("ts_enable") == 0);
    CHECK(kvm_settings_apply_json("{\"wg_enable\":false,\"ts_enable\":true}", err, sizeof(err)) ==
          ESP_OK);
    CHECK(kvm_setting_int("ts_enable") == 1);
}

/* What each VPN key's subscriber sees: never both VPNs stored as on. */
static _Atomic int s_wg_told, s_ts_told;
static char s_told[96];

static void vpn_watch(const char *key, void *user)
{
    (void)user;
    s_wg_told += strcmp(key, "wg_enable") == 0;
    s_ts_told += strcmp(key, "ts_enable") == 0;
    if (strlen(s_told) + strlen(key) + 2 < sizeof(s_told)) {
        strcat(s_told, s_told[0] ? "," : "");
        strcat(s_told, key);
    }
    if ((strncmp(key, "wg_", 3) == 0 || strncmp(key, "ts_", 3) == 0) &&
        kvm_setting_int("wg_enable") && kvm_setting_int("ts_enable")) {
        s_both_on++;
    }
}

/* A save that hands the shared WireGuard stack over without naming the one
 * giving it up: that one is off before the other is on, for anyone reading
 * the settings meanwhile, and it is told after the keys the save names. */
static void vpn_handover(void)
{
    char err[KVM_SETTINGS_ERR_LEN] = "";
    CHECK(kvm_settings_subscribe(vpn_watch, NULL) == ESP_OK);
    CHECK(kvm_setting_set_int("wg_enable", 1) == ESP_OK);
    s_watch_gives = true;
    s_wg_told = s_ts_told = 0;
    s_told[0] = '\0';
    CHECK(kvm_settings_apply_json("{\"ts_hostname\":\"new-host\",\"ts_enable\":true}", err,
                                  sizeof(err)) == ESP_OK);
    CHECK(kvm_setting_int("ts_enable") == 1 && kvm_setting_int("wg_enable") == 0);
    CHECK(strcmp(s_told, "ts_hostname,ts_enable,wg_enable") == 0);

    s_wg_told = s_ts_told = 0;
    CHECK(kvm_settings_apply_json("{\"wg_address\":\"192.0.2.2/32\",\"wg_enable\":1}", err,
                                  sizeof(err)) == ESP_OK);
    CHECK(kvm_setting_int("wg_enable") == 1 && kvm_setting_int("ts_enable") == 0);
    CHECK(s_wg_told == 1 && s_ts_told == 1);

    /* Naming the one it turns off after the one it turns on. */
    s_wg_told = s_ts_told = 0;
    CHECK(kvm_settings_apply_json("{\"ts_enable\":true,\"wg_enable\":false}", err,
                                  sizeof(err)) == ESP_OK);
    CHECK(kvm_setting_int("ts_enable") == 1 && kvm_setting_int("wg_enable") == 0);
    CHECK(s_wg_told == 1 && s_ts_told == 1);

    s_wg_told = s_ts_told = 0;
    CHECK(kvm_setting_set_int("wg_enable", 1) == ESP_OK);
    CHECK(kvm_setting_int("wg_enable") == 1 && kvm_setting_int("ts_enable") == 0);
    CHECK(s_wg_told == 1 && s_ts_told == 1);

    /* Turning one off leaves the other as it is. */
    s_wg_told = s_ts_told = 0;
    CHECK(kvm_setting_set_int("wg_enable", 0) == ESP_OK);
    CHECK(kvm_setting_int("wg_enable") == 0 && kvm_setting_int("ts_enable") == 0);
    CHECK(s_wg_told == 1 && s_ts_told == 0);
    s_watch_gives = false;
    CHECK(s_both_on == 0);
}

int main(void)
{
    fake_nvs_clear();
    int bad = 0;
    bad += run(fresh);
    bad += run(deck);
    bad += run(deck_again);
    bad += run(delete_and_select);
    bad += run(pick);
    bad += run(auto_pick);
    bad += run(reset);
    bad += run(after_reset);
    bad += run(asks);
    bad += run(asks_after);
    seed_old_table();
    bad += run(release_row);
    bad += run(release_row_again);
    bad += run(ascii_only);
    bad += run(username_needs_password);
    fake_nvs_clear();
    bad += run(usb_net_room);
    fake_nvs_clear();
    bad += run(usb_net_default_blocks);
    fake_nvs_clear();
    bad += run(usb_net_settled);
    bad += run(usb_net_put_back_race);
    bad += run(save_across_switch);
    bad += run(switch_mid_save);
    bad += run(saves_at_once);
    bad += run(setter_across_switch);
    bad += run(str_setter_across_switch);
    bad += run(both_vpns);
    bad += run(vpn_handover);
    if (bad) {
        printf("profiles: %d phase(s) failed\n", bad);
        return 1;
    }
    printf("profiles: all passed\n");
    return 0;
}
