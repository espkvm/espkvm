/*
 * SPDX-FileCopyrightText: 2026 Evgenij Spitsyn and ESP-KVM contributors
 * SPDX-License-Identifier: Apache-2.0
 *
 * The MCP protocol on /mcp (mcp_rpc.c), on a host: what each message gets back,
 * and that a tool the caller may not use is neither listed nor run.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "mcp_rpc.h"

static int failures;
#define CHECK(c, what)                                                                             \
    do {                                                                                           \
        if (!(c)) {                                                                                \
            printf("FAIL %s\n", what);                                                             \
            failures++;                                                                            \
        }                                                                                          \
    } while (0)

static cJSON *take(const char *body, unsigned scopes, mcp_step_t *s)
{
    mcp_take(body, (uint8_t)scopes, "v.test", s);
    return s->kind == MCP_REPLY && s->reply ? cJSON_Parse(s->reply) : NULL;
}

static int listed(cJSON *r, const char *name)
{
    const cJSON *t;
    cJSON_ArrayForEach(t, cJSON_GetObjectItem(cJSON_GetObjectItem(r, "result"), "tools"))
    {
        if (strcmp(cJSON_GetObjectItem(t, "name")->valuestring, name) == 0) {
            return 1;
        }
    }
    return 0;
}

int main(void)
{
    mcp_step_t s;
    cJSON *r;

    r = take("{\"jsonrpc\":\"2.0\",\"id\":1,\"method\":\"initialize\",\"params\":{\"protocolVersion\":\"2025-03-26\"}}", 0, &s);
    CHECK(r && strcmp(cJSON_GetObjectItem(cJSON_GetObjectItem(r, "result"), "protocolVersion")->valuestring, "2025-03-26") == 0,
          "initialize keeps a version it knows");
    CHECK(r && cJSON_GetObjectItem(cJSON_GetObjectItem(cJSON_GetObjectItem(r, "result"), "capabilities"), "tools"),
          "initialize offers tools");
    cJSON_Delete(r);
    mcp_step_free(&s);

    r = take("{\"jsonrpc\":\"2.0\",\"id\":\"a\",\"method\":\"initialize\",\"params\":{\"protocolVersion\":\"1999-01-01\"}}", 0, &s);
    CHECK(r && strcmp(cJSON_GetObjectItem(cJSON_GetObjectItem(r, "result"), "protocolVersion")->valuestring, "2025-06-18") == 0,
          "an unknown version gets the newest");
    CHECK(r && strcmp(cJSON_GetObjectItem(r, "id")->valuestring, "a") == 0, "a string id comes back");
    cJSON_Delete(r);
    mcp_step_free(&s);

    take("{\"jsonrpc\":\"2.0\",\"method\":\"notifications/initialized\"}", 0, &s);
    CHECK(s.kind == MCP_NONE, "a notification gets no answer");
    mcp_step_free(&s);

    r = take("{nope", 0, &s);
    CHECK(r && cJSON_GetObjectItem(cJSON_GetObjectItem(r, "error"), "code")->valueint == -32700, "parse error");
    cJSON_Delete(r);
    mcp_step_free(&s);

    r = take("{\"jsonrpc\":\"2.0\",\"id\":2,\"method\":\"resources/list\"}", 0, &s);
    CHECK(r && cJSON_GetObjectItem(cJSON_GetObjectItem(r, "error"), "code")->valueint == -32601, "unknown method");
    cJSON_Delete(r);
    mcp_step_free(&s);

    r = take("{\"jsonrpc\":\"2.0\",\"id\":3,\"method\":\"tools/list\"}", 0, &s);
    CHECK(r && listed(r, "read_screen") && listed(r, "screenshot"), "reading tools are always listed");
    CHECK(r && !listed(r, "press_key") && !listed(r, "power") && listed(r, "list_virtual_media") &&
              !listed(r, "select_virtual_media"),
          "no input or power without the scope");
    cJSON_Delete(r);
    mcp_step_free(&s);

    r = take("{\"jsonrpc\":\"2.0\",\"id\":4,\"method\":\"tools/list\"}", 1, &s);
    CHECK(r && listed(r, "press_key") && listed(r, "type_text") && listed(r, "select_virtual_media") &&
              !listed(r, "power"),
          "input scope");
    cJSON_Delete(r);
    mcp_step_free(&s);

    r = take("{\"jsonrpc\":\"2.0\",\"id\":5,\"method\":\"tools/call\",\"params\":{\"name\":\"power\",\"arguments\":{\"action\":\"hold\"}}}", 1, &s);
    CHECK(s.kind == MCP_REPLY && r && cJSON_GetObjectItem(r, "error"), "power refused without its scope");
    cJSON_Delete(r);
    mcp_step_free(&s);

    take("{\"jsonrpc\":\"2.0\",\"id\":6,\"method\":\"tools/call\",\"params\":{\"name\":\"power\",\"arguments\":{\"action\":\"reset\"}}}", 3, &s);
    CHECK(s.kind == MCP_CALL && strcmp(s.tool->name, "power") == 0 &&
              strcmp(cJSON_GetObjectItem(s.args, "action")->valuestring, "reset") == 0,
          "power runs with its scope");
    mcp_step_free(&s);

    take("{\"jsonrpc\":\"2.0\",\"id\":7,\"method\":\"tools/call\",\"params\":{\"name\":\"read_screen\"}}", 0, &s);
    CHECK(s.kind == MCP_CALL && cJSON_IsObject(s.args), "missing arguments become an empty object");
    char *text = mcp_text_result(s.id, "hello", false);
    r = cJSON_Parse(text);
    CHECK(r && cJSON_GetObjectItem(r, "id")->valueint == 7 &&
              strcmp(cJSON_GetArrayItem(cJSON_GetObjectItem(cJSON_GetObjectItem(r, "result"), "content"), 0)
                         ->child->next->valuestring, "hello") == 0,
          "a text result");
    free(text);
    cJSON_Delete(r);
    char *head = mcp_image_result_head(s.id, "image/jpeg");
    size_t n = strlen(head) + 8 + strlen(mcp_image_result_tail()) + 1;
    char *img = malloc(n);
    snprintf(img, n, "%sAAECAw==%s", head, mcp_image_result_tail());
    r = cJSON_Parse(img);
    CHECK(r && strcmp(cJSON_GetObjectItem(cJSON_GetArrayItem(cJSON_GetObjectItem(cJSON_GetObjectItem(r, "result"), "content"), 0), "data")->valuestring, "AAECAw==") == 0,
          "an image result put together in pieces parses");
    free(head);
    free(img);
    cJSON_Delete(r);
    mcp_step_free(&s);

    r = take("{\"jsonrpc\":\"2.0\",\"id\":8,\"method\":\"tools/call\",\"params\":{\"name\":\"nope\"}}", 3, &s);
    CHECK(r && cJSON_GetObjectItem(r, "error"), "unknown tool");
    cJSON_Delete(r);
    mcp_step_free(&s);

    CHECK(mcp_contains_nocase("Press F2 to enter SETUP", "enter setup"), "contains ignores case");
    CHECK(!mcp_contains_nocase("Boot menu", "setup"), "contains says no");

    for (int i = 0; i < mcp_tool_count; i++) {
        cJSON *schema = cJSON_Parse(mcp_tools[i].schema);
        CHECK(schema != NULL, mcp_tools[i].name);
        cJSON_Delete(schema);
    }

    printf("mcp_rpc: %s\n", failures ? "FAILED" : "all passed");
    return failures != 0;
}
