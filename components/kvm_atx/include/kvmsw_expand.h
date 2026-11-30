/*
 * SPDX-FileCopyrightText: 2026 Evgenij Spitsyn and ESP-KVM contributors
 * SPDX-License-Identifier: Apache-2.0
 */
#pragma once

#include <stddef.h>
#include <stdint.h>

/**
 * Turn a text command into the bytes to send for @p machine (from 0).
 * {n} is the machine from 1, {nn} the same in two digits, {n0} from 0.
 * \r \n \t \\ and \xHH are escapes, so a line ending is part of the text.
 * Returns the length, or -1 when it does not fit @p cap.
 */
int kvmsw_expand(const char *tmpl, int machine, uint8_t *out, size_t cap);
