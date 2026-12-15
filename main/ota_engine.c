/*
 * ota_engine.c — C61 OTA download + Ed25519-verified handoff to the P4
 * (§18.4: engine downloads, APP verifies against its per-device public
 * key and writes the image). Stage 2 (this file, v5.4): the /config
 * relay — the phone app publishes the device's Ed25519 verify key and
 * update offers via the Worker; the engine forwards them to the P4 as
 * authenticated v5.4 bus frames. The engine itself NEVER verifies
 * signatures and holds no Ed25519 keys (§18.2).
 *
 * SPDX-License-Identifier: GPL-3.0
 */

#include <string.h>
#include <stdio.h>
#include <stdlib.h>
#include <esp_log.h>
#include <nvs.h>
#include <psa/crypto.h>

#include "ota_engine.h"
#include "bus_proto.h"
#include "bus_server.h"

static const char *TAG = "ota";

#define NVS_NS      "clock"
#define NVS_OTA_BUS "ota_bus"   /* 32B: v5.4 K_ota_bus, set at pairing */

esp_err_t ota_engine_init(void)
{
    ESP_LOGI(TAG, "ota engine ready (download role; P4 verifies signature)");
    return ESP_OK;
}

/* HMAC-SHA256(key, msg) — native PSA, one-shot (crypto_engine.c style). */
static psa_status_t hmac_compute(const uint8_t key[32], const uint8_t *msg,
                                 size_t msg_len, uint8_t mac[32])
{
    psa_key_attributes_t a = PSA_KEY_ATTRIBUTES_INIT;
    psa_set_key_type(&a, PSA_KEY_TYPE_HMAC);
    psa_set_key_usage_flags(&a, PSA_KEY_USAGE_SIGN_MESSAGE);
    psa_set_key_algorithm(&a, PSA_ALG_HMAC(PSA_ALG_SHA_256));
    psa_key_id_t id = 0;
    psa_status_t st = psa_import_key(&a, key, 32, &id);
    if (st == PSA_SUCCESS) {
        size_t ml = 0;
        st = psa_mac_compute(id, PSA_ALG_HMAC(PSA_ALG_SHA_256),
                             msg, msg_len, mac, 32, &ml);
        psa_destroy_key(id);
    }
    return st;
}

/* Forward a (hex) verify key from /config to the P4 as BUS_T_OTA_KEY.
 * The engine cannot know the P4's install state, so it seals BOTH
 * domains (set + rot); the P4 enforces the sticky rule on its side. */
void ota_engine_relay_key(const uint8_t pub[32])
{
    uint8_t k[32];
    nvs_handle_t h;
    if (nvs_open(NVS_NS, NVS_READONLY, &h) != ESP_OK) {
        ESP_LOGW(TAG, "OTA_KEY not sent: no pairing store");
        return;
    }
    size_t len = sizeof(k);
    if (nvs_get_blob(h, NVS_OTA_BUS, k, &len) != ESP_OK || len != 32) {
        nvs_close(h);
        ESP_LOGW(TAG, "OTA_KEY not sent: K_ota_bus not enrolled (the "
                 "v5.4 pairing hook in setup_channel.c must store it)");
        return;
    }
    nvs_close(h);

    psa_crypto_init();
    bus_ota_key_t f;
    memcpy(f.pub, pub, 32);
    uint8_t msg[16 + 32];
    memcpy(msg, "otakey", 6);
    memcpy(msg + 6, pub, 32);
    psa_status_t st = hmac_compute(k, msg, 6 + 32, f.hmac_set);
    if (st == PSA_SUCCESS) {
        memcpy(msg, "otakey-rot", 10);
        memcpy(msg + 10, pub, 32);
        st = hmac_compute(k, msg, 10 + 32, f.hmac_rot);
    }
    if (st != PSA_SUCCESS) {
        ESP_LOGE(TAG, "OTA_KEY HMAC failed: %ld — not sent", (long)st);
        return;
    }
    bus_server_ota_key(&f);
    ESP_LOGI(TAG, "OTA verify key relayed to the P4 (v5.4, both domains)");
}

/* /config relay hook (called from net_client after net_config_ingest):
 * "otapub" (64-hex Ed25519 verify key, provisioned by the phone app)
 * and — only under CLOCK_OTA_AUTO_CHECK — "ota_ver" (u32 > 0). */
void ota_engine_config_relay(const char *cfg, size_t len)
{
    (void)len;
    if (!cfg) {
        return;
    }
    const char *p = strstr(cfg, "\"otapub\"");
    if (p) {
        char hex[65] = { 0 };
        uint8_t pub[32];
        if (sscanf(p + 8, " : \"%64[^\"]\"", hex) == 1 &&
            strlen(hex) == 64) {
            for (int i = 0; i < 32; i++) {
                char tmp[3] = { hex[2 * i], hex[2 * i + 1], 0 };
                pub[i] = (uint8_t)strtoul(tmp, NULL, 16);
            }
            ota_engine_relay_key(pub);
        } else {
            ESP_LOGW(TAG, "/config otapub malformed — ignored");
        }
    }
#if defined(CONFIG_CLOCK_OTA_AUTO_CHECK) && CONFIG_CLOCK_OTA_AUTO_CHECK
    p = strstr(cfg, "\"ota_ver\"");
    if (p) {
        uint32_t ver = (uint32_t)strtoul(p + 9, NULL, 10);
        if (ver > 0) {
            bus_server_ota_avail(ver);
            ESP_LOGI(TAG, "update offer relayed to the P4 (ver %u)", ver);
        }
    }
#endif
}
