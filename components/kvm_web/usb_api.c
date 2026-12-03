/*
 * SPDX-FileCopyrightText: 2026 Evgenij Spitsyn and ESP-KVM contributors
 * SPDX-License-Identifier: Apache-2.0
 *
 * What is on the target's USB port, for the table in Settings, USB.
 *
 *   GET /api/v1/usb
 *
 *   {"inMax":7,"memMax":4096,
 *    "functions":["keyboard","mouse",...],   usb_budget.h order, bit = index
 *    "eps":[[1,0],[1,0],...],                IN and OUT endpoints of each
 *    "sets":[[0,276],[1,296],...],           IN endpoints and bytes for every
 *                                            mask, indexed by the mask
 *    "on":11,"leftOut":0,                    since boot
 *    "netHeld":false,                        a network change on trial would
 *                                            turn the USB network back on if
 *                                            undone: until it is kept, what
 *                                            leaves the network out is refused
 *    "netBlockedBy":"",                      "Default" when its old BIOS
 *                                            keyboard or pad-only gamepad
 *                                            leaves the USB network no room, so
 *                                            turning it on is refused; else ""
 *    "netProfileMayDrop":false}              a profile of one's own is active:
 *                                            its USB modes are not refused,
 *                                            they leave the network out
 *
 * The console weighs a change before it is made from "sets", so the FIFO math
 * stays in usb_budget.c only.
 */
#include <stdlib.h>

#include "cJSON.h"
#include "sdkconfig.h"

#include "kvm_auth.h"
#include "kvm_net_guard.h"
#include "kvm_profiles.h"
#include "usb_budget.h"
#include "usb_hid.h"
#include "web_priv.h"

static esp_err_t usb_get(httpd_req_t *req)
{
    if (!kvm_auth_check(req)) {
        return kvm_auth_challenge(req);
    }
    cJSON *root = cJSON_CreateObject();
    cJSON_AddNumberToObject(root, "inMax", KVM_USB_IN_EPS);
    cJSON_AddNumberToObject(root, "memMax", 4 * KVM_USB_FIFO_WORDS);
    cJSON *names = cJSON_AddArrayToObject(root, "functions");
    cJSON *eps = cJSON_AddArrayToObject(root, "eps");
    for (int f = 0; f < KVM_USB_FN_COUNT; f++) {
        cJSON_AddItemToArray(names, cJSON_CreateString(kvm_usb_fn_name((kvm_usb_fn_t)f)));
        int in, out;
        kvm_usb_fn_eps((kvm_usb_fn_t)f, &in, &out);
        const int pair[2] = {in, out};
        cJSON_AddItemToArray(eps, cJSON_CreateIntArray(pair, 2));
    }
    cJSON *sets = cJSON_AddArrayToObject(root, "sets");
    for (uint32_t m = 0; m < (1u << KVM_USB_FN_COUNT); m++) {
        kvm_usb_budget_t b;
        kvm_usb_budget(m, true, &b);
        const int pair[2] = {b.in_used, 4 * b.fifo_used};
        cJSON_AddItemToArray(sets, cJSON_CreateIntArray(pair, 2));
    }
    uint32_t on, left_out;
    usb_hid_functions(&on, &left_out);
    cJSON_AddNumberToObject(root, "on", on);
    cJSON_AddNumberToObject(root, "leftOut", left_out);
#if CONFIG_KVM_ENABLE_USB_NET
    /* Left out where the build has no USB network: nothing to hold or block. */
    cJSON_AddBoolToObject(root, "netHeld", kvm_net_guard_restores_usb_net());
    char blocker[48];
    (void)kvm_profiles_usb_net_blocker(blocker, sizeof(blocker));
    cJSON_AddStringToObject(root, "netBlockedBy", blocker);
    /* A profile of one's own is active: its old BIOS keyboard or pad-only
     * gamepad leaves the network out for that time, and is not refused. */
    cJSON_AddBoolToObject(root, "netProfileMayDrop", kvm_profiles_active() != KVM_PROFILE_DEFAULT);
#endif

    char *s = cJSON_PrintUnformatted(root);
    cJSON_Delete(root);
    if (!s) {
        return send_json_error(req, "500 Internal Server Error", "no memory");
    }
    httpd_resp_set_type(req, "application/json");
    const esp_err_t r = httpd_resp_sendstr(req, s);
    free(s);
    return r;
}

static const httpd_uri_t k_routes[] = {
    {.uri = "/api/v1/usb", .method = HTTP_GET, .handler = usb_get},
};

const httpd_uri_t *usb_api_routes(size_t *count)
{
    *count = sizeof(k_routes) / sizeof(k_routes[0]);
    return k_routes;
}
