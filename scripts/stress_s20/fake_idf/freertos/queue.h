/* freertos/queue.h — stress_s20 host fake: a real byte-copied FIFO.
 *
 * xQueueReceive on an EMPTY queue never returns pdFALSE (that would
 * spin the real while(1) task loops forever on the host): it yields
 * via the fuel longjmp — so "drain the audio executor queue" is
 * literally running the real audio_alarm.c task body until it blocks.
 * SPDX-License-Identifier: GPL-3.0 */
#pragma once
#include "FreeRTOS.h"

#ifdef __cplusplus
extern "C" {
#endif

QueueHandle_t xQueueCreate(int depth, int elem_bytes);
BaseType_t xQueueSend(QueueHandle_t q, const void *item, TickType_t timeout);
BaseType_t xQueueReceive(QueueHandle_t q, void *out, TickType_t timeout);
int stress_queue_count(QueueHandle_t q);

#ifdef __cplusplus
}
#endif
