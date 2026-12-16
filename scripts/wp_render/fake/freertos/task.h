#pragma once
/*
 * fake/freertos/task.h — host harness shim for <freertos/task.h>.
 * xTaskCreate does NOT spawn a host thread: it RECORDS the creation
 * (name, stack words, priority, entry fn) so the harness can assert the
 * real firmware spawns exactly the expected "gltf_wp" task, then the
 * harness driver itself ticks the task's loop body deterministically.
 *
 * SPDX-License-Identifier: GPL-3.0
 */
#include <stdint.h>
#include "FreeRTOS.h"

typedef void *TaskHandle_t;
typedef void (*TaskFunction_t)(void *);

#define tskIDLE_PRIORITY 0

/* Recorded task creations (harness-owned state). */
typedef struct {
    TaskFunction_t fn;
    const char *name;
    uint32_t stack_words;
    UBaseType_t prio;
} wp_task_rec_t;
extern wp_task_rec_t wp_host_tasks[8];
extern int wp_host_task_count;

BaseType_t xTaskCreate(TaskFunction_t fn, const char *name,
                        uint32_t stack_words, void *arg,
                        UBaseType_t prio, TaskHandle_t *out);
void vTaskDelay(TickType_t ticks);
