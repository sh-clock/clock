/* freertos/task.h — ld6003 host syntax gate fake (stub typedefs only;
 * -fsyntax-only never calls these).
 * SPDX-License-Identifier: GPL-3.0 */
#pragma once
#include "FreeRTOS.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef void (*TaskFunction_t)(void *);
static inline void vTaskDelay(TickType_t ticks) { (void)ticks; }

#ifdef __cplusplus
}
#endif
