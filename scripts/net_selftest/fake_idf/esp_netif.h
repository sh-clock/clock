#pragma once
/* esp_netif shim — declarations + the IPSTR/IP2STR log helpers */
#include "esp_err.h"
#include <stdint.h>

typedef struct { uint32_t addr; } esp_ip4_addr_t;

typedef struct {
    struct {
        esp_ip4_addr_t ip;
    } ip_info;
} ip_event_got_ip_t;

#define IPSTR "%d.%d.%d.%d"
#define IP2STR(p) \
    ((const uint8_t *)(p))[0], ((const uint8_t *)(p))[1], \
    ((const uint8_t *)(p))[2], ((const uint8_t *)(p))[3]

esp_err_t esp_netif_init(void);
void esp_netif_create_default_wifi_sta(void);
