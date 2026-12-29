#pragma once
/* esp_netif shim — LIVE variant (see esp_wifi.h). */
#include <stdint.h>
#include "esp_event.h"
extern esp_event_base_t IP_EVENT;
#define IP_EVENT_STA_GOT_IP 1
typedef struct { uint32_t addr; } esp_netif_ip4_t;
typedef struct { esp_netif_ip4_t ip; } ip_event_got_ip_t;
#define IP2STR(ip) "0.0.0.0"
#define IPSTR "%s"
int esp_netif_init(void);
void esp_netif_create_default_wifi_sta(void);
