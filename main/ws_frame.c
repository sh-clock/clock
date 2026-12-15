/*
 * ws_frame.c — WS radar frame build/parse (protocol §10) on the C61.
 *
 * SPDX-License-Identifier: GPL-3.0
 */

#include <string.h>
#include <esp_log.h>

#include "crypto_engine.h"
#include "ws_frame.h"

static const char *TAG = "ws";

/* Binary frame: kind u8 | ts u32 | nonce 12B | ct (GCM under K_c2u) */
size_t ws_frame_build(uint8_t kind, uint32_t ts, const uint8_t *pt, size_t pt_len,
                      uint8_t *out, size_t cap)
{
    uint8_t sealed[1024];
    size_t sealed_len = 0;
    if (crypto_engine_ws_encrypt(kind, ts, pt, pt_len, sealed, sizeof(sealed),
                                 &sealed_len) != ESP_OK) {
        return 0;
    }
    if (5 + sealed_len > cap) {
        return 0;               /* caller buffer too small */
    }
    size_t n = 0;
    out[n++] = kind;
    out[n++] = ts >> 24; out[n++] = ts >> 16; out[n++] = ts >> 8; out[n++] = ts;
    memcpy(out + n, sealed, sealed_len);
    return n + sealed_len;
}

int ws_frame_parse(const uint8_t *buf, size_t len, ws_frame_t *out)
{
    if (len < 1 + 4 + 12 + 16) {
        return -1;
    }
    out->kind = buf[0];
    out->ts = (uint32_t)buf[1] << 24 | (uint32_t)buf[2] << 16 |
              (uint32_t)buf[3] << 8 | buf[4];
    const uint8_t *nonce = buf + 5;
    const uint8_t *ct = buf + 5 + 12;
    size_t ct_len = len - 5 - 12;
    if (crypto_engine_ws_decrypt(out->kind, out->ts, nonce, 12, ct, ct_len,
                                 out->pt, sizeof(out->pt), &out->pt_len) != ESP_OK) {
        ESP_LOGW(TAG, "ws frame tag failure (dropped)");
        return -1;
    }
    return 0;
}
