/*
 * SPDX-FileCopyrightText: 2026 Evgenij Spitsyn and ESP-KVM contributors
 * SPDX-License-Identifier: Apache-2.0
 *
 * A KVM switch told the machine by command, for kvm_atx.c: a TESmart over the
 * network, any switch with a serial control port, or a hotkey typed on the
 * keyboard. See kvmsw_remote.c.
 */
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "esp_err.h"

typedef struct {
    bool serial;     /**< over a UART, not TCP */
    bool keys;       /**< typed as a hotkey, cmd holds the chords */
    char host[64];   /**< TCP: the switch's address */
    int port;        /**< TCP: its port, 5000 for TESmart */
    int tx, rx;      /**< UART: the pins, rx -1 when only sending */
    uint32_t baud;   /**< UART speed */
    bool text;       /**< send cmd, not TESmart's bytes */
    char cmd[96];    /**< text or keys: the select command, see kvmsw_expand() */
    int ports;       /**< machines on the switch */
} kvmsw_remote_cfg_t;

/** Who types a hotkey: presses @p chords, false when it could not. */
typedef bool (*kvmsw_keys_fn)(const char *chords);
void kvmsw_remote_set_keys(kvmsw_keys_fn fn);

/** Start, change or stop (@p cfg NULL) talking to the switch. */
esp_err_t kvmsw_remote_apply(const kvmsw_remote_cfg_t *cfg);

/** @p machine from 0, or -1 while it is not known. */
void kvmsw_remote_status(int *machine, bool *busy, bool *error);

/** Ask for @p machine (from 0). Returns at once. */
esp_err_t kvmsw_remote_select(int machine);
