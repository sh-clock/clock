#pragma once
#include "FreeRTOS.h"
typedef void *TaskHandle_t;
BaseType_t xTaskCreate(void (*fn)(void *), const char *name, int stack,
                       void *arg, int prio, TaskHandle_t *h);
void vTaskDelete(TaskHandle_t h);
BaseType_t xTaskCreatePubImpl(void (*fn)(void *), const char *name, int stack, void *arg, int prio, void **h);
void vTaskDelayPubImpl(uint32_t ms);
#define xTaskCreate(fn, name, stack, arg, prio, h) xTaskCreatePubImpl((fn),(name),(stack),(arg),(prio),(h))
