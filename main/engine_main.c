/*
 * engine_main.c — ESP32-C61 network + crypto engine entry (protocol
 * §18.2). NOT esp_hosted: a standalone protocol client with its own
 * WiFi. Owns LWIP + mbedTLS, TLS to the Worker, HTTP GETs, WS client,
 * AES-256-GCM (software — "free at this volume"), SNTP duty, the
 * setup channel, OTA downloads, ep/maxver client logic, backoff.
 * Holds AES1 + AUTH_CLOCK in NVS cleartext (accepted posture §18.5).
 *
 * SPDX-License-Identifier: GPL-3.0
 */

#include <string.h>
#include <esp_log.h>
#include <esp_err.h>
#include <nvs_flash.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>

#include "engine.h"
#include "net_client.h"
#include "crypto_engine.h"
#include "bus_server.h"
#include "ota_engine.h"

static const char *TAG = "engine";

void app_main(void)
{
    ESP_LOGI(TAG, "SH-clock C61 engine boot");

    esp_err_t err = nvs_flash_init();
    if (err == ESP_ERR_NVS_NO_FREE_PAGES || err == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        ESP_ERROR_CHECK(nvs_flash_erase());
        ESP_ERROR_CHECK(nvs_flash_init());
    }

    /* Boot order: crypto first (keys from NVS -> derived in RAM),
     * bus server next (the P4 may already be up), then network. */
    ESP_ERROR_CHECK(crypto_engine_init());

    if (crypto_engine_provisioned()) {
        ESP_LOGI(TAG, "AES1 + AUTH_CLOCK present (NVS)");
    } else {
        ESP_LOGW(TAG, "NOT provisioned — §8.5 setup channel open "
                 "(per-session ephemeral X25519; the CLI pairs over the "
                 "engine's provisioning transport, the P4 relays)");
        setup_channel_start();
        /* The bus server still starts so SAS_SHOW can be relayed to the
         * P4 display while provisioning. */
    }

    /* OTA engine BEFORE the bus server: ota_engine_init() creates the
     * §18.4 streaming ack mailbox, which bus_server forwards into —
     * it must exist before any OTA_ACK can arrive. */
    ESP_ERROR_CHECK(ota_engine_init());

    ESP_ERROR_CHECK(bus_server_start());
    if (crypto_engine_provisioned()) {
        ESP_ERROR_CHECK(net_client_start());
        extern esp_err_t ws_client_start(void);
        ws_client_start();   // best effort; WS retries internally
    } else {
        ESP_LOGW(TAG, "network duties deferred until provisioned (§18.2)");
    }

    ESP_LOGI(TAG, "engine up");
}
