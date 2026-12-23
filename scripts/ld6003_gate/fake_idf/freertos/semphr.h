/* freertos/semphr.h — ld6003 host syntax gate fake (stub typedefs
 * only; clock_app.h includes it for the row-cache lock type).
 * SPDX-License-Identifier: GPL-3.0 */
#pragma once
#include "FreeRTOS.h"

#ifdef __cplusplus
extern "C" {
#endif

static inline SemaphoreHandle_t xSemaphoreCreateMutex(void) { return (void *)1; }
static inline int xSemaphoreTake(SemaphoreHandle_t s, TickType_t t) { (void)s; (void)t; return 1; }
static inline int xSemaphoreGive(SemaphoreHandle_t s) { (void)s; return 1; }

#ifdef __cplusplus
}
#endif
