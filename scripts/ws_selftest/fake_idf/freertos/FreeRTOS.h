/* FreeRTOS shim: virtual time — vTaskDelay and queue timeouts advance
 * nothing by themselves; the test's fs_pump() drives the clock. */
#pragma once
#include <stdint.h>
#include <stdbool.h>
#include <stddef.h>
#include "../fake_sched.h"
typedef uint32_t TickType_t;
typedef int BaseType_t;
#define pdTRUE 1
#define pdFALSE 0
#define pdPASS 1
#define pdMS_TO_TICKS(ms) ((TickType_t)(ms))
#define portMAX_DELAY ((TickType_t)0xFFFFFFFFu)
void vTaskDelay(TickType_t ticks);
