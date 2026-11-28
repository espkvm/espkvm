/*
 * SPDX-FileCopyrightText: 2026 Evgenij Spitsyn and ESP-KVM contributors
 * SPDX-License-Identifier: Apache-2.0
 */
#pragma once

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

/**
 * A task that mostly waits, with its stack in the ESP32-P4's small, slow LP
 * RAM if it fits there, else in internal RAM as xTaskCreate would. The fast
 * main SRAM then stays for the stacks that compute (crypto, TLS) and for DMA.
 * Still internal RAM, so the task may write to flash. Never returns from it
 * or deletes itself.
 */
BaseType_t kvm_task_create_quiet(TaskFunction_t fn, const char *name, uint32_t stack, void *arg,
                                 UBaseType_t prio, TaskHandle_t *out);
