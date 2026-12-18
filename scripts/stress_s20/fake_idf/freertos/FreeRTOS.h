/* freertos/FreeRTOS.h — stress_s20 host fake.
 *
 * COOPERATIVE SINGLE-THREAD MODEL: the real app's tasks (alarm engine
 * 1 Hz loop, audio executor loop, gltf_wp 2 fps render loop) run as
 * REAL code inside this harness, driven one iteration at a time by the
 * driver ("fuel"): the blocking primitives (vTaskDelay /
 * clock_time_wait_second / xQueueReceive on an empty queue) longjmp
 * back to the driver when the fuel is spent — the same trick the
 * wp_render harness uses to put every frame on an exact point of the
 * orbit, extended to the alarm/audio tasks.
 * SPDX-License-Identifier: GPL-3.0 */
#pragma once
#include <stdint.h>
#include <stddef.h>
#include <setjmp.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef int BaseType_t;
typedef unsigned int UBaseType_t;
typedef uint32_t TickType_t;
typedef void *TaskHandle_t;
typedef void *QueueHandle_t;
typedef void *SemaphoreHandle_t;

#define pdTRUE  1
#define pdFALSE 0
#define pdPASS  pdTRUE
#define pdFAIL  pdFALSE
#define portMAX_DELAY 0xFFFFFFFFu
#define pdMS_TO_TICKS(x) ((TickType_t)(x))
#define tskIDLE_PRIORITY ((UBaseType_t)0)

/* ---- cooperative fuel (implemented in stress_model_fake.c) ---------
 * vTaskDelay / clock_time_wait_second / xQueueReceive(empty) each
 * decrement g_task_fuel; at <= 0 they longjmp to g_task_jmp so the
 * driver regains control after exactly the requested number of
 * blocking points. */
extern jmp_buf g_task_jmp;
extern int g_task_fuel;
void stress_coop_yield(void);   /* the shared longjmp */

QueueHandle_t xQueueCreate(int depth, int elem_bytes);
BaseType_t xQueueSend(QueueHandle_t q, const void *item, TickType_t timeout);
BaseType_t xQueueReceive(QueueHandle_t q, void *out, TickType_t timeout);

/* spinlock shims (the gt911 sim branch uses portMUX around samples) */
typedef int portMUX_TYPE;
#define portMUX_INITIALIZER_UNLOCKED 0
static inline void portENTER_CRITICAL(portMUX_TYPE *m) { (void)m; }
static inline void portEXIT_CRITICAL(portMUX_TYPE *m) { (void)m; }

#ifdef __cplusplus
}
#endif
