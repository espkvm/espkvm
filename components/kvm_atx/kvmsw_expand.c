/*
 * SPDX-FileCopyrightText: 2026 Evgenij Spitsyn and ESP-KVM contributors
 * SPDX-License-Identifier: Apache-2.0
 *
 * A KVM switch's text command, filled in for one machine. Plain C, so the host
 * test (test/run.sh) runs it too.
 */
#include "kvmsw_expand.h"

#include <stdio.h>
#include <string.h>

static int hexval(char c)
{
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

int kvmsw_expand(const char *tmpl, int machine, uint8_t *out, size_t cap)
{
    size_t n = 0;
    char num[12];
    for (const char *p = tmpl; p && *p;) {
        const char *put = NULL;
        size_t put_len = 1;
        uint8_t ch;
        if (strncmp(p, "{nn}", 4) == 0) {
            snprintf(num, sizeof(num), "%02d", machine + 1);
            put = num, put_len = strlen(num), p += 4;
        } else if (strncmp(p, "{n0}", 4) == 0) {
            snprintf(num, sizeof(num), "%d", machine);
            put = num, put_len = strlen(num), p += 4;
        } else if (strncmp(p, "{n}", 3) == 0) {
            snprintf(num, sizeof(num), "%d", machine + 1);
            put = num, put_len = strlen(num), p += 3;
        } else if (p[0] == '\\' && p[1]) {
            int hi, lo;
            switch (p[1]) {
            case 'r': ch = '\r', p += 2; break;
            case 'n': ch = '\n', p += 2; break;
            case 't': ch = '\t', p += 2; break;
            case 'x':
                hi = hexval(p[2]);
                lo = hi >= 0 ? hexval(p[3]) : -1;
                if (lo < 0) {
                    return -1;
                }
                ch = (uint8_t)(hi << 4 | lo), p += 4;
                break;
            default: ch = (uint8_t)p[1], p += 2; break; /* \\ and the like */
            }
            put = (const char *)&ch;
        } else {
            ch = (uint8_t)*p++;
            put = (const char *)&ch;
        }
        if (n + put_len > cap) {
            return -1;
        }
        memcpy(out + n, put, put_len);
        n += put_len;
    }
    return (int)n;
}
