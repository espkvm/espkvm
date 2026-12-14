/*
 * SPDX-FileCopyrightText: 2026 Evgenij Spitsyn and ESP-KVM contributors
 * SPDX-License-Identifier: Apache-2.0
 *
 * The MCP protocol on /mcp (mcp_rpc.h). The tools and their texts follow the
 * espkvm-mcp bridge, so a model sees the same thing either way.
 */
#include "mcp_rpc.h"

#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* Scope bits, as kvm_auth.h has them; repeated so this file needs no ESP-IDF. */
#define SCOPE_INPUT 0x01
#define SCOPE_POWER 0x02

#define XY "\"x\":{\"type\":\"number\",\"minimum\":0,\"maximum\":1,\"description\":\"0 at the left edge, 1 at the right\"}," \
           "\"y\":{\"type\":\"number\",\"minimum\":0,\"maximum\":1,\"description\":\"0 at the top, 1 at the bottom\"}"
#define NO_ARGS "{\"type\":\"object\",\"properties\":{}}"

const mcp_tool_t mcp_tools[] = {
    {"read_screen", 0,
     "What the target's screen says, as text. Works in a character mode: a BIOS setup, a boot "
     "loader, memtest, a Linux console. The characters are read from the grid the firmware draws "
     "them on, so the text is exact, or none is returned. Take a screenshot for anything "
     "graphical.",
     NO_ARGS},
    {"screenshot", 0,
     "A picture of the target's screen, as JPEG. For screens read_screen cannot read: a "
     "graphical UEFI setup, an installer, a desktop. Without arguments, the whole screen. With "
     "x, y, width and height, each a part of the screen from 0 to 1, only that area, at the "
     "screen's full resolution: take the whole screen first, then an area to read small text.",
     "{\"type\":\"object\",\"properties\":{"
     "\"x\":{\"type\":\"number\",\"minimum\":0,\"maximum\":1,\"description\":\"left edge of the area\"},"
     "\"y\":{\"type\":\"number\",\"minimum\":0,\"maximum\":1,\"description\":\"top edge of the area\"},"
     "\"width\":{\"type\":\"number\",\"minimum\":0,\"maximum\":1},"
     "\"height\":{\"type\":\"number\",\"minimum\":0,\"maximum\":1}}}"},
    {"wait_for_screen_text", 0,
     "Wait until the screen shows a piece of text, then return the screen. The reliable way to "
     "drive firmware: wait for the words on the menu rather than guess how long the machine "
     "takes. Returns as soon as it matches.",
     "{\"type\":\"object\",\"properties\":{"
     "\"contains\":{\"type\":\"string\",\"description\":\"text to wait for, matched ignoring case\"},"
     "\"timeout_seconds\":{\"type\":\"integer\",\"minimum\":1,\"maximum\":120,\"default\":30}},"
     "\"required\":[\"contains\"]}"},
    {"device_status", 0,
     "How the KVM and its target are doing: video mode, codec, firmware, temperature, device "
     "profile.",
     NO_ARGS},
    {"list_virtual_media", 0,
     "The USB drive the KVM gives the target: whether it is on, which image is in it, and the "
     "images to choose from (files on the microSD card, the rescue image in flash, an image at "
     "a URL).",
     NO_ARGS},
    {"select_virtual_media", SCOPE_INPUT,
     "Put an image in the target's USB drive, or take it out. A .iso shows up as a CD-ROM, "
     "other files as a disk. The target sees the new medium at once, as if a stick was swapped: "
     "restart it to boot from it.",
     "{\"type\":\"object\",\"properties\":{"
     "\"image\":{\"type\":\"string\",\"description\":\"a file name as list_virtual_media shows it, "
     "rescue for the rescue image, or none to take the medium out\"},"
     "\"url\":{\"type\":\"string\",\"description\":\"instead of image: an http:// or https:// link "
     "to an image, read as the target asks for it, without copying it. The server must answer "
     "Range requests\"}}}"},
    {"press_key", SCOPE_INPUT,
     "Press one key on the target, with modifiers held, then let go.",
     "{\"type\":\"object\",\"properties\":{"
     "\"key\":{\"type\":\"string\",\"description\":\"f2, del, enter, esc, up, pagedown, tab, a, 7, ...\"},"
     "\"modifiers\":{\"type\":\"array\",\"items\":{\"type\":\"string\",\"enum\":[\"ctrl\",\"shift\",\"alt\",\"gui\",\"altgr\"]}}},"
     "\"required\":[\"key\"]}"},
    {"type_text", SCOPE_INPUT,
     "Type text on the target, as a keyboard would. US layout characters; the target's own "
     "layout decides what lands.",
     "{\"type\":\"object\",\"properties\":{"
     "\"text\":{\"type\":\"string\",\"maxLength\":2000}},\"required\":[\"text\"]}"},
    {"click", SCOPE_INPUT,
     "Click somewhere on the target's screen.",
     "{\"type\":\"object\",\"properties\":{" XY ","
     "\"button\":{\"type\":\"string\",\"enum\":[\"left\",\"right\",\"middle\"],\"default\":\"left\"}},"
     "\"required\":[\"x\",\"y\"]}"},
    {"move_pointer", SCOPE_INPUT,
     "Move the target's pointer without clicking.",
     "{\"type\":\"object\",\"properties\":{" XY "},\"required\":[\"x\",\"y\"]}"},
    {"select_profile", SCOPE_INPUT,
     "Switch the device profile: the pointer, gamepad and video settings kept for one target. "
     "Default is the settings shared by every target.",
     "{\"type\":\"object\",\"properties\":{"
     "\"profile\":{\"type\":\"string\",\"description\":\"a profile's name, as device_status shows it\"}},"
     "\"required\":[\"profile\"]}"},
    {"power", SCOPE_POWER,
     "Power the target: click taps the power button, hold holds it for a hard power off, reset "
     "taps reset, wake sends Wake-on-LAN. These can lose unsaved work: say what you are about to "
     "do first.",
     "{\"type\":\"object\",\"properties\":{"
     "\"action\":{\"type\":\"string\",\"enum\":[\"click\",\"hold\",\"reset\",\"wake\"]}},"
     "\"required\":[\"action\"]}"},
};
const int mcp_tool_count = sizeof(mcp_tools) / sizeof(mcp_tools[0]);

/* Newest first. An unknown one asked for gets the newest. */
static const char *const k_versions[] = {"2025-06-18", "2025-03-26", "2024-11-05"};

static const char k_instructions[] =
    "An ESP-KVM: the keyboard, mouse and screen of another machine, reachable even when that "
    "machine has no operating system running. Read the screen with read_screen: exact text on a "
    "BIOS, boot loader or console. When the screen is a picture, use screenshot.";

/* The envelope, with @p result or @p error added by the caller. */
static cJSON *envelope(const cJSON *id)
{
    cJSON *o = cJSON_CreateObject();
    if (!o) {
        return NULL;
    }
    cJSON_AddStringToObject(o, "jsonrpc", "2.0");
    cJSON_AddItemToObject(o, "id", id ? cJSON_Duplicate(id, true) : cJSON_CreateNull());
    return o;
}

static char *print_owned(cJSON *o)
{
    char *s = o ? cJSON_PrintUnformatted(o) : NULL;
    cJSON_Delete(o);
    return s;
}

static char *error_reply(const cJSON *id, int code, const char *message)
{
    cJSON *o = envelope(id);
    cJSON *e = cJSON_CreateObject();
    if (!o || !e) {
        cJSON_Delete(o);
        cJSON_Delete(e);
        return NULL;
    }
    cJSON_AddNumberToObject(e, "code", code);
    cJSON_AddStringToObject(e, "message", message);
    cJSON_AddItemToObject(o, "error", e);
    return print_owned(o);
}

static char *result_reply(const cJSON *id, cJSON *result)
{
    cJSON *o = envelope(id);
    if (!o || !result) {
        cJSON_Delete(o);
        cJSON_Delete(result);
        return NULL;
    }
    cJSON_AddItemToObject(o, "result", result);
    return print_owned(o);
}

static cJSON *initialize_result(const cJSON *params, const char *version)
{
    const cJSON *want = params ? cJSON_GetObjectItemCaseSensitive(params, "protocolVersion") : NULL;
    const char *use = k_versions[0];
    if (cJSON_IsString(want)) {
        for (size_t i = 0; i < sizeof(k_versions) / sizeof(k_versions[0]); i++) {
            if (strcmp(want->valuestring, k_versions[i]) == 0) {
                use = k_versions[i];
            }
        }
    }
    cJSON *r = cJSON_CreateObject();
    cJSON *caps = cJSON_CreateObject();
    cJSON *tools = cJSON_CreateObject();
    cJSON *info = cJSON_CreateObject();
    if (!r || !caps || !tools || !info) {
        cJSON_Delete(r);
        cJSON_Delete(caps);
        cJSON_Delete(tools);
        cJSON_Delete(info);
        return NULL;
    }
    cJSON_AddStringToObject(r, "protocolVersion", use);
    cJSON_AddItemToObject(caps, "tools", tools);
    cJSON_AddItemToObject(r, "capabilities", caps);
    cJSON_AddStringToObject(info, "name", "espkvm");
    cJSON_AddStringToObject(info, "version", version ? version : "");
    cJSON_AddItemToObject(r, "serverInfo", info);
    cJSON_AddStringToObject(r, "instructions", k_instructions);
    return r;
}

static cJSON *tools_list(uint8_t scopes)
{
    cJSON *r = cJSON_CreateObject();
    cJSON *list = cJSON_AddArrayToObject(r, "tools");
    if (!r || !list) {
        cJSON_Delete(r);
        return NULL;
    }
    for (int i = 0; i < mcp_tool_count; i++) {
        const mcp_tool_t *t = &mcp_tools[i];
        if ((t->scope & scopes) != t->scope) {
            continue;
        }
        cJSON *o = cJSON_CreateObject();
        cJSON *schema = cJSON_Parse(t->schema);
        if (!o || !schema) {
            cJSON_Delete(o);
            cJSON_Delete(schema);
            cJSON_Delete(r);
            return NULL;
        }
        cJSON_AddStringToObject(o, "name", t->name);
        cJSON_AddStringToObject(o, "description", t->description);
        cJSON_AddItemToObject(o, "inputSchema", schema);
        cJSON_AddItemToArray(list, o);
    }
    return r;
}

void mcp_take(const char *body, uint8_t scopes, const char *version, mcp_step_t *out)
{
    memset(out, 0, sizeof(*out));
    out->kind = MCP_REPLY;
    cJSON *msg = body ? cJSON_Parse(body) : NULL;
    if (!msg) {
        out->reply = error_reply(NULL, -32700, "parse error");
        return;
    }
    const cJSON *id = cJSON_GetObjectItemCaseSensitive(msg, "id");
    const cJSON *method = cJSON_GetObjectItemCaseSensitive(msg, "method");
    const cJSON *jv = cJSON_GetObjectItemCaseSensitive(msg, "jsonrpc");
    if (!cJSON_IsObject(msg) || !cJSON_IsString(jv) || strcmp(jv->valuestring, "2.0") != 0) {
        out->reply = error_reply(NULL, -32600, "not a JSON-RPC 2.0 message");
        cJSON_Delete(msg);
        return;
    }
    if (!cJSON_IsString(method)) {
        /* A response from the client (we never ask it anything) or junk. */
        out->kind = MCP_NONE;
        cJSON_Delete(msg);
        return;
    }
    if (!id || cJSON_IsNull(id)) {
        out->kind = MCP_NONE; /* a notification: notifications/initialized and the like */
        cJSON_Delete(msg);
        return;
    }
    const cJSON *params = cJSON_GetObjectItemCaseSensitive(msg, "params");
    const char *m = method->valuestring;
    if (strcmp(m, "initialize") == 0) {
        out->reply = result_reply(id, initialize_result(params, version));
    } else if (strcmp(m, "ping") == 0) {
        out->reply = result_reply(id, cJSON_CreateObject());
    } else if (strcmp(m, "tools/list") == 0) {
        out->reply = result_reply(id, tools_list(scopes));
    } else if (strcmp(m, "tools/call") == 0) {
        const cJSON *name = params ? cJSON_GetObjectItemCaseSensitive(params, "name") : NULL;
        const cJSON *args = params ? cJSON_GetObjectItemCaseSensitive(params, "arguments") : NULL;
        const mcp_tool_t *tool = NULL;
        for (int i = 0; cJSON_IsString(name) && i < mcp_tool_count; i++) {
            if (strcmp(mcp_tools[i].name, name->valuestring) == 0) {
                tool = &mcp_tools[i];
            }
        }
        if (!tool) {
            out->reply = error_reply(id, -32602, "unknown tool");
        } else if ((tool->scope & scopes) != tool->scope) {
            /* The same answer as a tool that does not exist: it is not listed for this caller. */
            out->reply = error_reply(id, -32602, "unknown tool");
        } else if (args && !cJSON_IsObject(args)) {
            out->reply = error_reply(id, -32602, "arguments must be an object");
        } else {
            if (!args) {
                cJSON_AddItemToObject((cJSON *)params, "arguments", cJSON_CreateObject());
                args = cJSON_GetObjectItemCaseSensitive(params, "arguments");
            }
            out->kind = MCP_CALL;
            out->tool = tool;
            out->msg = msg;
            out->id = id;
            out->args = args;
            return; /* msg is the caller's now */
        }
    } else {
        out->reply = error_reply(id, -32601, "method not found");
    }
    cJSON_Delete(msg);
}

void mcp_step_free(mcp_step_t *s)
{
    if (!s) {
        return;
    }
    free(s->reply);
    cJSON_Delete(s->msg);
    memset(s, 0, sizeof(*s));
}

char *mcp_text_result(const cJSON *id, const char *text, bool error)
{
    cJSON *r = cJSON_CreateObject();
    cJSON *content = cJSON_AddArrayToObject(r, "content");
    cJSON *item = cJSON_CreateObject();
    if (!r || !content || !item) {
        cJSON_Delete(r);
        cJSON_Delete(item);
        return NULL;
    }
    cJSON_AddStringToObject(item, "type", "text");
    cJSON_AddStringToObject(item, "text", text ? text : "");
    cJSON_AddItemToArray(content, item);
    if (error) {
        cJSON_AddTrueToObject(r, "isError");
    }
    return result_reply(id, r);
}

char *mcp_image_result_head(const cJSON *id, const char *mime)
{
    char *idj = id ? cJSON_PrintUnformatted(id) : NULL;
    const char *fmt = "{\"jsonrpc\":\"2.0\",\"id\":%s,\"result\":{\"content\":[{\"type\":\"image\","
                      "\"mimeType\":\"%s\",\"data\":\"";
    const size_t n = strlen(fmt) + (idj ? strlen(idj) : 4) + strlen(mime) + 1;
    char *out = malloc(n);
    if (out) {
        snprintf(out, n, fmt, idj ? idj : "null", mime);
    }
    free(idj);
    return out;
}

const char *mcp_image_result_tail(void)
{
    return "\"}]}}";
}

bool mcp_contains_nocase(const char *text, const char *want)
{
    if (!text || !want) {
        return false;
    }
    const size_t n = strlen(want);
    if (n == 0) {
        return true;
    }
    for (const char *p = text; *p; p++) {
        size_t i = 0;
        while (i < n && p[i] && tolower((unsigned char)p[i]) == tolower((unsigned char)want[i])) {
            i++;
        }
        if (i == n) {
            return true;
        }
    }
    return false;
}
