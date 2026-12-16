/*
 * ws_client.c — WebSocket client (§10, §18.2): connects to the Worker,
 * sends keepalive pings every 300 s +/- 60 s jitter, and relays event
 * frames. Stage 1: connection + ping/keepalive loop + exit-proof queue;
 * the rx event handling hooks ws_frame_parse.
 *
 * SPDX-License-Identifier: GPL-3.0
 */

#include <string.h>
#include <esp_log.h>
#include <esp_timer.h>
#include <esp_check.h>
#include <esp_websocket_client.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>

#include "crypto_engine.h"
#include "ws_frame.h"
#include "ws_client.h"

static const char *TAG = "ws";

#ifndef CLOCK_SERVER_URL_DEFAULT
#define CLOCK_SERVER_URL_DEFAULT "https://clock.example.workers.dev"
#endif

#define WS_PING_INTERVAL_S 300

static esp_websocket_client_handle_t s_ws;

/* exit-proof queue (bus_server hands them here until the WS is up). */
typedef struct {
    char alm[48];
    char date[11];
    char occ[17];
} exit_proof_t;

static exit_proof_t s_proofs[8];
static size_t s_proof_count;

void ws_client_queue_exit_proof(const char *alm, const char *date, const char *occ)
{
    if (s_proof_count >= 8) {
        ESP_LOGW(TAG, "exit proof queue full");
        return;
    }
    exit_proof_t *p = &s_proofs[s_proof_count++];
    memset(p, 0, sizeof(*p));
    size_t al = strlen(alm);
    if (al >= sizeof(p->alm)) al = sizeof(p->alm) - 1;
    memcpy(p->alm, alm, al);
    size_t dl = strlen(date);
    if (dl >= sizeof(p->date)) dl = sizeof(p->date) - 1;
    memcpy(p->date, date, dl);
    size_t ol = strlen(occ);
    if (ol >= sizeof(p->occ)) ol = sizeof(p->occ) - 1;
    memcpy(p->occ, occ, ol);
    ESP_LOGI(TAG, "exit proof queued (%s %s occ=%s)", alm, date, occ);
}

static void ws_event_handler(void *arg, esp_event_base_t base, int32_t id,
                             void *data)
{
    esp_websocket_event_data_t *e = (esp_websocket_event_data_t *)data;
    switch (id) {
    case WEBSOCKET_EVENT_CONNECTED:
        ESP_LOGI(TAG, "WS connected");
        break;
    case WEBSOCKET_EVENT_DATA:
        if (e && e->data_len > 0 && e->data_ptr) {
            ws_frame_t f;
            if (ws_frame_parse((const uint8_t *)e->data_ptr,
                               (size_t)e->data_len, &f) == 0) {
                ESP_LOGI(TAG, "WS event kind=%u ts=%u pt_len=%u",
                         f.kind, (unsigned)f.ts, (unsigned)f.pt_len);
                /* Ring/event relays to the P4 over the bus. The §10
                 * event payload carries only the alarm id — no
                 * require_exit bit, no date/occ — so the relayed
                 * bus_event_t flags byte stays 0 and date/occ arrive
                 * empty. The P4 back-fills require_exit AND the
                 * occurrence date from its own row cache (bus_client.c;
                 * the C61 keeps no parsed rows, §18.3). occ is not
                 * back-fillable on the P4: it is an HMAC under K_c2u
                 * (§18.2) and the C61 recomputes it for the WS exit
                 * proof. */
                extern void bus_server_event(uint8_t kind, const char *alm,
                                             const char *date, const char *occ,
                                             uint32_t ts);
                char alm[48] = { 0 }, date[11] = { 0 };
                size_t al = f.pt_len < sizeof(alm) ? f.pt_len : sizeof(alm) - 1;
                memcpy(alm, f.pt, al);
                bus_server_event(f.kind, alm, date, "", f.ts);
            } else {
                ESP_LOGW(TAG, "WS frame dropped (bad tag/size)");
            }
        }
        break;
    case WEBSOCKET_EVENT_ERROR:
        ESP_LOGW(TAG, "WS error");
        break;
    default:
        break;
    }
}

static void ws_task(void *arg)
{
    while (1) {
        if (!s_ws) {
            vTaskDelay(pdMS_TO_TICKS(1000));
            continue;
        }
        /* Flush queued exit proofs while connected. */
        if (esp_websocket_client_is_connected(s_ws) && s_proof_count > 0) {
            for (size_t i = 0; i < s_proof_count; i++) {
                /* 5 hdr + 12 nonce + payload + 16 GCM tag */
                uint8_t out[5 + 12 + 16 + sizeof(exit_proof_t)];
                /* kind 2 = exit_proof (per §10 kinds; see protocol) */
                uint32_t ts = (uint32_t)(esp_timer_get_time() / 1000000);
                size_t n = ws_frame_build(2, ts,
                                          (const uint8_t *)&s_proofs[i],
                                          sizeof(s_proofs[i]), out, sizeof(out));
                if (n > 0) {
                    esp_websocket_client_send_bin(s_ws, (const char *)out, (int)n, portMAX_DELAY);
                }
            }
            s_proof_count = 0;
        }
        /* Keepalive ping handled by the client's own interval (set at
         * init); the task paces proof flush + reconnect health only. */
        vTaskDelay(pdMS_TO_TICKS(WS_PING_INTERVAL_S * 1000));
    }
}

esp_err_t ws_client_start(void)
{
    static bool s_started;
    if (s_started) {
        return ESP_OK;
    }
    s_started = true;
    char url[256];
    /* wss:// - esp_websocket_client only accepts ws/wss schemes. */
    const char *host = CLOCK_SERVER_URL_DEFAULT +
        (strncmp(CLOCK_SERVER_URL_DEFAULT, "https://", 8) == 0 ? 8 : 0);
    snprintf(url, sizeof(url), "wss://%s/ws", host);
    const esp_websocket_client_config_t cfg = {
        .uri = url,
        .ping_interval_sec = WS_PING_INTERVAL_S,
        .reconnect_timeout_ms = 10000,
        .network_timeout_ms = 10000,
    };
    s_ws = esp_websocket_client_init(&cfg);
    if (!s_ws) {
        return ESP_FAIL;
    }
    ESP_RETURN_ON_ERROR(esp_websocket_register_events(
                            s_ws, WEBSOCKET_EVENT_ANY, ws_event_handler, NULL),
                        TAG, "events");
    ESP_RETURN_ON_ERROR(esp_websocket_client_start(s_ws), TAG, "start");
    if (xTaskCreate(ws_task, "ws", 4096, NULL, 5, NULL) != pdPASS) {
        return ESP_ERR_NO_MEM;
    }
    ESP_LOGI(TAG, "ws client up (%s)", url);
    return ESP_OK;
}
