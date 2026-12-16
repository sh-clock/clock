/*
 * ota_engine.c — C61 OTA download + handoff to the P4 (§18.4: the
 * ENGINE owns WiFi/LWIP/TLS and downloads the image; the APP alone
 * verifies the signature against its per-device public key and writes
 * the flash). The engine itself NEVER verifies signatures and holds no
 * Ed25519 keys (§18.2).
 *
 * Stage 2 (v5.4/v5.5): the /config relay — the phone app publishes
 * the device's Ed25519 verify key (otapub) and update offers (ota_ver)
 * via the Worker; the engine forwards them to the P4 as authenticated
 * bus frames.
 *
 * Stage 3 (v5.5 §18.4, D1 closure): the bus-streaming download. The
 * P4 app has NO network, so an accepted offer now answers with a MACed
 * BUS_T_OTA_START; the engine fetches the manifest
 * (CONFIG_CLOCK_OTA_URL_BASE/manifest.json: {"ver","size","url","sig"}
 * with strict-hex sig, exactly the format the retired P4-side direct
 * path parsed), downloads the image with esp_http_client streaming
 * reads and relays it as BEGIN -> BLOCK... -> COMMIT, one block at a
 * time under strict stop-and-wait flow control (the engine sends the
 * next frame only after the P4 acked the previous — per-step budgets:
 * BLOCK/COMMIT 5 s x 3, BEGIN 60 s x 2 because the P4 acks it only
 * after esp_ota_begin's synchronous slot erase, then BUS_T_OTA_ABORT).
 * All of it runs in a dedicated task
 * (8 KB stack): the bus rx task must never block on TLS.
 *
 * v5.5 (D2/D3/D4 audit fixes): every relayed OTA_KEY carries a
 * monotonic epoch drawn from NVS "otakey"/"epoch" (incremented on
 * every relay, committed BEFORE the frame is sent so a lost frame only
 * burns an epoch — never reuses one) and MAC-bound into both domain
 * proofs; the P4 refuses epoch <= installed, closing the key-rollback
 * replay. "otapub" is strictly hex-validated before the relay (a
 * non-hex pair used to strtoul() to 0 and install an all-zero key).
 * OTA_AVAIL is sealed as bus_ota_avail_t — ver + HMAC-SHA256(K_ota_bus,
 * "otaavail"||ver_le(4)) — instead of a bare unauthenticated u32.
 *
 * SPDX-License-Identifier: GPL-3.0
 */

#include <string.h>
#include <stdio.h>
#include <stdlib.h>
#include <ctype.h>
#include <esp_log.h>
#include <nvs.h>
#include <psa/crypto.h>
#include <esp_http_client.h>
#include <esp_crt_bundle.h>
#include <esp_heap_caps.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>
#include <freertos/queue.h>

#include "ota_engine.h"
#include "bus_proto.h"
#include "bus_server.h"

static const char *TAG = "ota";

#define NVS_NS      "clock"
#define NVS_OTA_BUS "ota_bus"   /* 32B: v5.4 K_ota_bus, set at pairing */
#define NVS_NS_EKEY "otakey"    /* v5.5: engine-side key epoch counter */
#define NVS_EPOCH   "epoch"     /* u32: monotonic, incremented per relay */

#ifndef CONFIG_CLOCK_OTA_URL_BASE
#define CONFIG_CLOCK_OTA_URL_BASE "https://clock.example.workers.dev/ota"
#endif

/* Stop-and-wait flow control (bus_proto.h §18.4), per step (D1-c):
 *  - BLOCK/COMMIT: 5 s covers a full esp_ota_write + the P4's frame
 *    round-trip with wide margin; 3 tries tolerates one lost frame AND
 *    one lost ACK.
 *  - BEGIN: the P4 acks only AFTER esp_ota_begin's synchronous slot
 *    erase (ALIGN_UP(size, erase_size) — typ ~2.4 s, worst ~32 s for a
 *    1 MB image, worse as images grow), so the old flat 5 s x 3 budget
 *    aborted routine BEGINs on 2-3 MB images. BEGIN gets a 60 s budget
 *    with 2 tries: a retry that lands after the erase is answered by
 *    the P4's idempotent BEGIN re-ack, so the second attempt only ever
 *    re-runs a full erase when the first frame never arrived at all. */
#define OTA_ACK_TIMEOUT_MS       5000
#define OTA_ACK_TRIES            3
#define OTA_ACK_BEGIN_TIMEOUT_MS 60000
#define OTA_ACK_BEGIN_TRIES      2

/* One update stream at a time; ACKs queue while the streaming task
 * works (depth is generous — stop-and-wait means at most a couple of
 * stale/duplicate acks can pile up). */
static QueueHandle_t s_acks;
static volatile bool s_streaming;

/* Stream accounting log rate limit (v5.5.1 observability): the FIRST
 * stream always logs, then at most one line per 30 s — a re-offered
 * failing update that loops the stream must not flood the console.
 * Only the (single) streaming task touches these (s_streaming above
 * serializes streams); the tick diff is wrap-safe. */
#define OTA_ACCT_PERIOD_MS 30000
static TickType_t s_acct_tick;
static bool s_acct_ever;

/* ---- crypto helpers ------------------------------------------------------ */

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

/* HMAC-SHA256(key, msg) == mac (P4's ota_update.c posture) — used to
 * authenticate BUS_T_OTA_START, the one control frame the engine
 * RECEIVES. */
static psa_status_t hmac_verify(const uint8_t key[32], const uint8_t *msg,
                                size_t msg_len, const uint8_t mac[32])
{
    psa_key_attributes_t a = PSA_KEY_ATTRIBUTES_INIT;
    psa_set_key_type(&a, PSA_KEY_TYPE_HMAC);
    psa_set_key_usage_flags(&a, PSA_KEY_USAGE_VERIFY_MESSAGE);
    psa_set_key_algorithm(&a, PSA_ALG_HMAC(PSA_ALG_SHA_256));
    psa_key_id_t id = 0;
    psa_status_t st = psa_import_key(&a, key, 32, &id);
    if (st == PSA_SUCCESS) {
        st = psa_mac_verify(id, PSA_ALG_HMAC(PSA_ALG_SHA_256),
                           msg, msg_len, mac, 32);
        psa_destroy_key(id);
    }
    return st;
}

/* K_ota_bus from the v5.4 pairing store. */
static bool load_k_ota_bus(uint8_t k[32])
{
    nvs_handle_t h;
    if (nvs_open(NVS_NS, NVS_READONLY, &h) != ESP_OK) {
        ESP_LOGW(TAG, "OTA frame not sent: no pairing store");
        return false;
    }
    size_t len = 32;
    bool ok = nvs_get_blob(h, NVS_OTA_BUS, k, &len) == ESP_OK && len == 32;
    nvs_close(h);
    if (!ok) {
        ESP_LOGW(TAG, "OTA frame not sent: K_ota_bus not enrolled (the "
                 "v5.4 pairing hook in setup_channel.c must store it)");
    }
    return ok;
}

/* v5.5 (D2): draw the next monotonic key epoch. Persisted BEFORE the
 * frame is sent: a lost/unanswered frame burns the epoch (harmless —
 * the P4 only ever checks strictly-greater), while an UNPERSISTED
 * increment could be reused and then refused forever, stranding key
 * updates. Fresh store reads 0 -> first relayed frame has epoch 1,
 * which the P4's fresh-device rule (installed 0, needs >= 1) accepts. */
static bool epoch_next(uint32_t *out)
{
    nvs_handle_t h;
    if (nvs_open(NVS_NS_EKEY, NVS_READWRITE, &h) != ESP_OK) {
        ESP_LOGE(TAG, "otakey NVS open failed — OTA_KEY not sent");
        return false;
    }
    uint32_t cur = 0;
    (void)nvs_get_u32(h, NVS_EPOCH, &cur);   /* missing key = fresh (0) */
    if (cur == UINT32_MAX) {
        nvs_close(h);
        ESP_LOGE(TAG, "key epoch exhausted (2^32 relays) — OTA_KEY not sent");
        return false;
    }
    uint32_t next = cur + 1;
    esp_err_t e = nvs_set_u32(h, NVS_EPOCH, next);
    if (e == ESP_OK) {
        e = nvs_commit(h);
    }
    nvs_close(h);
    if (e != ESP_OK) {
        ESP_LOGE(TAG, "key epoch NVS write failed: %d — OTA_KEY not sent", e);
        return false;
    }
    *out = next;
    return true;
}

/* ---- manifest fetch + parse (moved from the retired P4 direct path) ------ */

/* Exact-length hex -> nbytes; a stray trailing char rejects it (D3
 * posture: a non-hex value must never decode to a zeroed key/sig). */
static bool hex_decode(const char *hex, uint8_t *out, size_t nbytes)
{
    if (strlen(hex) != 2 * nbytes) {
        return false;
    }
    for (size_t i = 0; i < nbytes; i++) {
        int hi = isxdigit((unsigned char)hex[2 * i])
                   ? (isdigit((unsigned char)hex[2 * i])
                        ? hex[2 * i] - '0'
                        : (tolower((unsigned char)hex[2 * i]) - 'a' + 10))
                   : -1;
        int lo = isxdigit((unsigned char)hex[2 * i + 1])
                   ? (isdigit((unsigned char)hex[2 * i + 1])
                        ? hex[2 * i + 1] - '0'
                        : (tolower((unsigned char)hex[2 * i + 1]) - 'a' + 10))
                   : -1;
        if (hi < 0 || lo < 0) {
            return false;
        }
        out[i] = (uint8_t)((hi << 4) | lo);
    }
    return true;
}

/* Minimal manual JSON value scan (same posture as the /config relay —
 * no JSON dependency in the engine). Returns the char after
 * "\"key\":", NULL when absent. */
static const char *json_value(const char *js, const char *key)
{
    char pat[24];
    snprintf(pat, sizeof(pat), "\"%s\"", key);
    const char *p = strstr(js, pat);
    if (!p) {
        return NULL;
    }
    p = strchr(p + strlen(pat), ':');
    if (!p) {
        return NULL;
    }
    p++;
    while (*p == ' ' || *p == '\t') {
        p++;
    }
    return p;
}

static bool json_u32(const char *js, const char *key, uint32_t *out)
{
    const char *p = json_value(js, key);
    if (!p) {
        return false;
    }
    char *end = NULL;
    unsigned long v = strtoul(p, &end, 10);
    if (end == p) {
        return false;
    }
    *out = (uint32_t)v;
    return true;
}

/* Bare string value; backslash escapes are rejected (the manifest
 * carries plain-ASCII URLs and hex signatures, nothing that needs
 * escaping — an escaped one is a malformed manifest). */
static bool json_str(const char *js, const char *key, char *out, size_t cap)
{
    const char *p = json_value(js, key);
    if (!p || *p != '"') {
        return false;
    }
    p++;
    size_t n = 0;
    while (p[n] && p[n] != '"') {
        if (p[n] == '\\' || n + 1 >= cap) {
            return false;
        }
        out[n] = p[n];
        n++;
    }
    if (p[n] != '"') {
        return false;
    }
    out[n] = 0;
    return true;
}

/* GET one small JSON body (net_client.c net_get style, no auth header).
 * Reads the whole body in a loop — single reads truncate on any body
 * larger than one TCP segment. */
static esp_err_t http_get(const char *url, char *buf, size_t cap,
                          size_t *out_len)
{
    esp_http_client_config_t cfg = {
        .url = url,
        .crt_bundle_attach = esp_crt_bundle_attach,
        .timeout_ms = 15000,
        .buffer_size = 1024,
    };
    esp_http_client_handle_t c = esp_http_client_init(&cfg);
    if (!c) {
        return ESP_FAIL;
    }
    esp_err_t err = esp_http_client_open(c, 0);
    if (err != ESP_OK) {
        esp_http_client_cleanup(c);
        return err;
    }
    (void)esp_http_client_fetch_headers(c);
    int status = esp_http_client_get_status_code(c);
    if (status != 200) {
        esp_http_client_close(c);
        esp_http_client_cleanup(c);
        ESP_LOGW(TAG, "GET %s -> HTTP %d", url, status);
        return ESP_ERR_INVALID_STATE;
    }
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

/* ---- key provisioning relay (BUS_T_OTA_KEY) ------------------------------ */

/* Forward a (hex) verify key from /config to the P4 as BUS_T_OTA_KEY.
 * The engine cannot know the P4's install state, so it seals BOTH
 * domains (set + rot) over domain||epoch_le(4)||pub; the P4 enforces
 * the sticky rule AND the monotonic epoch on its side. */
void ota_engine_relay_key(const uint8_t pub[32])
{
    uint8_t k[32];
    if (!load_k_ota_bus(k)) {
        return;
    }
    uint32_t epoch = 0;
    if (!epoch_next(&epoch)) {
        return;
    }

    psa_crypto_init();
    bus_ota_key_t f;
    memcpy(f.pub, pub, 32);
    f.epoch = epoch;
    uint8_t msg[10 + 4 + 32];
    size_t mlen = bus_ota_key_mac_msg(msg, "otakey", 6, f.epoch, f.pub);
    psa_status_t st = hmac_compute(k, msg, mlen, f.hmac_set);
    if (st == PSA_SUCCESS) {
        mlen = bus_ota_key_mac_msg(msg, "otakey-rot", 10, f.epoch, f.pub);
        st = hmac_compute(k, msg, mlen, f.hmac_rot);
    }
    if (st != PSA_SUCCESS) {
        ESP_LOGE(TAG, "OTA_KEY HMAC failed: %ld — not sent", (long)st);
        return;
    }
    bus_server_ota_key(&f);
    ESP_LOGI(TAG, "OTA verify key relayed to the P4 (v5.5, epoch %u, "
             "both domains)", (unsigned)epoch);
}

#if defined(CONFIG_CLOCK_OTA_AUTO_CHECK) && CONFIG_CLOCK_OTA_AUTO_CHECK
/* v5.5 (D4): seal an update offer — ver + HMAC over
 * "otaavail"||ver_le(4) under K_ota_bus — so the P4 can drop any
 * unauthenticated offer. */
static bool ota_avail_build(uint32_t ver, bus_ota_avail_t *a)
{
    uint8_t k[32];
    if (!load_k_ota_bus(k)) {
        return false;
    }
    psa_crypto_init();
    a->ver = ver;
    uint8_t msg[12];
    size_t mlen = bus_ota_avail_mac_msg(msg, ver);
    if (hmac_compute(k, msg, mlen, a->hmac) != PSA_SUCCESS) {
        ESP_LOGE(TAG, "OTA_AVAIL HMAC failed — not sent");
        return false;
    }
    return true;
}
#endif /* CLOCK_OTA_AUTO_CHECK */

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
            /* D3: %64[^"] accepts any 64 non-quote chars — a non-hex
             * pair used to strtoul() to 0 and relay an ALL-ZERO key
             * with perfectly valid MACs. Strict hex gate first. */
            bool hex_ok = true;
            for (int i = 0; i < 64; i++) {
                if (!isxdigit((unsigned char)hex[i])) {
                    hex_ok = false;
                    break;
                }
            }
            if (hex_ok) {
                for (int i = 0; i < 32; i++) {
                    char tmp[3] = { hex[2 * i], hex[2 * i + 1], 0 };
                    pub[i] = (uint8_t)strtoul(tmp, NULL, 16);
                }
                ota_engine_relay_key(pub);
            } else {
                ESP_LOGW(TAG, "/config otapub is not 64 hex chars — "
                         "ignored, key not relayed");
            }
        } else {
            ESP_LOGW(TAG, "/config otapub malformed — ignored");
        }
    }
#if defined(CONFIG_CLOCK_OTA_AUTO_CHECK) && CONFIG_CLOCK_OTA_AUTO_CHECK
    p = strstr(cfg, "\"ota_ver\"");
    if (p) {
        uint32_t ver = (uint32_t)strtoul(p + 9, NULL, 10);
        if (ver > 0) {
            bus_ota_avail_t a;
            if (ota_avail_build(ver, &a)) {
                bus_server_ota_avail(&a);
                ESP_LOGI(TAG, "update offer relayed to the P4 "
                         "(ver %u, MACed v5.5)", (unsigned)ver);
            }
        }
    }
#endif
}

/* ---- §18.4 bus-streaming download ---------------------------------------- */

esp_err_t ota_engine_init(void)
{
    if (!s_acks) {
        s_acks = xQueueCreate(8, sizeof(bus_ota_ack_t));
        if (!s_acks) {
            return ESP_ERR_NO_MEM;
        }
    }
    ESP_LOGI(TAG, "ota engine ready (download role; P4 verifies + writes)");
#if defined(CONFIG_CLOCK_OTA_AUTO_CHECK) && CONFIG_CLOCK_OTA_AUTO_CHECK
    ESP_LOGI(TAG, "OTA auto-check ENABLED — /config ota_ver offers are "
             "relayed to the P4 as MACed BUS_T_OTA_AVAIL");
#else
    ESP_LOGI(TAG, "OTA auto-check DISABLED — no BUS_T_OTA_AVAIL is ever "
             "emitted and the P4 never sends OTA_START; a stock build "
             "updates only by enabling CONFIG_CLOCK_OTA_AUTO_CHECK and "
             "reflashing over cable");
#endif
    return ESP_OK;
}

/* bus_server RX: one P4 ack — just queued; the streaming task drains
 * it. Overflow (impossible under stop-and-wait) drops the oldest-free
 * path: xQueueSend from ISR-safe context not needed, from a task with
 * 0 timeout it simply fails and the ack is lost — the sender retries. */
void ota_engine_on_ack(const bus_ota_ack_t *a)
{
    if (s_acks) {
        (void)xQueueSend(s_acks, a, 0);
    }
}

/* Wait for the ack matching (what, seq). Stale/duplicate acks (e.g.
 * the P4 re-ack of a retried block) are drained while the remaining
 * timeout budget lasts. timeout_ms is the PER-STEP budget (D1-c:
 * BEGIN passes the long one — the P4 acks it only after
 * esp_ota_begin's synchronous slot erase). Returns 0 = acked ok,
 * 1 = refused (status in *status_out), -1 = timeout. */
static int ack_wait(uint8_t what, uint32_t seq, uint8_t *status_out,
                    uint32_t timeout_ms)
{
    TickType_t deadline = xTaskGetTickCount() +
                          pdMS_TO_TICKS(timeout_ms);
    while (1) {
        TickType_t now = xTaskGetTickCount();
        if ((int32_t)(now - deadline) >= 0) {
            return -1;
        }
        bus_ota_ack_t a;
        if (xQueueReceive(s_acks, &a, deadline - now) != pdTRUE) {
            return -1;
        }
        if (a.what != what) {
            continue;   /* stale ack of another step */
        }
        if (what == BUS_OTA_ACK_BLOCK && a.seq != seq) {
            continue;   /* stale ack of another block (retry echo) */
        }
        *status_out = a.status;
        return a.status == BUS_OTA_E_OK ? 0 : 1;
    }
}

/* Send one streamed frame and wait for its ACK, retrying the SAME
 * frame on timeout (every frame is deterministic, so a retry is
 * byte-identical — the P4's seq gate and idempotent BEGIN re-ack make
 * duplicate deliveries harmless). The (timeout_ms, tries) pair is the
 * PER-STEP budget (D1-c): BEGIN passes the long erase-aware budget,
 * BLOCK/COMMIT the short one. Returns 0 = acked ok, 1 = refused by
 * the P4, -1 = unreachable. */
#define STREAM_SEND_ACKED(name, send_expr, what, seq, timeout_ms, tries)     \
    ({                                                                       \
        int _r = 0;                                                          \
        for (int _attempt = 1; _attempt <= (tries); _attempt++) {             \
            send_expr;                                                       \
            uint8_t _status = BUS_OTA_E_OK;                                  \
            _r = ack_wait((what), (seq), &_status, (timeout_ms));           \
            if (_r == 0) {                                                   \
                break;                                                       \
            }                                                                \
            if (_r > 0) {                                                    \
                ESP_LOGW(TAG, "%s refused by the P4 (status 0x%02x) — "      \
                         "stream stopped", name, _status);                   \
                break;                                                       \
            }                                                                \
            ESP_LOGW(TAG, "%s ack timeout (%d/%d) — retrying", name,         \
                     _attempt, (tries));                                     \
        }                                                                    \
        _r;                                                                  \
    })

/* The streaming task: manifest -> image download -> BEGIN -> BLOCKs
 * -> COMMIT, all under stop-and-wait (bus_proto.h §18.4). arg is the
 * requested ver (uintptr). */
static void ota_stream_task(void *arg)
{
    uint32_t req_ver = (uint32_t)(uintptr_t)arg;
    uint8_t k_bus[32];
    bool have_key = load_k_ota_bus(k_bus);
    esp_http_client_handle_t http = NULL;
    uint8_t chunk[BUS_OTA_BLOCK_DATA_MAX];

    /* Observability baseline (v5.5.1): free heap at task entry — the
     * 8 KB task stack is already allocated (xTaskCreate at the START
     * site below), and none of the TLS/http allocations have started.
     * Reported at the single out: exit below, on success AND every
     * abort path. */
    size_t heap0 = heap_caps_get_free_size(MALLOC_CAP_DEFAULT);

    /* Drop stale acks from any previous stream before starting. */
    xQueueReset(s_acks);

    if (!have_key) {
        goto abort_manifest;   /* the START itself could not have been
                                * MAC-verified, but be honest anyway */
    }

    /* 1. Manifest: {"ver","size","url","sig"} — sig is the 64-byte
     * detached Ed25519 signature (hex) over the raw image. */
    {
        static char mf[1024];
        char murl[288];
        snprintf(murl, sizeof(murl), "%s/manifest.json",
                 CONFIG_CLOCK_OTA_URL_BASE);
        size_t mlen = 0;
        if (http_get(murl, mf, sizeof(mf), &mlen) != ESP_OK) {
            ESP_LOGW(TAG, "manifest fetch failed — update not streamed");
            goto abort_manifest;
        }
        uint32_t mver = 0, msize = 0;
        char url[256];
        char sighex[129];
        if (!json_u32(mf, "ver", &mver) || !json_u32(mf, "size", &msize) ||
            !json_str(mf, "url", url, sizeof(url)) ||
            !json_str(mf, "sig", sighex, sizeof(sighex))) {
            ESP_LOGW(TAG, "manifest malformed — update refused");
            goto abort_manifest;
        }
        if (msize == 0) {
            ESP_LOGW(TAG, "manifest size is 0 — update refused");
            goto abort_manifest;
        }
        if (mver != req_ver) {
            ESP_LOGW(TAG, "manifest ver %u != requested %u (stale offer?) "
                     "— manifest wins", (unsigned)mver, (unsigned)req_ver);
        }

        /* 2. Open the image: 200 + a content-length that must not
         * contradict the manifest size. */
        esp_http_client_config_t hc = {
            .url = url,
            .crt_bundle_attach = esp_crt_bundle_attach,
            .timeout_ms = 15000,
            .buffer_size = 1024,
            .keep_alive_enable = true,
        };
        http = esp_http_client_init(&hc);
        if (!http) {
            goto abort_download;
        }
        if (esp_http_client_open(http, 0) != ESP_OK) {
            goto abort_download;
        }
        int64_t clen = esp_http_client_fetch_headers(http);
        if (esp_http_client_get_status_code(http) != 200) {
            ESP_LOGW(TAG, "image url -> HTTP %d — update refused",
                     esp_http_client_get_status_code(http));
            goto abort_download;
        }
        if (clen >= 0 && (uint64_t)clen != msize) {
            ESP_LOGW(TAG, "content-length %lld != manifest %u — refused",
                     (long long)clen, (unsigned)msize);
            goto abort_download;
        }

        /* 3. BEGIN: metadata + signature, MACed under K_ota_bus. */
        bus_ota_begin_t b = { .ver = mver, .size = msize };
        if (!hex_decode(sighex, b.sig, sizeof(b.sig))) {
            ESP_LOGW(TAG, "manifest sig is not 128 hex chars — refused");
            goto abort_manifest;
        }
        {
            uint8_t msg[16];
            size_t n = bus_ota_begin_mac_msg(msg, mver, msize);
            if (hmac_compute(k_bus, msg, n, b.hmac) != PSA_SUCCESS) {
                ESP_LOGE(TAG, "OTA_BEGIN HMAC failed — not streamed");
                goto abort_manifest;
            }
        }
        {
            /* D1-c: BEGIN gets the erase-aware budget — the P4 acks it
             * only after esp_ota_begin's synchronous slot erase. */
            int r = STREAM_SEND_ACKED("OTA_BEGIN", bus_server_ota_begin(&b),
                                      BUS_OTA_ACK_BEGIN, 0,
                                      OTA_ACK_BEGIN_TIMEOUT_MS,
                                      OTA_ACK_BEGIN_TRIES);
            if (r == 1) {
                goto out;   /* P4 refused: it never armed, nothing to abort */
            }
            if (r != 0) {
                goto abort_acktimeout;
            }
        }
        ESP_LOGI(TAG, "streaming ver %u (%u bytes) to the P4",
                 (unsigned)mver, (unsigned)msize);

        /* 4. Blocks: read exactly BUS_OTA_BLOCK_DATA_MAX bytes per
         * frame (the last one may be short) and stop-and-wait each. */
        uint32_t seq = 0;
        uint32_t total = 0;
        while (total < msize) {
            size_t want = msize - total > BUS_OTA_BLOCK_DATA_MAX
                            ? BUS_OTA_BLOCK_DATA_MAX
                            : (size_t)(msize - total);
            size_t got = 0;
            while (got < want) {
                int r2 = esp_http_client_read(http, (char *)(chunk + got),
                                              (int)(want - got));
                if (r2 < 0) {
                    ESP_LOGE(TAG, "image download failed at +%u — "
                             "stream aborted", (unsigned)total);
                    goto abort_download;
                }
                if (r2 == 0) {
                    break;   /* EOF: short body caught below */
                }
                got += (size_t)r2;
            }
            if (got == 0) {
                break;
            }
            {
                int r = STREAM_SEND_ACKED("OTA_BLOCK",
                                          bus_server_ota_block(seq, chunk,
                                                               (uint16_t)got),
                                          BUS_OTA_ACK_BLOCK, seq,
                                          OTA_ACK_TIMEOUT_MS,
                                          OTA_ACK_TRIES);
                if (r == 1) {
                    goto out;   /* P4 refused: it tore down already */
                }
                if (r != 0) {
                    goto abort_acktimeout;
                }
            }
            total += (uint32_t)got;
            seq++;
        }
        if (total != msize) {
            ESP_LOGE(TAG, "image truncated: %u of %u bytes — aborted",
                     (unsigned)total, (unsigned)msize);
            goto abort_download;
        }

        /* 5. COMMIT: MAC binds ver + the exact block count. */
        {
            bus_ota_commit_t c = { .total_blocks = seq };
            uint8_t msg[17];
            size_t n = bus_ota_commit_mac_msg(msg, mver, seq);
            if (hmac_compute(k_bus, msg, n, c.hmac) != PSA_SUCCESS) {
                ESP_LOGE(TAG, "OTA_COMMIT HMAC failed — not sent");
                goto abort_acktimeout;
            }
            int r = STREAM_SEND_ACKED("OTA_COMMIT", bus_server_ota_commit(&c),
                                      BUS_OTA_ACK_COMMIT, 0,
                                      OTA_ACK_TIMEOUT_MS,
                                      OTA_ACK_TRIES);
            if (r == 1) {
                goto out;   /* the P4 verified and refused (it tore itself
                             * down); nothing left to abort there */
            }
            if (r != 0) {
                goto abort_acktimeout;
            }
        }
        ESP_LOGI(TAG, "update ver %u fully streamed and committed by "
                 "the P4", (unsigned)mver);
        goto out;
    }

abort_manifest:
    bus_server_ota_abort(BUS_OTA_A_MANIFEST);
    goto out;
abort_download:
    bus_server_ota_abort(BUS_OTA_A_DOWNLOAD);
    goto out;
abort_acktimeout:
    bus_server_ota_abort(BUS_OTA_A_ACKTIMEOUT);
    /* fall through */
out:
    if (http) {
        esp_http_client_close(http);
        esp_http_client_cleanup(http);
    }
    {
        /* v5.5.1 observability — the SINGLE exit for success and every
         * abort path: free heap before -> after (bytes) and the task's
         * stack high-water mark, read while the task still exists.
         * Rate-limited: first stream always, then one per 30 s
         * (wrap-safe signed tick diff). */
        TickType_t now = xTaskGetTickCount();
        if (!s_acct_ever ||
            (int32_t)(now - s_acct_tick) >=
                (int32_t)pdMS_TO_TICKS(OTA_ACCT_PERIOD_MS)) {
            s_acct_ever = true;
            s_acct_tick = now;
            size_t heap1 = heap_caps_get_free_size(MALLOC_CAP_DEFAULT);
            UBaseType_t hw = uxTaskGetStackHighWaterMark(NULL);
            ESP_LOGI(TAG, "ota stream accounting: free heap %u -> %u B "
                     "(%+d B), stack high-water %u words (x4 = %u B) "
                     "unused of 8192 B", (unsigned)heap0, (unsigned)heap1,
                     (int)(heap1 - heap0), (unsigned)hw,
                     (unsigned)(hw * 4));
        }
    }
    s_streaming = false;
    vTaskDelete(NULL);
}

/* bus_server RX (BUS_T_OTA_START): the P4 accepted an offer and asked
 * the engine to stream it. MAC-verify first (T2: a tampered request is
 * dropped without acknowledgement), then spawn the dedicated
 * streaming task — never block the bus rx task on TLS. */
void ota_engine_on_start(const bus_ota_start_t *s)
{
    if (!s_acks) {
        ESP_LOGW(TAG, "OTA_START dropped: engine not initialized");
        return;
    }
    uint8_t k[32];
    if (!load_k_ota_bus(k)) {
        return;
    }
    psa_crypto_init();
    uint8_t msg[12];
    size_t n = bus_ota_start_mac_msg(msg, s->ver);
    if (hmac_verify(k, msg, n, s->hmac) != PSA_SUCCESS) {
        ESP_LOGW(TAG, "OTA_START MAC mismatch — dropped, no ack");
        return;
    }
    if (s_streaming) {
        ESP_LOGW(TAG, "OTA_START ver %u ignored — a stream is running",
                 (unsigned)s->ver);
        return;
    }
    s_streaming = true;
    /* Stack accounting (v5.5.1 observability — kept at 8192 B): the
     * stream task's own locals are ~2.2 KB — chunk[1024], murl[288],
     * url[256], sighex[129], the BEGIN/COMMIT bodies (104/36 B) and
     * the small hmac msgs; the 1 KB manifest buffer is STATIC .bss,
     * not stack — TLS/http use heap, reported by the accounting log
     * at out: (free heap before->after + the stack high-water mark).
     * Bump rule: if a stream ever logs < 512 words (2048 B) unused,
     * RAISE this stack — do not shrink the buffers instead. */
    if (xTaskCreate(ota_stream_task, "ota_stream", 8192,
                    (void *)(uintptr_t)s->ver, 4, NULL) != pdPASS) {
        s_streaming = false;
        ESP_LOGE(TAG, "stream task alloc failed — OTA_START dropped");
        return;
    }
    ESP_LOGI(TAG, "update stream task started (ver %u requested)",
             (unsigned)s->ver);
}
