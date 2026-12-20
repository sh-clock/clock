/*
 * net_client.c — C61 network client (protocol v5.0, §18.2 duties):
 *   - WiFi station + TLS to the Cloudflare Worker
 *   - GET /config (every sync session), GET /rows, GET /rows/{id}
 *   - WS client + keepalive (ping 300s +-60s jitter)
 *   - SNTP weekly duty
 *   - backoff/reconnect 30s -> 600s jittered
 *   - bearer: AUTH_CLOCK (GET+WS class only — no write verbs)
 * The clock never writes rows (§0: "the clock's write surface is
 * EMPTY"). Rows are decrypted here and pushed to the P4 over the bus
 * as plaintext ROWS_BATCH (§18.3-18.4).
 *
 * SPDX-License-Identifier: GPL-3.0
 */

#include <string.h>
#include <stdlib.h>
#include <esp_log.h>
#include <esp_check.h>
#include <esp_timer.h>
#include <esp_wifi.h>
#include <esp_event.h>
#include <esp_netif.h>
#include <nvs.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>
#include <freertos/event_groups.h>
#include <esp_crt_bundle.h>
#include <esp_http_client.h>
#include <lwip/apps/sntp.h>

#include "net_client.h"
#include "crypto_engine.h"
#include "bus_server.h"
#include "engine.h"

#ifndef CLOCK_SERVER_URL_DEFAULT
#define CLOCK_SERVER_URL_DEFAULT "https://clock.example.workers.dev"
#endif

static const char *TAG = "net";

#define WIFI_CONNECTED_BIT BIT0
static EventGroupHandle_t s_events;

/* ---------------------------------------------------------------------- */

static void wifi_event(void *arg, esp_event_base_t base, int32_t id,
                       void *data)
{
    if (base == WIFI_EVENT && id == WIFI_EVENT_STA_START) {
        esp_wifi_connect();   /* IDF does not auto-connect the station */
    } else if (base == WIFI_EVENT && id == WIFI_EVENT_STA_DISCONNECTED) {
        bus_server_net_state(false, INT8_MIN);
        esp_wifi_connect();   // auto-reconnect, net loop applies backoff
    } else if (base == IP_EVENT && id == IP_EVENT_STA_GOT_IP) {
        ip_event_got_ip_t *e = (ip_event_got_ip_t *)data;
        ESP_LOGI(TAG, "got ip " IPSTR, IP2STR(&e->ip_info.ip));
        xEventGroupSetBits(s_events, WIFI_CONNECTED_BIT);
    }
}

static esp_err_t wifi_start(void)
{
    ESP_RETURN_ON_ERROR(esp_netif_init(), TAG, "netif");
    ESP_RETURN_ON_ERROR(esp_event_loop_create_default(), TAG, "loop");
    esp_netif_create_default_wifi_sta();
    wifi_init_config_t w = WIFI_INIT_CONFIG_DEFAULT();
    ESP_RETURN_ON_ERROR(esp_wifi_init(&w), TAG, "wifi init");
    ESP_RETURN_ON_ERROR(esp_wifi_set_mode(WIFI_MODE_STA), TAG, "sta");

    /* Credentials: NVS "clock/wifi_ssid" + "clock/wifi_pass". The
     * v5.2 X25519 pairing delivers the sync keys, NOT the WiFi
     * credentials — those arrive at pairing via the v5.3 SETUP_REQUEST
     * TLVs (see setup_channel.c). */
    nvs_handle_t h;
    if (nvs_open("clock", NVS_READONLY, &h) != ESP_OK) {
        ESP_LOGW(TAG, "no wifi creds in NVS — engine offline until provisioned");
        return ESP_OK;   /* nothing was opened: nothing to close */
    }
    char ssid[33] = { 0 }, pass[65] = { 0 };
    /* nvs_get_str needs the FULL buffer size (incl. NUL): an
     * exactly-32-char SSID / 64-char pass otherwise fails with
     * INVALID_LENGTH and the engine stays silently offline. */
    size_t l = sizeof(ssid);
    nvs_get_str(h, "wifi_ssid", ssid, &l);
    l = sizeof(pass);
    nvs_get_str(h, "wifi_pass", pass, &l);
    nvs_close(h);
    if (!ssid[0]) {
        return ESP_OK;
    }
    wifi_config_t cfg = { 0 };
    strlcpy((char *)cfg.sta.ssid, ssid, sizeof(cfg.sta.ssid));
    strlcpy((char *)cfg.sta.password, pass, sizeof(cfg.sta.password));
    ESP_RETURN_ON_ERROR(esp_wifi_set_config(WIFI_IF_STA, &cfg), TAG, "cfg");
    ESP_RETURN_ON_ERROR(esp_wifi_start(), TAG, "start");
    return ESP_OK;
}

/* ---- HTTP GETs (AUTH_CLOCK bearer; silent-drop aware) ----------------- */

esp_err_t net_get(const char *path, char *buf, size_t cap, size_t *out_len)
{
    char url[256];
    snprintf(url, sizeof(url), "%s%s", CLOCK_SERVER_URL_DEFAULT, path);

    char auth[128];
    extern void crypto_engine_auth_header(char *out, size_t cap);   // net_auth.c
    crypto_engine_auth_header(auth, sizeof(auth));

    esp_http_client_config_t cfg = {
        .url = url,
        .crt_bundle_attach = esp_crt_bundle_attach,
        .timeout_ms = 10000,
        .buffer_size = 1024,
    };
    esp_http_client_handle_t c = esp_http_client_init(&cfg);
    if (!c) {
        return ESP_FAIL;
    }
    esp_http_client_set_header(c, "Authorization", auth);
    esp_err_t err = esp_http_client_open(c, 0);
    if (err != ESP_OK) {
        esp_http_client_cleanup(c);
        return err;
    }
    int64_t len = esp_http_client_fetch_headers(c);
    int status = esp_http_client_get_status_code(c);
    if (status != 200) {
        /* 404 empty = silent drop (unauth'd/bad token). Client logic
         * treats non-200 as retryable with backoff. */
        esp_http_client_close(c);
        esp_http_client_cleanup(c);
        ESP_LOGW(TAG, "GET %s -> %d", path, status);
        return ESP_ERR_INVALID_STATE;
    }
    /* Read the whole body in a loop: single reads truncate on any
     * body larger than one TCP segment / internal buffer (audit #6). */
    size_t got = 0;
    while (got < cap - 1) {
        int r = esp_http_client_read(c, buf + got, (int)(cap - 1 - got));
        if (r <= 0) {
            break;
        }
        got += (size_t)r;
    }
    esp_http_client_close(c);
    esp_http_client_cleanup(c);
    buf[got] = 0;
    *out_len = got;
    return got > 0 ? ESP_OK : ESP_ERR_INVALID_SIZE;
}

/* Parse /rows manifest: {"rows":[{"id":"...","ver":N,"ep":N},...]} and
 * fetch each envelope; decrypt; batch to the P4. */
static void sync_rows(void)
{
    static char manifest[4096];
    size_t len = 0;
    if (net_get("/rows", manifest, sizeof(manifest) - 1, &len) != ESP_OK) {
        return;
    }
    /* Hand-parse: strict minimal JSON walk (row_json style but for the
     * manifest shape). */
    char *p = strstr(manifest, "\"rows\"");
    if (!p) {
        return;
    }
    p = strchr(p, '[');
    if (!p) {
        return;
    }
    p++;
    while (1) {
        char *id_s = strstr(p, "\"id\"");
        if (!id_s) {
            break;
        }
        char *v_s = strstr(p, "\"ver\"");
        char *e_s = strstr(p, "\"ep\"");
        if (!v_s || !e_s) {
            break;
        }
        char id[64] = { 0 };
        if (sscanf(id_s + 5, "\"%63[^\"]\"", id) != 1) {
            break;
        }
        uint32_t ver = (uint32_t)strtoul(v_s + 6, NULL, 10);
        uint32_t ep  = (uint32_t)strtoul(e_s + 5, NULL, 10);

        /* fetch envelope */
        static char env[8192];
        char path[80];
        snprintf(path, sizeof(path), "/rows/%s", id);
        size_t elen = 0;
        if (net_get(path, env, sizeof(env) - 1, &elen) == ESP_OK) {
            /* envelope: {"id","ver","ep","nonce"<b64>,"ct"<b64>} — the
             * b64 payloads are parsed in net_rows.c (base64 decode +
             * crypto decrypt + bus batch). */
            extern void net_rows_ingest(const char *env, size_t len,
                                        const char *id, uint32_t ver, uint32_t ep);
            net_rows_ingest(env, elen, id, ver, ep);
        }
        /* advance past THIS row's closing brace; anchoring on the row's
         * own "ver" token re-finds it (strstr is inclusive) and re-fetches
         * the same row with the previous row's ver/ep forever */
        char *nx = strchr(e_s, '}');
        if (!nx) {
            break;
        }
        p = nx + 1;
        if (p >= manifest + len) {
            break;
        }
    }
}

/* Radios suspend (night modes): the bus server relays the app mode. */
void net_client_set_radios(bool on)
{
    static bool s_on = true;
    if (on != s_on) {
        s_on = on;
        if (on) {
            esp_wifi_start();
        } else {
            esp_wifi_stop();
        }
        ESP_LOGI(TAG, "engine radios %s", on ? "resumed" : "suspended");
    }
}

void net_client_send_exit_proof(const char *alm, const char *date, const char *occ)
{
    /* Stage: WS client lands with the ws_client pass; the occ is sealed
     * and stored so the next sync sends it (exit_proofs queue). */
    extern void ws_client_queue_exit_proof(const char *alm, const char *date, const char *occ);
    ws_client_queue_exit_proof(alm, date, occ);
}

/* ---- main loop ---------------------------------------------------------- */

#define NET_SYNC_PERIOD_S 300   /* 5 min cadence: no 30s request storm */

static void net_task(void *arg)
{
    int backoff_s = 30;
    while (1) {
        EventBits_t bits = xEventGroupWaitBits(s_events, WIFI_CONNECTED_BIT,
                                                pdTRUE, pdTRUE,
                                                pdMS_TO_TICKS(60000));
        if (!(bits & WIFI_CONNECTED_BIT)) {
            bus_server_net_state(false, INT8_MIN);
            continue;
        }
        /* Connected: refresh /config (every sync session, §3). */
        static char cfg[2048];
        size_t clen = 0;
        if (net_get("/config", cfg, sizeof(cfg) - 1, &clen) == ESP_OK) {
            extern void net_config_ingest(const char *cfg, size_t len);
            net_config_ingest(cfg, clen);
            /* v5.4: the same /config body may carry OTA material
             * ("otapub" hex key from the phone app, "ota_ver" offer);
             * ota_engine.c relays it to the P4 over the bus. */
            extern void ota_engine_config_relay(const char *cfg, size_t len);
            ota_engine_config_relay(cfg, clen);
        } else {
            /* backoff with jitter (30 -> 600s) */
            int jitter = esp_random() % 30;
            int wait = backoff_s + jitter;
            vTaskDelay(pdMS_TO_TICKS(wait * 1000));
            backoff_s = backoff_s * 2 > 600 ? 600 : backoff_s * 2;
            continue;
        }
        backoff_s = 30;   // reset on success

        sync_rows();

        /* SNTP once per week (engine clock hygiene for TLS + WS ts). */
        static int64_t s_last_sntp_us;
        if (esp_timer_get_time() - s_last_sntp_us > 7LL * 24 * 3600 * 1000000LL) {
            s_last_sntp_us = esp_timer_get_time();
            sntp_stop();
            sntp_setservername(0, "pool.ntp.org");
            sntp_init();
        }

        vTaskDelay(pdMS_TO_TICKS(NET_SYNC_PERIOD_S * 1000));
    }
}

esp_err_t net_client_start(void)
{
    static bool s_started;
    if (s_started) {
        return ESP_OK;
    }
    s_started = true;
    s_events = xEventGroupCreate();
    if (!s_events) {
        return ESP_ERR_NO_MEM;
    }
    ESP_RETURN_ON_ERROR(wifi_start(), TAG, "wifi");
    ESP_RETURN_ON_ERROR(esp_event_handler_register(WIFI_EVENT, ESP_EVENT_ANY_ID,
                                                   wifi_event, NULL), TAG, "evt");
    ESP_RETURN_ON_ERROR(esp_event_handler_register(IP_EVENT, IP_EVENT_STA_GOT_IP,
                                                    wifi_event, NULL), TAG, "evt2");
    if (xTaskCreate(net_task, "net", 8192, NULL, 6, NULL) != pdPASS) {
        return ESP_ERR_NO_MEM;
    }
    return ESP_OK;
}

void crypto_engine_auth_header(char *out, size_t cap);   // fwd decl
