#pragma once
/* freertos/FreeRTOS shim — plain (no virtual time: this selftest never
 * runs a task loop; only mutexes are actually exercised) */
#include <stdint.h>
#include <stdbool.h>
#include <stddef.h>

typedef uint32_t TickType_t;
typedef int BaseType_t;
typedef int UBaseType_t;

#define pdTRUE  1
#define pdFALSE 0
#define pdPASS  1
#define pdFAIL  0
#define portMAX_DELAY ((TickType_t)0xFFFFFFFFu)
#define pdMS_TO_TICKS(ms) ((TickType_t)(ms))
