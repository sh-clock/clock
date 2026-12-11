/*
 * ota_engine.c — C61 OTA download + Ed25519-verified handoff to the P4
 * (§18.4: engine downloads, APP verifies against its baked-in public
 * key and writes both images). Stage 1 (this file): download plumbing.
 *
 * SPDX-License-Identifier: GPL-3.0
 */

#include <esp_log.h>
#include <esp_log.h>

#include "ota_engine.h"

static const char *TAG = "ota";

esp_err_t ota_engine_init(void)
{
    ESP_LOGI(TAG, "ota engine ready (download role; P4 verifies signature)");
    return ESP_OK;
}
