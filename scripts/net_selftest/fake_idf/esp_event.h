#pragma once
/* esp_event shim — declarations only (never driven by this selftest) */
#include "esp_err.h"

typedef const char *esp_event_base_t;
#define WIFI_EVENT ((esp_event_base_t)"WIFI_EVENT")
#define IP_EVENT   ((esp_event_base_t)"IP_EVENT")
#define ESP_EVENT_ANY_ID (-1)

enum {
    WIFI_EVENT_STA_START = 0,
    WIFI_EVENT_STA_DISCONNECTED = 1,
};
enum {
    IP_EVENT_STA_GOT_IP = 0,
};

typedef void (*esp_event_handler_t)(void *arg, esp_event_base_t base,
                                     int32_t id, void *data);

esp_err_t esp_event_loop_create_default(void);
esp_err_t esp_event_handler_register(esp_event_base_t base, int32_t id,
                                     esp_event_handler_t h, void *arg);
