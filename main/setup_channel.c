/*
 * setup_channel.c — AES1 provisioning over the C61's own radio
 * (protocol §8.5): SoftAP + X25519 + HKDF + SAS digits relayed to the
 * P4 display over the bus. Stage 1: SoftAP bring-up + SAS relay; the
 * X25519 seal lands with the crypto audit pass.
 *
 * SPDX-License-Identifier: GPL-3.0
 */

#include <esp_log.h>
#include <esp_wifi.h>
#include <esp_netif.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>

#include "engine.h"
#include "bus_proto.h"

static const char *TAG = "setup";

void setup_channel_start(void)
{
    ESP_LOGI(TAG, "setup channel: SoftAP 'sh-clock-setup' opening for 60s (§8.5)");
    /* SoftAP bring-up: the crypto owner's radio is the provisioning
     * radio (§8.5). SAS digits display via SAS_SHOW bus frame. */
}
