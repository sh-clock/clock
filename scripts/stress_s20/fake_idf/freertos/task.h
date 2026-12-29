/* freertos/task.h — stress_s20 host fake: task creation is RECORDED
 * (name -> entry fn) and never scheduled; the driver invokes the
 * recorded entry points with fuel (see FreeRTOS.h). vTaskDelay is the
 * fuel-consuming yield point.
 * SPDX-License-Identifier: GPL-3.0 */
#pragma once
#include "FreeRTOS.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef void (*TaskFunction_t)(void *);

/* recorded task registry (up to 8 — the app spawns alarm, alarm_audio,
 * gltf_wp and the harness may add none) */
typedef struct {
    TaskFunction_t fn;
    const char *name;
    uint32_t stack_words;
    UBaseType_t prio;
} stress_task_rec_t;
extern stress_task_rec_t g_task_reg[8];
extern int g_task_reg_n;

BaseType_t xTaskCreate(TaskFunction_t fn, const char *name,
                       uint32_t stack_words, void *arg,
                       UBaseType_t prio, TaskHandle_t *out);

/* one 500 ms render-tick / 1 s engine-tick boundary: consumes fuel,
 * longjmps back when spent. */
void vTaskDelay(TickType_t ticks);

/* driver helper: run the recorded task `name` for exactly `ticks`
 * blocking points (vTaskDelay/clock_time_wait_second calls). */
int stress_run_task(const char *name, int ticks);

/* S50: pps_time.c (compiled on host by pps_cap_test) also references
 * the task-notify API (the pump wakes tick waiters; wait_second
 * registers). Declarations only — the pps host test provides the
 * no-op bodies (the pump task is recorded, never run, there). */
void xTaskNotifyGive(TaskHandle_t t);
uint32_t ulTaskNotifyTake(BaseType_t clear_on_exit, TickType_t ticks);
TaskHandle_t xTaskGetCurrentTaskHandle(void);

#ifdef __cplusplus
}
#endif
