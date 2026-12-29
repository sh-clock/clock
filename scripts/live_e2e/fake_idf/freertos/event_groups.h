#pragma once
/* event_groups shim — LIVE variant: net_client.c's association-level
 * bit. net_task_step() (the only consumer) is never driven by this
 * harness; the stub impls in live_stubs.c exist for link only. */
#include <stdint.h>
#ifndef pdFALSE
typedef uint32_t TickType_t;
#endif
typedef void *EventGroupHandle_t;
typedef uint32_t EventBits_t;
#ifndef BIT0
#define BIT0 (1u << 0)
#endif
EventGroupHandle_t xEventGroupCreate(void);
EventBits_t xEventGroupWaitBits(EventGroupHandle_t g, EventBits_t bits,
                                int clear, int all, TickType_t timeout);
void xEventGroupSetBits(EventGroupHandle_t g, EventBits_t bits);
void xEventGroupClearBits(EventGroupHandle_t g, EventBits_t bits);
