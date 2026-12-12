/*
 * net_rows.c — envelope ingest + ROWS_BATCH assembly (§6, §9, §18.2-18.4):
 * base64-decode + AES-GCM decrypt, then batch plaintext rows onto the
 * bus for the P4. Also: /config ep ingest (the write authority), and the
 * cached AUTH_CLOCK bearer.
 *
 * SPDX-License-Identifier: GPL-3.0
 */

#include <string.h>
#include <stdio.h>
#include <esp_log.h>
#include <esp_timer.h>
#include <nvs.h>
#include <mbedtls/base64.h>

#include "net_client.h"
#include "crypto_engine.h"
#include "bus_proto.h"
#include "bus_server.h"

static const char *TAG = "netrows";

#define CT_MAX 8192     /* ct b64 cap: covers ROW_CT_MAX-scale payloads */

static uint8_t s_auth[32];
static bool s_auth_cached;

/* ---- bearer ------------------------------------------------------------ */

const uint8_t *net_rows_auth_clock(void)
{
    if (!s_auth_cached) {
        nvs_handle_t h = 0;
        if (nvs_open("clock", NVS_READONLY, &h) == ESP_OK) {
            size_t l = sizeof(s_auth);
            if (nvs_get_blob(h, "auth_clock", s_auth, &l) != ESP_OK || l != 32) {
                memset(s_auth, 0, sizeof(s_auth));
            }
            nvs_close(h);
        }
        s_auth_cached = true;
    }
    return s_auth;
}

bool net_rows_provisioned_auth(void);

void crypto_engine_auth_header(char *out, size_t cap)
{
    /* "Bearer <hex64>" of AUTH_CLOCK (spec §2/§4). */
    const uint8_t *tok = net_rows_auth_clock();
    const bool valid = net_rows_provisioned_auth();
    snprintf(out, cap, "Bearer ");
    if (!valid) {
        snprintf(out, cap, "Bearer none");
        return;
    }
    for (int i = 0; i < 32; i++) {
        snprintf(out + 7 + i * 2, 3, "%02x", tok[i]);
    }
}

bool net_rows_provisioned_auth(void)
{
    (void)net_rows_auth_clock();
    for (int i = 0; i < 32; i++) {
        if (s_auth[i] != 0) {
            return true;
        }
    }
    return false;
}

/* ---- b64 helpers (NULL-safe extraction) -------------------------------- */

static bool extract_b64_field(const char *env, const char *key, uint8_t *out,
                              size_t out_cap, size_t *out_len)
{
    char needle[8];
    snprintf(needle, sizeof(needle), "\"%s\"", key);
    const char *k = strstr(env, needle);
    if (!k) {
        return false;
    }
    const char *q1 = strchr(k + strlen(needle), '"');
    if (!q1) {
        return false;
    }
    q1++;
    const char *q2 = strchr(q1, '"');
    if (!q2 || (size_t)(q2 - q1) >= CT_MAX) {
        return false;
    }
    size_t b64n = (size_t)(q2 - q1);
    size_t olen = 0;
    int rc = mbedtls_base64_decode(out, out_cap, &olen,
                                   (const uint8_t *)q1, b64n);
    if (rc != 0 || olen > out_cap) {
        return false;
    }
    *out_len = olen;
    return true;
}

/* ---- ROWS_BATCH assembly ---------------------------------------------- */

/* Batch buffer: count(2) + up to 32 rows of {hdr(8) + id + blob}. Rows
 * are emitted per envelope immediately (small frames, no batching
 * complexity); the P4 applies them one by one. */
static void send_row_to_p4(const char *id, uint32_t ver, const uint8_t *pt, size_t pt_len)
{
    /* 10 overhead + 2 cnt + 8 hdr + 64 id + 1024 = 1108 > BUS_RX_MAX(1104):
     * cap to what actually fits. (audit B4) */
    if (pt_len > 1018 || strlen(id) > 62) {
        ESP_LOGW(TAG, "row %s too large for bus (%u bytes) - dropped", id,
                 (unsigned)pt_len);
        return;
    }
    uint8_t frame[6 + 8 + 64 + 1024];
    size_t off = 0;
    uint16_t count = 1;
    frame[off++] = count & 0xFF;
    frame[off++] = count >> 8;
    bus_row_hdr_t h = {
        .id_len = (uint16_t)strlen(id),
        .blob_len = (uint16_t)pt_len,
        .ver = ver,
    };
    memcpy(frame + off, &h, sizeof(h));
    off += sizeof(h);
    memcpy(frame + off, id, h.id_len);
    off += h.id_len;
    memcpy(frame + off, pt, pt_len);
    off += pt_len;
    bus_server_rows_batch(frame, (uint16_t)off);
}

void net_rows_ingest(const char *env, size_t len, const char *id,
                     uint32_t ver, uint32_t ep)
{
    (void)len;
    uint8_t nonce[12], ct[CT_MAX];
    size_t nl = 0, cl = 0;
    if (!extract_b64_field(env, "nonce", nonce, sizeof(nonce), &nl) || nl != 12) {
        ESP_LOGW(TAG, "row %s: bad nonce field", id);
        return;
    }
    if (!extract_b64_field(env, "ct", ct, sizeof(ct), &cl)) {
        ESP_LOGW(TAG, "row %s: bad/oversized ct field", id);
        return;
    }
    static uint8_t pt[CT_MAX];
    size_t pl = 0;
    if (crypto_engine_row_decrypt(id, ver, ep, nonce, nl, ct, cl,
                                  pt, sizeof(pt), &pl) == ESP_OK) {
        ESP_LOGI(TAG, "row %s decrypted (%u bytes)", id, (unsigned)pl);
        send_row_to_p4(id, ver, pt, pl);
    } else {
        ESP_LOGW(TAG, "row %s dropped (tag fail or stale)", id);
    }
}

void net_config_ingest(const char *cfg, size_t len)
{
    (void)len;
    /* {"kdf":...,"salt":...,"wrapped":...,"ep":N,"ver":N} — take ep. */
    const char *p = strstr(cfg, "\"ep\"");
    if (!p) {
        return;
    }
    p = strchr(p + 4, ':');
    if (!p) {
        return;
    }
    uint32_t ep = (uint32_t)strtoul(p + 1, NULL, 10);
    extern void crypto_engine_set_epoch(uint32_t);
    crypto_engine_set_epoch(ep);
    /* Tell the P4 the epoch moved (CONFIG_VER). */
    bus_server_config_ver(ep);
    ESP_LOGI(TAG, "config: ep=%u", ep);
}
