#pragma once
#include "FreeRTOS.h"
typedef void *TaskHandle_t;
/* main/sensors_sim.c's GPS pump loop calls vTaskDelay (the task is
 * never spawned on the host — but the call must link). The host no-op
 * definition lives in sim_hw_host_stub.c. */
void vTaskDelay(TickType_t ticks);
