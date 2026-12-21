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
#include <stdlib.h>
#include <esp_log.h>
#include <esp_timer.h>
#include <nvs.h>
#include <mbedtls/base64.h>

#include "net_client.h"
#include "crypto_engine.h"
#include "bus_proto.h"
#include "bus_server.h"

static const char *TAG = "netrows";

/* ct b64 cap after decode. Deliberate 8 KiB bound (T2-honest
 * deviation from §6's ROW_CT_MAX 64 KiB): the biggest legal §12/§13
 * row is a 16-event calendar bucket at ~2 KiB, 8 KiB covers it 4x,
 * and the P4-side reassembly buffer (BUS_ROW_REASM_MAX, bus_proto.h)
 * matches this bound so a chunked row can never exceed what the P4
 * accepts. Rows above it are dropped with a log, never truncated. */
#define CT_MAX 8192

/* Row id charset (§6: "ASCII, 1..64 chars, charset [a-z0-9:-]") — an
 * id from the manifest/envelope is spliced into a URL and onto the
 * bus; anything outside the spec charset is refused, not forwarded. */
static bool row_id_ok(const char *id)
{
    size_t n = strlen(id);
    if (n < 1 || n > 63) {
        return false;
    }
    for (size_t i = 0; i < n; i++) {
        char c = id[i];
        if (!((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') ||
              c == ':' || c == '-')) {
            return false;
        }
    }
    return true;
}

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

/* Extract a JSON string field's value (envelope "id"). The first
 * occurrence wins: in a §6/§9 envelope the id field precedes the b64
 * blobs, so a "\"id\"" inside a later value cannot shadow it (and a
 * hostile server that tries only misdirects its own row — wrong AAD
 * -> tag fail -> drop, T2). */
static bool extract_str_field(const char *env, const char *key,
                              char *out, size_t cap)
{
    char needle[8];
    snprintf(needle, sizeof(needle), "\"%s\"", key);
    const char *k = strstr(env, needle);
    if (!k) {
        return false;
    }
    const char *p = strchr(k + strlen(needle), ':');
    if (!p) {
        return false;
    }
    p++;
    while (*p == ' ' || *p == '\t' || *p == '\n' || *p == '\r') {
        p++;
    }
    if (*p != '"') {
        return false;
    }
    const char *q1 = p + 1;
    const char *q2 = strchr(q1, '"');
    if (!q2 || (size_t)(q2 - q1) >= cap) {
        return false;
    }
    memcpy(out, q1, (size_t)(q2 - q1));
    out[q2 - q1] = 0;
    return true;
}

/* Extract a JSON unsigned numeric field (envelope "ver"/"ep"). */
static bool extract_u32_field(const char *env, const char *key, uint32_t *out)
{
    char needle[8];
    snprintf(needle, sizeof(needle), "\"%s\"", key);
    const char *k = strstr(env, needle);
    if (!k) {
        return false;
    }
    const char *p = strchr(k + strlen(needle), ':');
    if (!p) {
        return false;
    }
    char *end = NULL;
    unsigned long v = strtoul(p + 1, &end, 10);
    if (end == p + 1 || v > 0xFFFFFFFFUL) {
        return false;
    }
    *out = (uint32_t)v;
    return true;
}

/* ---- ROWS_BATCH assembly ---------------------------------------------- */

/* Batch buffer: count(2) + up to 32 rows of {hdr(8) + id + blob}. Rows
 * are emitted per envelope immediately (small frames, no batching
 * complexity); the P4 applies them one by one. */
static void send_row_to_p4(const char *id, uint32_t ver, const uint8_t *pt, size_t pt_len)
{
    if (strlen(id) > 62) {
        ESP_LOGW(TAG, "row id too long (%u bytes) - dropped", (unsigned)strlen(id));
        return;
    }
    if (pt_len <= BUS_ROW_CHUNK_DATA_MAX) {
        /* 10 overhead + 2 cnt + 8 hdr + 64 id + 1024 = 1108 > BUS_RX_MAX(1104):
         * cap to what actually fits. (audit B4) */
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
        return;
    }
    /* v5.7 chunked ROWS_BATCH (bus_proto.h): a legal 16-event §12
     * bucket is ~2028 B of plaintext — more than one frame carries.
     * The row rides as a sequence of ROWS_BATCH chunk frames; the P4
     * reassembles (rows_batch_apply). Only oversized rows pay this
     * path (efficiency law: every smaller row still uses the plain
     * single frame above). */
    uint16_t id_len = (uint16_t)strlen(id);
    uint16_t off = 0;
    while (off < pt_len) {
        uint16_t n = (pt_len - off > BUS_ROW_CHUNK_DATA_MAX)
                   ? BUS_ROW_CHUNK_DATA_MAX
                   : (uint16_t)(pt_len - off);
        uint8_t frame[2 + sizeof(bus_row_chunk_t) + 64 + BUS_ROW_CHUNK_DATA_MAX];
        size_t o = 0;
        frame[o++] = BUS_ROWS_CHUNK_FLAG & 0xFF;
        frame[o++] = BUS_ROWS_CHUNK_FLAG >> 8;
        bus_row_chunk_t h = {
            .id_len = id_len,
            .chunk_off = off,
            .blob_len = (uint16_t)pt_len,
            .ver = ver,
        };
        memcpy(frame + o, &h, sizeof(h));
        o += sizeof(h);
        memcpy(frame + o, id, id_len);
        o += id_len;
        memcpy(frame + o, pt + off, n);
        o += n;
        bus_server_rows_batch(frame, (uint16_t)o);
        off += n;
    }
    ESP_LOGI(TAG, "row %s chunked to P4 (%u bytes in %u frames)", id,
             (unsigned)pt_len,
             (unsigned)((pt_len + BUS_ROW_CHUNK_DATA_MAX - 1) / BUS_ROW_CHUNK_DATA_MAX));
}

void net_rows_ingest(const char *env, size_t len)
{
    (void)len;
    /* Envelope (§9): {"id","ver","ep","nonce"<b64>,"ct"<b64>}. ver/ep
     * are taken from the ENVELOPE, not the manifest walk — the fetched
     * envelope is the authority for its own AAD (u8(len(id))||id||
     * u32be(ver)||u32be(ep), §6); a manifest that disagrees with its
     * envelope only misdirects itself (tag fail -> drop, T2). */
    char id[64] = { 0 };
    uint32_t ver = 0, ep = 0;
    if (!extract_str_field(env, "id", id, sizeof(id)) || !row_id_ok(id)) {
        ESP_LOGW(TAG, "envelope: bad id field");
        return;
    }
    if (!extract_u32_field(env, "ver", &ver) ||
        !extract_u32_field(env, "ep", &ep)) {
        ESP_LOGW(TAG, "row %s: bad ver/ep field", id);
        return;
    }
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
        ESP_LOGI(TAG, "row %s v%u ep%u decrypted (%u bytes)", id,
                 (unsigned)ver, (unsigned)ep, (unsigned)pl);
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
