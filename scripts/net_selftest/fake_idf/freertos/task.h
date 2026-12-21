#pragma once
#include "FreeRTOS.h"
typedef void *TaskHandle_t;
BaseType_t xTaskCreate(void (*fn)(void *), const char *name, int stack,
                       void *arg, UBaseType_t prio, TaskHandle_t *h);
void vTaskDelete(TaskHandle_t h);
void vTaskDelay(TickType_t ticks);
