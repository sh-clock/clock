/* freertos/semphr.h — stress_s20 host fake: pass-through (single
 * driver thread; the real lock semantics exist to serialize the pump
 * task, which does not exist here). Same shape as the UI harness fake.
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
