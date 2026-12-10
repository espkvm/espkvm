/*
 * SPDX-FileCopyrightText: 2026 Evgenij Spitsyn and ESP-KVM contributors
 * SPDX-License-Identifier: Apache-2.0
 *
 * The MCP protocol on /mcp, without the HTTP server or the device: JSON-RPC
 * 2.0 in, JSON out, and the list of tools with what each needs. Plain C over
 * cJSON, so it is tested on a host (test/test_mcp_rpc.c). mcp_api.c does the
 * HTTP side and runs the tools.
 *
 * Streamable HTTP, the plain-JSON form: each POST carries one message and gets
 * one JSON answer, or 202 for a notification. No SSE stream and no session id,
 * which the spec leaves optional.
 */
#pragma once

#include <stdbool.h>
#include <stdint.h>

#include "cJSON.h"

/** What a tool needs, as the agent token's scope bits (kvm_auth.h). 0: reading. */
typedef struct {
    const char *name;
    uint8_t scope;
    const char *description;
    const char *schema; /* inputSchema, as JSON */
} mcp_tool_t;

extern const mcp_tool_t mcp_tools[];
extern const int mcp_tool_count;

typedef enum {
    MCP_REPLY,  /**< reply holds the answer to send */
    MCP_NONE,   /**< a notification: answer 202 with no body */
    MCP_CALL,   /**< tools/call for a known tool the caller may use: run it */
} mcp_kind_t;

typedef struct {
    mcp_kind_t kind;
    char *reply;          /* MCP_REPLY: malloc'd JSON */
    const mcp_tool_t *tool; /* MCP_CALL */
    cJSON *msg;           /* MCP_CALL: the request, owning id and arguments */
    const cJSON *id;      /* MCP_CALL: inside msg */
    const cJSON *args;    /* MCP_CALL: inside msg, an object (maybe empty) */
} mcp_step_t;

/**
 * Take one message. @p scopes are what the caller may do; a tool it may not
 * use is neither listed nor run. @p version is the firmware's, for serverInfo.
 * Free with mcp_step_free.
 */
void mcp_take(const char *body, uint8_t scopes, const char *version, mcp_step_t *out);
void mcp_step_free(mcp_step_t *s);

/** A tool's answer: text content, isError when @p error. Malloc'd JSON. */
char *mcp_text_result(const cJSON *id, const char *text, bool error);

/**
 * The opening and closing of an answer with one image, for a caller that
 * writes the base64 in between itself (a screenshot is too big to build in
 * one piece). Malloc'd.
 */
char *mcp_image_result_head(const cJSON *id, const char *mime);
const char *mcp_image_result_tail(void);

/** "Is @p want in @p text", ignoring ASCII case. */
bool mcp_contains_nocase(const char *text, const char *want);
