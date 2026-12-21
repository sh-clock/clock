#pragma once
#include "FreeRTOS.h"
typedef uint32_t EventBits_t;
typedef struct fs_event_group *EventGroupHandle_t;
#define BIT0 (1u << 0)
#define BIT1 (1u << 1)
EventGroupHandle_t xEventGroupCreate(void);
EventBits_t xEventGroupSetBits(EventGroupHandle_t g, EventBits_t bits);
/* wifi_event (net_client.c) clears the association bit on disconnect
 * — the net_task level-bit fix the T21 cadence test drives. */
void xEventGroupClearBits(EventGroupHandle_t g, EventBits_t bits);
EventBits_t xEventGroupWaitBits(EventGroupHandle_t g, EventBits_t bits,
                                BaseType_t clear_on_exit, BaseType_t wait_all,
                                TickType_t ticks);
