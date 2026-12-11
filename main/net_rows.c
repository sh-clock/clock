/*
 * net_rows.c — envelope ingest: base64-decode + AES-GCM decrypt + bus
 * ROWS_BATCH assembly (protocol §6, §9, §18.2-18.4).
 *
 * SPDX-License-Identifier: GPL-3.0
 */

#include <string.h>
#include <esp_log.h>
#include <stdio.h>
#include <mbedtls/base64.h>
#include <nvs.h>

#include "net_client.h"
#include "crypto_engine.h"
#include "bus_proto.h"

static const char *TAG = "netrows";

void net_rows_ingest(const char *env, size_t len, const char *id,
                     uint32_t ver, uint32_t ep)
{
    /* env: {"id":..., "ver":N, "ep":N, "nonce":"<b64>", "ct":"<b64>"} */
    const char *nn = strstr(env, "\"nonce\"");
    const char *cn = strstr(env, "\"ct\"");
    if (!nn || !cn) {
        return;
    }
    uint8_t nonce[12], ct[4096];
    size_t nl = 0, cl = 0;
    /* extract b64 strings between quotes */
    char b64[64];
    const char *q1 = strchr(nn + 8, '"') + 1;
    const char *q2 = strchr(q1, '"');
    size_t b64n = (size_t)(q2 - q1);
    if (b64n >= sizeof(b64)) b64n = sizeof(b64) - 1;
    memcpy(b64, q1, b64n); b64[b64n] = 0;
    mbedtls_base64_decode(nonce, sizeof(nonce), &nl, (const uint8_t *)b64, b64n);

    q1 = strchr(cn + 5, '"') + 1;
    q2 = strchr(q1, '"');
    b64n = (size_t)(q2 - q1);
    if (b64n >= sizeof(b64) * 8) return;
    mbedtls_base64_decode(ct, sizeof(ct), &cl, (const uint8_t *)q1, b64n);

    uint8_t pt[4096];
    size_t pl = 0;
    if (crypto_engine_row_decrypt(id, ver, ep, nonce, nl, ct, cl,
                                  pt, sizeof(pt), &pl) == ESP_OK) {
        ESP_LOGI(TAG, "row %s decrypted (%u bytes)", id, (unsigned)pl);
        /* TODO: batch to P4 via bus_server ROWS_BATCH (next audit pass) */
    } else {
        ESP_LOGW(TAG, "row %s dropped (tag fail or stale)", id);
    }
}

void net_config_ingest(const char *cfg, size_t len)
{
    (void)cfg; (void)len;
    /* {"kdf":...,"ep":N,...} — engine reads ep for the epoch gate. */
}

void crypto_engine_auth_header(char *out, size_t cap)
{
    /* "Bearer <hex64>" of AUTH_CLOCK from NVS. */
    nvs_handle_t h;
    if (nvs_open("clock", NVS_READONLY, &h) != ESP_OK) {
        snprintf(out, cap, "Bearer none");
        return;
    }
    uint8_t tok[32];
    size_t l = sizeof(tok);
    if (nvs_get_blob(h, "auth_clock", tok, &l) == ESP_OK && l == 32) {
        snprintf(out, cap, "Bearer ");
        for (int i = 0; i < 32; i++) {
            snprintf(out + 7 + i * 2, 3, "%02x", tok[i]);
        }
    } else {
        snprintf(out, cap, "Bearer none");
    }
    nvs_close(h);
}
