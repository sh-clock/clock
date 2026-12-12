#pragma once
#include <stdint.h>
typedef uint32_t TickType_t;
typedef int BaseType_t;
#define pdTRUE 1
#define pdFALSE 0
#define pdPASS 1
#define portMAX_DELAY UINT32_MAX
#define pdMS_TO_TICKS(x) (x)
static inline uint32_t xTaskGetTickCount(void) { return 0; }

typedef void *QueueHandle_t;
static inline int xQueueReceive(QueueHandle_t q, void *buf, uint32_t to) { (void)q;(void)buf;(void)to; return 0; }
