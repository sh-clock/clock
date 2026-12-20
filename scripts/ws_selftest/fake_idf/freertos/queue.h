#pragma once
#include "FreeRTOS.h"
typedef struct fs_queue *QueueHandle_t;
QueueHandle_t xQueueCreate(int cap, int item_size);
BaseType_t xQueueSend(QueueHandle_t q, const void *item, TickType_t timeout);
BaseType_t xQueueReceive(QueueHandle_t q, void *out, TickType_t timeout);
fs_queue_t *xQueueCreatePubImpl(int cap, int item);
int xQueueSendPubImpl(fs_queue_t *q, const void *item);
int xQueueRecvPubImpl(fs_queue_t *q, void *out, uint32_t ms);
#define xQueueCreate(cap, item) xQueueCreatePubImpl((cap),(item))
#define xQueueSend(q, item, to) (xQueueSendPubImpl((q),(item)) ? pdTRUE : pdFALSE)
#define xQueueReceive(q, out, to) (xQueueRecvPubImpl((q),(out),(to)) ? pdTRUE : pdFALSE)
