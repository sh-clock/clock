/*
 * ota_engine.c — C61 OTA download + Ed25519-verified handoff to the P4
 * (§18.4: engine downloads, APP verifies against its per-device public
 * key and writes the image). Stage 2 (this file, v5.4): the /config
 * relay — the phone app publishes the device's Ed25519 verify key and
 * update offers via the Worker; the engine forwards them to the P4 as
 * authenticated v5.4/v5.5 bus frames. The engine itself NEVER verifies
 * signatures and holds no Ed25519 keys (§18.2).
 *
 * v5.5 (D2/D3/D4 audit fixes): every relayed OTA_KEY now carries a
 * monotonic epoch drawn from NVS "otakey"/"epoch" (incremented on
 * every relay, committed BEFORE the frame is sent so a lost frame
 * only burns an epoch — never reuses one) and MAC-bound into both
 * domain proofs; the P4 refuses epoch <= installed, closing the
 * key-rollback replay. "otapub" is strictly hex-validated before the
 * relay (a non-hex pair used to strtoul() to 0 and install an
 * all-zero key). OTA_AVAIL is sealed as bus_ota_avail_t — ver +
 * HMAC-SHA256(K_ota_bus, "otaavail"||ver_le(4)) — instead of a bare
 * unauthenticated u32.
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

#include "ota_engine.h"
#include "bus_proto.h"
#include "bus_server.h"

static const char *TAG = "ota";

#define NVS_NS      "clock"
#define NVS_OTA_BUS "ota_bus"   /* 32B: v5.4 K_ota_bus, set at pairing */
#define NVS_NS_EKEY "otakey"    /* v5.5: engine-side key epoch counter */
#define NVS_EPOCH   "epoch"     /* u32: monotonic, incremented per relay */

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
