#pragma once
/* esp_wifi shim — LIVE variant: net_client.c's wifi_start() reference
 * surface. Never called (live_e2e drives net_get/sync_rows directly);
 * the definitions live in live_stubs.c. */
#include <stdint.h>
#include <stdbool.h>
#include "esp_event.h"
extern esp_event_base_t WIFI_EVENT;
#define WIFI_EVENT_STA_START       0
#define WIFI_EVENT_STA_DISCONNECTED 1
#define WIFI_MODE_STA 1
#define WIFI_IF_STA 0
typedef struct { uint8_t ssid[33]; uint8_t password[65]; } wifi_sta_t;
typedef struct { wifi_sta_t sta; } wifi_config_t;
typedef struct { int dummy; } wifi_init_config_t;
#define WIFI_INIT_CONFIG_DEFAULT() { 0 }
int esp_wifi_init(wifi_init_config_t *c);
int esp_wifi_set_mode(int mode);
int esp_wifi_set_config(int iface, wifi_config_t *cfg);
int esp_wifi_start(void);
int esp_wifi_stop(void);
int esp_wifi_connect(void);
