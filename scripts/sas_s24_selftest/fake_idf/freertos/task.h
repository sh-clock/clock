#pragma once
#include "../FreeRTOS.h"
typedef void *TaskHandle_t;
BaseType_t xTaskCreate(void (*fn)(void *), const char *name, int stack,
                       void *arg, int prio, TaskHandle_t *h);
void vTaskDelete(TaskHandle_t h);
