/* live_stubs.c — link-only stubs for the single-TU net_client.c
 * include (see the headers beside this file): the wifi/event/sntp
 * surface never runs in this harness; esp_timer_get_time and the
 * base64 decoder are real. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include "esp_event.h"
#include "esp_wifi.h"
#include "esp_netif.h"
#include "lwip/apps/sntp.h"
#include "freertos/event_groups.h"

esp_event_base_t WIFI_EVENT = "WIFI_EVENT";
esp_event_base_t IP_EVENT = "IP_EVENT";

int esp_event_loop_create_default(void) { return 0; }
int esp_event_handler_register(esp_event_base_t b, int32_t id,
                               esp_event_handler_t h, void *arg)
{ (void)b; (void)id; (void)h; (void)arg; return 0; }
int esp_wifi_init(wifi_init_config_t *c) { (void)c; return 0; }
int esp_wifi_set_mode(int m) { (void)m; return 0; }
int esp_wifi_set_config(int i, wifi_config_t *c) { (void)i; (void)c; return 0; }
int esp_wifi_start(void) { return 0; }
int esp_wifi_stop(void) { return 0; }
int esp_wifi_connect(void) { return 0; }
int esp_netif_init(void) { return 0; }
void esp_netif_create_default_wifi_sta(void) {}
void sntp_stop(void) {}
void sntp_setservername(int i, const char *s) { (void)i; (void)s; }
void sntp_init(void) {}

EventGroupHandle_t xEventGroupCreate(void) { return (void *)1; }
EventBits_t xEventGroupWaitBits(EventGroupHandle_t g, EventBits_t bits,
                                int clear, int all, TickType_t t)
{ (void)g; (void)clear; (void)all; (void)t; return bits; }
void xEventGroupSetBits(EventGroupHandle_t g, EventBits_t b) { (void)g; (void)b; }
void xEventGroupClearBits(EventGroupHandle_t g, EventBits_t b) { (void)g; (void)b; }

/* the engine's monotonic clock — REAL time (the live §10 windows need
 * it; the ws fake's virtual clock never advances on its own) */
int64_t esp_timer_get_time(void)
{
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (int64_t)t.tv_sec * 1000000LL + t.tv_nsec / 1000;
}

/* mbedtls-compatible base64 decode (standard alphabet, '=' padding) */
static int b64val(unsigned char c)
{
    if (c >= 'A' && c <= 'Z') return c - 'A';
    if (c >= 'a' && c <= 'z') return c - 'a' + 26;
    if (c >= '0' && c <= '9') return c - '0' + 52;
    if (c == '+') return 62;
    if (c == '/') return 63;
    return -1;
}
int mbedtls_base64_decode(unsigned char *dst, size_t dlen, size_t *olen,
                          const unsigned char *src, size_t slen)
{
    size_t i = 0, o = 0;
    uint32_t acc = 0;
    int bits = 0;
    int pad = 0;
    for (i = 0; i < slen; i++) {
        unsigned char c = src[i];
        if (c == '=') { pad++; continue; }
        if (pad) return -0x0022;              /* MBEDTLS_ERR_BASE64_INVALID_CHARACTER */
        int v = b64val(c);
        if (v < 0) return -0x0022;
        acc = (acc << 6) | (uint32_t)v;
        bits += 6;
        if (bits >= 8) {
            bits -= 8;
            if (o >= dlen) return -0x004C;     /* MBEDTLS_ERR_BASE64_BUFFER_TOO_SMALL */
            dst[o++] = (unsigned char)(acc >> bits);
        }
    }
    if (pad > 2) return -0x0022;
    *olen = o;
    return 0;
}

/* OTA relay (main/ota_engine.c on the device): the live harness never
 * offers OTA material; net_task_step references the symbol. */
void ota_engine_config_relay(const char *cfg, size_t len)
{
    (void)cfg;
    (void)len;
}
