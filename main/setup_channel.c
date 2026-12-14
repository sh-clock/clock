/*
 * setup_channel.c — X25519 setup channel over the P4<->C61 bus
 * (protocol v5.2 bootstrap; replaces the §8.5 stage-1 SoftAP stub).
 *
 * Native crypto ONLY. IDF 6.1.1 pins mbedTLS 4.1.1 which ships NO
 * classic crypto headers (no mbedtls/ecdh.h / gcm.h / hkdf.h) — PSA
 * Crypto is the one native path, already the pattern in
 * crypto_engine.c:
 *   - X25519: PSA_KEY_TYPE_ECC_KEY_PAIR(PSA_ECC_FAMILY_MONTGOMERY) at
 *     255 bits with PSA_ALG_ECDH ("performs X25519 when used with this
 *     curve" per psa/crypto_values.h); needs only the default-on
 *     CONFIG_MBEDTLS_ECP_DP_CURVE25519_ENABLED.
 *   - session keys: one-shot PSA_ALG_KEY_AGREEMENT(PSA_ALG_ECDH,
 *     PSA_ALG_HKDF(PSA_ALG_SHA_256)) derivation.
 *   - key confirmation: psa_mac_compute / psa_mac_verify (HMAC-SHA256).
 *
 * Flow (bus_proto.h v5.2): the C61 announces its static X25519 pub +
 * nonce + password while unprovisioned; the P4 answers with a fresh
 * ephemeral pub + nonce2 + HMAC proof; the C61 verifies and installs
 * AES1 + AUTH_CLOCK in NVS (derived on-device, NEVER transmitted).
 * The P4 discards its copies (§18.2: P4 holds no keys).
 *
 * Security properties (user plan, kept exactly): the QR is NOT
 * encrypted (out-of-channel artifact); the Worker sees only ciphertext;
 * wrong-key data fails its GCM tag and is dropped without
 * acknowledgement; replays are harmless (nonce-bound derivation).
 *
 * SPDX-License-Identifier: GPL-3.0
 */

#include <string.h>
#include <stdio.h>
#include <esp_log.h>
#include <esp_random.h>
#include <psa/crypto.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>

#include "setup_channel.h"

static const char *TAG = "setup";

#if defined(CONFIG_CLOCK_SETUP_CHANNEL) && CONFIG_CLOCK_SETUP_CHANNEL

/* --- native PSA X25519 helpers (both personalities) -------------------- */

#define ECC_TYPE PSA_KEY_TYPE_ECC_KEY_PAIR(PSA_ECC_FAMILY_MONTGOMERY)
#define ECC_BITS 255

#define INFO_HMAC "clock-v5/setup/hmac"
#define INFO_AES  "clock-v5/setup/aes"
#define INFO_AUTH "clock-v5/setup/auth"

/* Generate a fresh X25519 keypair (volatile PSA key); pub out is the
 * 32-byte Montgomery u-coordinate (little-endian). */
static psa_status_t x25519_gen(psa_key_id_t *id, uint8_t pub[32])
{
    psa_key_attributes_t a = PSA_KEY_ATTRIBUTES_INIT;
    psa_set_key_type(&a, ECC_TYPE);
    psa_set_key_bits(&a, ECC_BITS);
    psa_set_key_usage_flags(&a, PSA_KEY_USAGE_DERIVE | PSA_KEY_USAGE_EXPORT);
    psa_set_key_algorithm(&a, PSA_ALG_ECDH);
    psa_status_t st = psa_generate_key(&a, id);
    if (st != PSA_SUCCESS) {
        return st;
    }
    size_t n = 0;
    st = psa_export_public_key(*id, pub, 32, &n);
    if (st != PSA_SUCCESS || n != 32) {
        psa_destroy_key(*id);
        return st != PSA_SUCCESS ? st : PSA_ERROR_INVALID_ARGUMENT;
    }
    return PSA_SUCCESS;
}

/* out[32] = HKDF-SHA256(ikm = X25519(priv, peer_pub), salt, info) — the
 * agreement and the KDF are ONE native PSA operation. */
static psa_status_t x25519_hkdf(psa_key_id_t priv, const uint8_t peer_pub[32],
                                const uint8_t *salt, size_t salt_len,
                                const char *info, uint8_t out[32])
{
    psa_key_derivation_operation_t op = PSA_KEY_DERIVATION_OPERATION_INIT;
    psa_status_t st = psa_key_derivation_setup(
        &op, PSA_ALG_KEY_AGREEMENT(PSA_ALG_ECDH,
                                   PSA_ALG_HKDF(PSA_ALG_SHA_256)));
    if (st == PSA_SUCCESS) {
        st = psa_key_derivation_input_bytes(&op, PSA_KEY_DERIVATION_INPUT_SALT,
                                            salt, salt_len);
    }
    if (st == PSA_SUCCESS) {
        st = psa_key_derivation_key_agreement(
            &op, PSA_KEY_DERIVATION_INPUT_SECRET, priv, peer_pub, 32);
    }
    if (st == PSA_SUCCESS) {
        st = psa_key_derivation_input_bytes(&op, PSA_KEY_DERIVATION_INPUT_INFO,
                                            (const uint8_t *)info,
                                            strlen(info));
    }
    if (st == PSA_SUCCESS) {
        st = psa_key_derivation_output_bytes(&op, out, 32);
    }
    psa_key_derivation_abort(&op);
    return st;
}

#if defined(CONFIG_CLOCK_ENGINE_BUILD) && CONFIG_CLOCK_ENGINE_BUILD
/* ==== C61 engine personality ============================================ */

#include <nvs.h>

#include "bus_server.h"
#include "crypto_engine.h"
#include "net_client.h"
#include "ws_client.h"

#define NVS_NS    "clock"        /* same namespace as AES1/AUTH_CLOCK */
#define NVS_XPRIV "x25519_priv"  /* 32B blob: static identity private */
#define NVS_XPUB  "x25519_pub"   /* 32B blob: static identity public */
#define NVS_PASS  "setup_pass"   /* string: base32(20 random bytes) */

static uint8_t s_id_priv[32];
static uint8_t s_id_pub[32];
static char    s_pass[33];
static uint8_t s_n1[16];          /* pairing-session nonce */
static volatile bool s_announce_on;

/* base32 (RFC 4648, no padding) — pure encoding, not crypto.
 * 20 bytes -> exactly 32 chars. */
static void base32_enc(const uint8_t *in, size_t in_len, char *out)
{
    static const char A[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZ234567";
    size_t o = 0, bitbuf = 0, bits = 0;
    for (size_t i = 0; i < in_len; i++) {
        bitbuf = (bitbuf << 8) | in[i];
        bits += 8;
        while (bits >= 5) {
            out[o++] = A[(bitbuf >> (bits - 5)) & 0x1F];
            bits -= 5;
        }
    }
    out[o] = 0;
}

static psa_status_t x25519_import(const uint8_t priv[32], psa_key_id_t *id)
{
    psa_key_attributes_t a = PSA_KEY_ATTRIBUTES_INIT;
    psa_set_key_type(&a, ECC_TYPE);
    psa_set_key_bits(&a, ECC_BITS);
    psa_set_key_usage_flags(&a, PSA_KEY_USAGE_DERIVE);
    psa_set_key_algorithm(&a, PSA_ALG_ECDH);
    return psa_import_key(&a, priv, 32, id);
}

/* HMAC-SHA256(key, msg) verify — VERIFY_MESSAGE per slot policy. */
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

/* Load-or-create the persistent pairing identity (first boot).
 * NVS pattern matches crypto_engine.c (nvs_open on "clock", blobs +
 * commit + close). */
static bool identity_init(void)
{
    nvs_handle_t h;
    if (nvs_open(NVS_NS, NVS_READWRITE, &h) != ESP_OK) {
        return false;
    }
    size_t len = 32;
    if (nvs_get_blob(h, NVS_XPRIV, s_id_priv, &len) == ESP_OK && len == 32 &&
        nvs_get_blob(h, NVS_XPUB, s_id_pub, &len) == ESP_OK && len == 32) {
        len = sizeof(s_pass);
        if (nvs_get_str(h, NVS_PASS, s_pass, &len) == ESP_OK) {
            nvs_close(h);
            return true;
        }
    }
    /* First boot: static X25519 keypair + human password. */
    psa_key_id_t id = 0;
    psa_status_t st = x25519_gen(&id, s_id_pub);
    if (st != PSA_SUCCESS) {
        ESP_LOGE(TAG, "X25519 identity generate failed: %ld", (long)st);
        nvs_close(h);
        return false;
    }
    size_t n = 0;
    st = psa_export_key(id, s_id_priv, 32, &n);
    psa_destroy_key(id);
    if (st != PSA_SUCCESS || n != 32) {
        ESP_LOGE(TAG, "X25519 identity export failed: %ld", (long)st);
        nvs_close(h);
        return false;
    }
    uint8_t pw[20];
    esp_fill_random(pw, sizeof(pw));
    base32_enc(pw, sizeof(pw), s_pass);
    nvs_set_blob(h, NVS_XPRIV, s_id_priv, 32);
    nvs_set_blob(h, NVS_XPUB, s_id_pub, 32);
    nvs_set_str(h, NVS_PASS, s_pass);
    nvs_commit(h);
    nvs_close(h);
    ESP_LOGI(TAG, "new X25519 identity + pairing password generated");
    return true;
}

static void announce_task(void *arg)
{
    /* engine_main starts the bus server right after setup_channel —
     * give it a beat before the first TX (same pattern as the P4's sim
     * loopback task in bus_client.c). */
    vTaskDelay(pdMS_TO_TICKS(1000));
    bus_setup_announce_t a;
    memset(&a, 0, sizeof(a));
    memcpy(a.pub, s_id_pub, 32);
    memcpy(a.nonce, s_n1, 16);
    memcpy(a.pass, s_pass, sizeof(a.pass));
    while (s_announce_on) {
        bus_server_setup_announce(&a);
        vTaskDelay(pdMS_TO_TICKS(2000));   /* heartbeat cadence */
    }
    /* Pairing landed: engine_main deferred network duties while
     * unprovisioned (§18.2) — bring them up exactly as the provisioned
     * boot path does. Best effort, same as engine_main. */
    ESP_LOGI(TAG, "setup complete — starting network duties");
    if (net_client_start() != ESP_OK) {
        ESP_LOGE(TAG, "net_client_start failed after pairing");
    }
    ws_client_start();
    vTaskDelete(NULL);
}

void setup_channel_start(void)
{
    psa_crypto_init();
    if (!identity_init()) {
        return;   /* no identity => no pairing; retried next boot */
    }
    esp_fill_random(s_n1, sizeof(s_n1));   /* fixed per pairing session */
    s_announce_on = true;
    if (xTaskCreate(announce_task, "setupann", 4096, NULL, 4, NULL) != pdPASS) {
        s_announce_on = false;
        ESP_LOGE(TAG, "announce task alloc failed");
        return;
    }
    ESP_LOGI(TAG, "setup channel open (QR payload '%s|%s|<pub64hex>')",
             BUS_SETUP_QR_PREFIX, s_pass);
}

void setup_channel_on_request(const uint8_t *body, uint16_t len)
{
    if (!s_announce_on) {
        return;   /* already paired or channel never opened */
    }
    if (len < sizeof(bus_setup_request_t)) {
        ESP_LOGW(TAG, "short SETUP_REQUEST (%u bytes)", len);
        return;
    }
    bus_setup_request_t r;
    memcpy(&r, body, sizeof(r));

    uint8_t salt[32];   /* n1 || n2 */
    memcpy(salt, s_n1, 16);
    memcpy(salt + 16, r.nonce, 16);

    psa_key_id_t priv = 0;
    uint8_t k_hmac[32] = { 0 }, k_aes[32] = { 0 }, k_auth[32] = { 0 };
    psa_status_t st = x25519_import(s_id_priv, &priv);
    if (st != PSA_SUCCESS) {
        ESP_LOGE(TAG, "identity import failed: %ld", (long)st);
        return;
    }
    st = x25519_hkdf(priv, r.pub, salt, sizeof(salt), INFO_HMAC, k_hmac);
    if (st == PSA_SUCCESS) {
        st = hmac_verify(k_hmac, salt, sizeof(salt), r.hmac);
    }
    if (st != PSA_SUCCESS) {
        /* Wrong key / fabricated request: DROPPED, never acknowledged
         * (same posture as a failed row tag, T2). */
        ESP_LOGW(TAG, "SETUP_REQUEST MAC mismatch — dropped (wrong key)");
        goto out;
    }
    st = x25519_hkdf(priv, r.pub, salt, sizeof(salt), INFO_AES, k_aes);
    if (st == PSA_SUCCESS) {
        st = x25519_hkdf(priv, r.pub, salt, sizeof(salt), INFO_AUTH, k_auth);
    }
    if (st != PSA_SUCCESS) {
        ESP_LOGE(TAG, "setup key derivation failed: %ld", (long)st);
        goto out;
    }
    if (crypto_engine_setup_install(k_aes, k_auth) != ESP_OK) {
        ESP_LOGE(TAG, "NVS install failed");
        goto out;
    }
    s_announce_on = false;   /* stop announcing; HEARTBEAT bit0 flips */
    ESP_LOGI(TAG, "paired — AES1 + AUTH_CLOCK derived on-device, saved to NVS");
out:
    psa_destroy_key(priv);
    memset(k_hmac, 0, sizeof(k_hmac));
    memset(k_aes, 0, sizeof(k_aes));
    memset(k_auth, 0, sizeof(k_auth));
}

#else  /* ==== P4 / S3 tester personality ================================== */

#include "bus_client.h"
#include "display.h"
#include "ui_settings.h"   /* ui_settings_setup_update (was local extern) */

static bool s_p4_paired;
static bool s_announce_seen;
static char s_qr[128];     /* "shclock1|<pass32>|<pub64hex>" + NUL */
static char s_pass_ui[33];

static psa_status_t hmac_sha256(const uint8_t key[32], const uint8_t *msg,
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

/* state: 1 = QR active (unpaired), 2 = paired. Called from the bus rx
 * task — LVGL needs display_lock (same pattern as ROWS_BATCH in
 * bus_client.c). */
static void ui_notify(int state)
{
    display_lock();
    ui_settings_setup_update(state, s_qr[0] ? s_qr : NULL,
                             s_pass_ui[0] ? s_pass_ui : NULL);
    display_unlock();
}

void setup_channel_on_announce(const bus_setup_announce_t *a)
{
    s_announce_seen = true;
    if (s_p4_paired) {
        return;   /* stale announce after pairing landed */
    }
    /* A well-formed announce carries a full base32(20B) password; a
     * short pass would silently corrupt the QR payload offsets. */
    if (strnlen(a->pass, sizeof(a->pass)) != 32) {
        ESP_LOGW(TAG, "malformed SETUP_ANNOUNCE (pass len %d) — dropped",
                 (int)strnlen(a->pass, sizeof(a->pass)));
        return;
    }
    psa_crypto_init();
    psa_key_id_t eph = 0;
    uint8_t eph_pub[32];
    psa_status_t st = x25519_gen(&eph, eph_pub);
    if (st != PSA_SUCCESS) {
        ESP_LOGE(TAG, "ephemeral X25519 generate failed: %ld", (long)st);
        return;
    }
    bus_setup_request_t r;
    memset(&r, 0, sizeof(r));
    memcpy(r.pub, eph_pub, 32);
    esp_fill_random(r.nonce, 16);
    uint8_t salt[32];   /* n1 || n2 */
    memcpy(salt, a->nonce, 16);
    memcpy(salt + 16, r.nonce, 16);
    uint8_t k_hmac[32] = { 0 };
    st = x25519_hkdf(eph, a->pub, salt, sizeof(salt), INFO_HMAC, k_hmac);
    if (st == PSA_SUCCESS) {
        st = hmac_sha256(k_hmac, salt, sizeof(salt), r.hmac);
    }
    if (st == PSA_SUCCESS) {
        bus_client_send_setup_request(&r);
        ESP_LOGI(TAG, "SETUP_REQUEST sent (X25519 + HKDF + HMAC proof)");
    } else {
        ESP_LOGE(TAG, "setup derivation failed: %ld", (long)st);
    }
    /* §18.2: the P4 holds no keys — the ephemeral key and the derived
     * secret are discarded; the session key (K_aes) is owned entirely
     * by the C61's WS sync channel. */
    psa_destroy_key(eph);
    memset(k_hmac, 0, sizeof(k_hmac));

    /* QR material for the settings panel (format: bus_proto.h). */
    snprintf(s_qr, sizeof(s_qr), "%s|%.32s|", BUS_SETUP_QR_PREFIX, a->pass);
    static const char hex[] = "0123456789abcdef";
    for (int i = 0; i < 32; i++) {
        s_qr[42 + i * 2]     = hex[a->pub[i] >> 4];
        s_qr[42 + i * 2 + 1] = hex[a->pub[i] & 0xF];
    }
    s_qr[42 + 64] = '\0';   /* explicit: do not rely on BSS zero-init */
    snprintf(s_pass_ui, sizeof(s_pass_ui), "%.32s", a->pass);
    ui_notify(1);
}

void setup_channel_on_heartbeat(bool provisioned)
{
    if (provisioned) {
        if (!s_p4_paired) {
            s_p4_paired = true;
            ESP_LOGI(TAG, "engine provisioned — pairing complete");
            ui_notify(2);
        }
    } else if (s_p4_paired) {
        /* Engine lost its keys (NVS erase / re-pair): re-arm. */
        s_p4_paired = false;
        ESP_LOGW(TAG, "engine un-provisioned — re-arming pairing");
    }
}

/* Graceful degradation on the tester (no C61): if no SETUP_ANNOUNCE
 * arrives within CLOCK_SETUP_WAIT_SECONDS, log and continue with the
 * existing key source. The announce handler stays armed regardless. */
static void p4_wait_task(void *arg)
{
    vTaskDelay(pdMS_TO_TICKS(CONFIG_CLOCK_SETUP_WAIT_SECONDS * 1000));
    if (!s_announce_seen) {
        ESP_LOGI(TAG, "no SETUP_ANNOUNCE within %ds — no engine setup; "
                 "continuing with the existing key source",
                 CONFIG_CLOCK_SETUP_WAIT_SECONDS);
    }
    vTaskDelete(NULL);
}

esp_err_t setup_channel_p4_start(void)
{
    if (xTaskCreate(p4_wait_task, "setupwait", 3072, NULL, 4, NULL) != pdPASS) {
        return ESP_ERR_NO_MEM;
    }
    return ESP_OK;
}

#endif /* personality */

#else  /* feature off ------------------------------------------------------ */

void setup_channel_start(void)
{
    ESP_LOGW(TAG, "setup channel disabled (CLOCK_SETUP_CHANNEL=n)");
}

#endif /* CONFIG_CLOCK_SETUP_CHANNEL */
