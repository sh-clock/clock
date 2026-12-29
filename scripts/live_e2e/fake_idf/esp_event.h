#pragma once
/* esp_event shim — LIVE variant: the ws_selftest types plus the loop
 * functions net_client.c references. The loop itself never runs in
 * this harness (the fake wifi is always "up"); the stubs exist so the
 * single-TU net_client.c compile/link succeeds. */
#include <stdint.h>
typedef const char *esp_event_base_t;
typedef void (*esp_event_handler_t)(void *arg, esp_event_base_t base,
                                    int32_t id, void *event_data);
typedef int esp_event_id_t;
#define ESP_EVENT_ANY_ID -1
int esp_event_loop_create_default(void);
int esp_event_handler_register(esp_event_base_t base, int32_t id,
                               esp_event_handler_t h, void *arg);
