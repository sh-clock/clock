/*
 * setup_channel.c — X25519 setup channel over the P4<->C61 bus
 * (protocol v5.2 bootstrap + v5.3 wifi provisioning; replaces the
 * §8.5 stage-1 SoftAP stub).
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
 * v5.3 (bus_proto.h "setup TLVs"): the SETUP_REQUEST may additionally
 * carry the home wifi_ssid/wifi_pass as trailing TLVs sealed with
 * AES-256-GCM under K_aes — user PII never crosses the wire plaintext.
 * The engine persists them with the SAME NVS keys net_client.c reads
 * (clock/wifi_ssid, clock/wifi_pass), so the deferred net start after
 * pairing picks them up same-boot. The P4 derives K_aes transiently to
 * seal and wipes it right after (§18.2 still holds: no persistent app
 * keys). Apps without credentials send the plain v5.2 request; engines
 * without TLVs pair exactly as before — honest degradation both ways.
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
#define INFO_OTA  "clock-v5/ota/bus"   /* v5.4 K_ota_bus (bus_proto.h) */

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

/* --- v5.3: AES-256-GCM under K_aes ----------------------------------------
 * Same one-shot PSA pattern as crypto_engine.c (import key from RAM,
 * 12-byte nonce, 16-byte GCM tag appended to the ciphertext). The
 * sealed blob layout is nonce(12) || ct||tag — matching
 * crypto_engine_ws_encrypt's wire shape. Each personality links only
 * the half it uses (unused static functions are a -Werror here):
 * the P4 SEALS (aead_seal, below in the app personality), the C61
 * UNSEALS (aead_open, in the engine personality). */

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
/* v5.3 wifi provisioning — SAME namespace/keys net_client.c wifi_start()
 * reads, so the write below is picked up by the deferred net start with
 * no other file involved. */
#define NVS_WIFI_SSID "wifi_ssid"
#define NVS_WIFI_PASS "wifi_pass"
/* v5.4 OTA bus MAC key — ota_engine.c reads exactly this NVS pair to
 * seal BUS_T_OTA_KEY frames (bus_proto.h). */
#define NVS_OTA_BUS "ota_bus"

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

/* v5.3: AES-256-GCM unseal under K_aes — same one-shot PSA pattern as
 * crypto_engine.c (import key from RAM, 12-byte nonce, trailing GCM
 * tag part of the ciphertext input). A tag mismatch returns an error
 * and the credentials are dropped (same posture as a failed row tag,
 * T2). */
static psa_status_t aead_open(const uint8_t key[32], const uint8_t *aad,
                              size_t aad_len, const uint8_t *sealed,
                              size_t sealed_len, uint8_t *out,
                              size_t out_cap, size_t *out_len)
{
    if (!sealed || sealed_len < 12 + 16) {
        return PSA_ERROR_INVALID_ARGUMENT;
    }
    psa_key_attributes_t a = PSA_KEY_ATTRIBUTES_INIT;
    psa_set_key_type(&a, PSA_KEY_TYPE_AES);
    psa_set_key_bits(&a, 256);
    psa_set_key_usage_flags(&a, PSA_KEY_USAGE_DECRYPT);
    psa_set_key_algorithm(&a, PSA_ALG_GCM);
    psa_key_id_t id = 0;
    psa_status_t st = psa_import_key(&a, key, 32, &id);
    if (st != PSA_SUCCESS) {
        return st;
    }
    st = psa_aead_decrypt(id, PSA_ALG_GCM, sealed, 12, aad, aad_len,
                          sealed + 12, sealed_len - 12, out, out_cap,
                          out_len);
    psa_destroy_key(id);
    return st;
}

/* v5.3: unseal the trailing wifi TLVs off a verified SETUP_REQUEST and
 * persist them where net_client.c reads credentials. Best-effort by
 * design: a missing TLV set (v5.2 app), a bad GCM tag (tamper/corrupt)
 * or an NVS failure logs and leaves pairing intact — the engine simply
 * stays offline until creds arrive, exactly the pre-v5.3 posture.
 * Runs in the bus rx task AFTER crypto_engine_setup_install() so the
 * creds only land on a fully paired session; the deferred
 * net_client_start() (announce_task exit path) then reads them from
 * NVS on the SAME boot — no reboot, no notify frame needed. */
static void wifi_install_tlvs(const uint8_t *body, uint16_t len,
                              const uint8_t k_aes[32],
                              const uint8_t salt[32])
{
    const uint8_t *v_ssid = NULL, *v_pass = NULL;
    uint8_t ssid_len = 0, pass_len = 0;
    size_t off = sizeof(bus_setup_request_t);
    while (off < len) {
        uint8_t t, vl;
        const uint8_t *v;
        if (bus_setup_tlv_next(body, len, &off, &t, &v, &vl) != 0) {
            /* Malformed trailing bytes: stop the walk, keep pairing. */
            ESP_LOGW(TAG, "malformed setup TLV at %u — creds dropped",
                     (unsigned)off);
            return;
        }
        if (t == BUS_SETUP_TLV_WIFI_SSID && !v_ssid) {
            v_ssid = v;
            ssid_len = vl;
        } else if (t == BUS_SETUP_TLV_WIFI_PASS && !v_pass) {
            v_pass = v;
            pass_len = vl;
        }
        /* unknown types: skipped (self-describing length) */
    }
    if (!v_ssid) {
        return;   /* v5.2 request or creds withheld: nothing to do */
    }
    /* AAD = n1||n2 binds the sealed creds to this pairing session. */
    char ssid[33] = { 0 }, pass[65] = { 0 };
    size_t sl = 0, pl = 0;
    if (ssid_len < 12 + 16 + 1 ||   /* must unseal to >= 1 char */
        ssid_len > 12 + BUS_SETUP_WIFI_SSID_MAX + 16 ||
        aead_open(k_aes, salt, 32, v_ssid, ssid_len,
                  (uint8_t *)ssid, sizeof(ssid) - 1, &sl) != PSA_SUCCESS) {
        goto drop;
    }
    if (v_pass &&
        aead_open(k_aes, salt, 32, v_pass, pass_len,
                  (uint8_t *)pass, sizeof(pass) - 1, &pl) != PSA_SUCCESS) {
        goto drop;
    }
    if (!ssid[0]) {
        goto drop;   /* empty SSID is not a credential */
    }
    {
        nvs_handle_t h;
        if (nvs_open(NVS_NS, NVS_READWRITE, &h) != ESP_OK) {
            ESP_LOGE(TAG, "wifi NVS open failed — creds not stored");
            return;
        }
        esp_err_t e = nvs_set_str(h, NVS_WIFI_SSID, ssid);
        if (e == ESP_OK) {
            e = nvs_set_str(h, NVS_WIFI_PASS, pass);
        }
        if (e == ESP_OK) {
            e = nvs_commit(h);
        }
        nvs_close(h);
        if (e == ESP_OK) {
            ESP_LOGI(TAG, "wifi creds stored (sealed via setup channel) — "
                     "net start will pick them up");
            return;
        }
        ESP_LOGE(TAG, "wifi NVS write failed: %d", e);
        return;
    }
drop:
    /* Never acknowledge or retry — same posture as a failed row tag. */
    ESP_LOGW(TAG, "wifi TLV unseal failed — creds dropped, pairing stands");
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
    uint8_t k_ota_bus[32] = { 0 };   /* v5.4: K_ota_bus */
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
    /* v5.4: derive K_ota_bus alongside (same HKDF, info
     * "clock-v5/ota/bus") and store it where ota_engine.c reads it —
     * it seals the BUS_T_OTA_KEY relay frames (bus_proto.h). */
    st = x25519_hkdf(priv, r.pub, salt, sizeof(salt), INFO_OTA, k_ota_bus);
    if (st == PSA_SUCCESS) {
        nvs_handle_t oh;
        if (nvs_open(NVS_NS, NVS_READWRITE, &oh) == ESP_OK) {
            esp_err_t oe = nvs_set_blob(oh, NVS_OTA_BUS, k_ota_bus, 32);
            if (oe == ESP_OK) {
                oe = nvs_commit(oh);
            }
            nvs_close(oh);
            if (oe == ESP_OK) {
                ESP_LOGI(TAG, "K_ota_bus stored (OTA control MAC key)");
            } else {
                ESP_LOGE(TAG, "K_ota_bus NVS write failed: %d", oe);
            }
        } else {
            ESP_LOGE(TAG, "K_ota_bus NVS open failed — not stored");
        }
    } else {
        ESP_LOGE(TAG, "K_ota_bus derivation failed: %ld", (long)st);
    }
    /* v5.3: the same request may carry the sealed wifi creds — store
     * them now, BEFORE the announce task notices and calls
     * net_client_start() (which reads exactly these NVS keys). */
    wifi_install_tlvs(body, len, k_aes, salt);
    s_announce_on = false;   /* stop announcing; HEARTBEAT bit0 flips */
    ESP_LOGI(TAG, "paired — AES1 + AUTH_CLOCK derived on-device, saved to NVS");
out:
    psa_destroy_key(priv);
    memset(k_hmac, 0, sizeof(k_hmac));
    memset(k_aes, 0, sizeof(k_aes));
    memset(k_auth, 0, sizeof(k_auth));
    memset(k_ota_bus, 0, sizeof(k_ota_bus));
}

#else  /* ==== P4 / S3 tester personality ================================== */

#include "bus_client.h"
#include "display.h"
#include "ui_settings.h"   /* ui_settings_setup_update (was local extern) */
#include "ota_update.h"    /* v5.4: ota_update_enroll_bus_mac */
#include <nvs.h>

/* Fallback credential source when the app's NVS has none: burned into
 * the app build via menuconfig (Kconfig.projbuild). Empty default keeps
 * the exact v5.2 behavior (request without wifi TLVs). */
#ifndef CONFIG_CLOCK_WIFI_SSID
#define CONFIG_CLOCK_WIFI_SSID ""
#endif
#ifndef CONFIG_CLOCK_WIFI_PASS
#define CONFIG_CLOCK_WIFI_PASS ""
#endif

static bool s_p4_paired;
static bool s_announce_seen;
static char s_qr[128];     /* "shclock1|<pass32>|<pub64hex>" + NUL */
static char s_pass_ui[33];

/* D5 (v5.5): answer at most ONE SETUP_REQUEST per announce session.
 * The engine accepts only the FIRST valid request (its s_announce_on
 * latch, engine personality above) but every announce used to trigger
 * a fresh ephemeral dance + K_ota_bus re-enrollment HERE. Announces
 * repeat every 2 s and the HEARTBEAT bit0 "paired" flip lags up to a
 * heartbeat period, so the P4 routinely answered twice: the engine
 * kept the FIRST answer's K_ota_bus while the P4's LAST enrollment
 * overwrote NVS "otakey"/"busmac" — permanently stranded
 * (busmac != ota_bus; every OTA control frame then fails its MAC).
 * The engine draws n1 once per pairing session (setup_channel_start),
 * so latching the answered n1 covers the whole session: later
 * announces with the same n1 are ignored, a NEW session (fresh n1
 * after an engine reboot / NVS wipe) is answered as usual.
 *
 * Residual window, honestly: if our one answered request is lost on
 * the wire or the engine drops it (its NVS write fails, power cut),
 * the P4 will not answer again for that n1 and pairing stalls until
 * the engine reboots — a reboot draws a fresh session nonce and the
 * dance runs again. The P4 cannot tell "request lost, retry needed"
 * apart from "engine paired from my first answer" (the lagging
 * heartbeat is its only feedback), and re-answering is exactly what
 * stranded the key store before, so the latch stays. */
static uint8_t s_answered_n1[16];
static bool s_n1_answered;

/* v5.3: home wifi credentials for the engine. Source of truth on the
 * P4 is its OWN NVS "clock"/wifi_ssid+wifi_pass (same names as the
 * engine side — a future settings panel can write them there without
 * a rebuild); falls back to the build-time Kconfig pair. NVS capacity
 * is the full 33/65 bytes (string + NUL), unlike net_client.c's 32/64
 * quirk. Returns true when there is a non-empty SSID to ship. */
static bool wifi_get(char ssid[33], char pass[65])
{
    ssid[0] = pass[0] = '\0';
    nvs_handle_t h;
    if (nvs_open("clock", NVS_READONLY, &h) == ESP_OK) {
        size_t l = 33;   /* 32 chars + NUL (full wifi SSID capacity) */
        if (nvs_get_str(h, "wifi_ssid", ssid, &l) != ESP_OK) {
            ssid[0] = '\0';
        }
        l = 65;          /* 64 chars + NUL (full passphrase capacity) */
        if (nvs_get_str(h, "wifi_pass", pass, &l) != ESP_OK) {
            pass[0] = '\0';
        }
        nvs_close(h);
    }
    if (!ssid[0]) {
        /* No NVS creds — fall back to the build-time Kconfig PAIR
         * (atomic: never mix sources). Too-long values are ignored
         * rather than truncated: a cut passphrase connects to nothing
         * and would look like a pairing bug. */
        if (strlen(CONFIG_CLOCK_WIFI_SSID) > BUS_SETUP_WIFI_SSID_MAX ||
            strlen(CONFIG_CLOCK_WIFI_PASS) > BUS_SETUP_WIFI_PASS_MAX) {
            ESP_LOGW(TAG, "Kconfig wifi creds exceed %d/%d bytes — ignored",
                     BUS_SETUP_WIFI_SSID_MAX, BUS_SETUP_WIFI_PASS_MAX);
        } else {
            strlcpy(ssid, CONFIG_CLOCK_WIFI_SSID, 33);
            strlcpy(pass, CONFIG_CLOCK_WIFI_PASS, 65);
        }
    }
    return ssid[0] != '\0';
}

/* v5.3: AES-256-GCM seal under K_aes — same one-shot PSA pattern as
 * crypto_engine.c's ws_encrypt (fresh 12-byte nonce first, then
 * ct||tag; AAD authenticated but not encrypted). */
static psa_status_t aead_seal(const uint8_t key[32], const uint8_t *aad,
                              size_t aad_len, const uint8_t *pt,
                              size_t pt_len, uint8_t *out, size_t out_cap,
                              size_t *out_len)
{
    psa_key_attributes_t a = PSA_KEY_ATTRIBUTES_INIT;
    psa_set_key_type(&a, PSA_KEY_TYPE_AES);
    psa_set_key_bits(&a, 256);
    psa_set_key_usage_flags(&a, PSA_KEY_USAGE_ENCRYPT);
    psa_set_key_algorithm(&a, PSA_ALG_GCM);
    psa_key_id_t id = 0;
    psa_status_t st = psa_import_key(&a, key, 32, &id);
    if (st != PSA_SUCCESS) {
        return st;
    }
    esp_fill_random(out, 12);   /* fresh nonce per seal */
    st = psa_aead_encrypt(id, PSA_ALG_GCM, out, 12, aad, aad_len,
                          pt, pt_len, out + 12, out_cap - 12, out_len);
    psa_destroy_key(id);
    if (st != PSA_SUCCESS) {
        return st;
    }
    *out_len += 12;
    return PSA_SUCCESS;
}

/* v5.3: seal ssid+pass under K_aes as two trailing TLVs. Returns the
 * TLV area length, 0 when there is nothing to ship (v5.2 request). */
static size_t wifi_tlvs_build(psa_key_id_t eph, const uint8_t peer_pub[32],
                               const uint8_t salt[32],
                               uint8_t tlvs[BUS_SETUP_TLV_AREA_MAX])
{
    char ssid[33] = { 0 }, pass[65] = { 0 };
    if (!wifi_get(ssid, pass)) {
        return 0;
    }
    uint8_t k_aes[32] = { 0 };
    uint8_t v_ssid[12 + BUS_SETUP_WIFI_SSID_MAX + 16];
    uint8_t v_pass[12 + BUS_SETUP_WIFI_PASS_MAX + 16];
    size_t ns = 0, np = 0, o = 0;
    psa_status_t st = x25519_hkdf(eph, peer_pub, salt, 32, INFO_AES, k_aes);
    if (st == PSA_SUCCESS) {
        st = aead_seal(k_aes, salt, 32, (const uint8_t *)ssid, strlen(ssid),
                       v_ssid, sizeof(v_ssid), &ns);
    }
    if (st == PSA_SUCCESS) {
        st = aead_seal(k_aes, salt, 32, (const uint8_t *)pass, strlen(pass),
                       v_pass, sizeof(v_pass), &np);
    }
    memset(k_aes, 0, sizeof(k_aes));   /* §18.2: wiped right after the seal */
    if (st != PSA_SUCCESS) {
        ESP_LOGE(TAG, "wifi seal failed (%ld) — request goes out without creds",
                 (long)st);
        memset(ssid, 0, sizeof(ssid));
        memset(pass, 0, sizeof(pass));
        return 0;
    }
    o += bus_setup_tlv_encode(BUS_SETUP_TLV_WIFI_SSID, v_ssid,
                              (uint8_t)ns, tlvs + o, BUS_SETUP_TLV_AREA_MAX - o);
    o += bus_setup_tlv_encode(BUS_SETUP_TLV_WIFI_PASS, v_pass,
                              (uint8_t)np, tlvs + o, BUS_SETUP_TLV_AREA_MAX - o);
    memset(ssid, 0, sizeof(ssid));
    memset(pass, 0, sizeof(pass));
    ESP_LOGI(TAG, "wifi creds sealed into SETUP_REQUEST (AES-GCM under K_aes)");
    return o;
}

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
    /* D5: never answer the same announce session (n1) twice — see the
     * s_answered_n1 block above for why and for the residual window. */
    if (s_n1_answered &&
        memcmp(s_answered_n1, a->nonce, sizeof(s_answered_n1)) == 0) {
        return;   /* already answered this session */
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
        /* v5.3: seal the home wifi creds under K_aes as trailing TLVs
         * (only when the app actually has credentials — otherwise the
         * plain v5.2 request goes out, byte-identical to before). */
        uint8_t tlvs[BUS_SETUP_TLV_AREA_MAX];
        size_t tlvs_len = wifi_tlvs_build(eph, a->pub, salt, tlvs);
        bus_client_send_setup_request(&r, tlvs, (uint16_t)tlvs_len);
        /* D5: the request is on the wire — latch this announce session
         * NOW (the enroll below cannot be usefully retried: once the
         * engine pairs it ignores further requests). A local failure
         * BEFORE the send (x25519/hkdf above) does not latch, so the
         * next announce retries the dance. */
        memcpy(s_answered_n1, a->nonce, sizeof(s_answered_n1));
        s_n1_answered = true;
        /* v5.4: enroll K_ota_bus — derive it with info
         * "clock-v5/ota/bus" over the SAME shared secret the request
         * just proved, and hand it to ota_update (NVS "otakey"/
         * "busmac"). This is the ONE secret the P4 keeps from a
         * pairing; it MACs only the OTA control frames (§18.2 intact). */
        uint8_t k_ota_bus[32] = { 0 };
        if (x25519_hkdf(eph, a->pub, salt, sizeof(salt), INFO_OTA,
                        k_ota_bus) == PSA_SUCCESS) {
            ota_update_enroll_bus_mac(k_ota_bus);
        } else {
            ESP_LOGW(TAG, "K_ota_bus derivation failed — OTA control "
                     "frames unauthenticated until next pairing");
        }
        memset(k_ota_bus, 0, sizeof(k_ota_bus));
        ESP_LOGI(TAG, "SETUP_REQUEST sent (X25519 + HKDF + HMAC proof%s)",
                 tlvs_len ? " + sealed wifi TLVs" : "");
    } else {
        ESP_LOGE(TAG, "setup derivation failed: %ld", (long)st);
    }
    /* §18.2: the P4 holds no keys — the ephemeral key and the derived
     * secrets are discarded (K_aes lived only inside wifi_tlvs_build
     * for the seal and was wiped there); the session key (K_aes) is
     * owned entirely by the C61's WS sync channel. */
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
