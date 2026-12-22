#pragma once
#include "FreeRTOS.h"
typedef struct fs_mutex *SemaphoreHandle_t;
SemaphoreHandle_t xSemaphoreCreateMutex(void);
BaseType_t xSemaphoreTake(SemaphoreHandle_t m, TickType_t timeout);
BaseType_t xSemaphoreGive(SemaphoreHandle_t m);
void *xSemaphoreCreateMutexPubImpl(void);
int xSemaphoreTakePubImpl(void *m, uint32_t to);
int xSemaphoreGivePubImpl(void *m);
#define xSemaphoreCreateMutex() ((SemaphoreHandle_t)xSemaphoreCreateMutexPubImpl())
#define xSemaphoreTake(m, to) xSemaphoreTakePubImpl((void *)(m), (to))
#define xSemaphoreGive(m) xSemaphoreGivePubImpl((void *)(m))
void vSemaphoreDelete(SemaphoreHandle_t m);
