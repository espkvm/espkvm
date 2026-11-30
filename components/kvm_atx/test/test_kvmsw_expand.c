/*
 * SPDX-FileCopyrightText: 2026 Evgenij Spitsyn and ESP-KVM contributors
 * SPDX-License-Identifier: Apache-2.0
 */
#include <stdio.h>
#include <string.h>

#include "kvmsw_expand.h"

static int fails;

static void check(const char *tmpl, int machine, const char *want, int want_len)
{
    uint8_t out[32];
    const int n = kvmsw_expand(tmpl, machine, out, sizeof(out));
    if (n != want_len || (n > 0 && memcmp(out, want, (size_t)n) != 0)) {
        printf("FAIL %s (machine %d): got %d bytes\n", tmpl, machine, n);
        fails++;
    }
}

int main(void)
{
    check("sw i{nn}\\r", 1, "sw i02\r", 7);
    check("{n}", 9, "10", 2);
    check("{n0}", 9, "9", 1);
    check("{nn}", 11, "12", 2);
    check("port {n}\\r\\n", 0, "port 1\r\n", 8);
    check("\\xAA\\xbb\\x03\\x01{n}", 0, "\xAA\xBB\x03\x01" "1", 5);
    check("a\\\\b\\t", 0, "a\\b\t", 4);
    check("", 0, "", 0);
    check("{x}", 0, "{x}", 3);
    check("\\x4", 0, "", -1);                       /* half a byte */
    check("0123456789012345678901234567890123", 0, "", -1); /* too long */
    if (fails) {
        return 1;
    }
    puts("kvmsw_expand: all passed");
    return 0;
}
