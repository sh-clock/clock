/*
 * setup_channel.c — §8.5 setup channel (AES1 provisioning), bus
 * realization (protocol v5.8).
 *
 * §8.5 IS the normative source; the dance implemented here, exactly:
 *   1. CLI and clock each generate an EPHEMERAL X25519 keypair;
 *      exchange publics. (The engine's old v5.2 static NVS identity is
 *      GONE — per-session ephemeral only, private half in a volatile
 *      PSA slot, nothing pairing-related persisted but the QR
 *      password.)
 *   2. K_setup = HKDF-SHA256(ikm = X25519(shared), salt = "",
 *      info = "clock-v5/setup") — ONE key (the v5.2 n1||n2 salt and
 *      the /hmac /aes /auth splits are gone).
 *   3. SAS = first 4 bytes of HMAC-SHA256(K_setup, "sas") as 6
 *      zero-padded decimal digits — relayed to the P4 display
 *      (BUS_T_SAS_SHOW; the engine holds the secret, the P4 only
 *      shows digits), the CLI shows its own; the user compares and
 *      answers (BUS_T_SAS_CONFIRM). A mismatch tears the session down
 *      with a FRESH ephemeral.
 *   4. The CLI sends {"aes1":"<b64 32B>","auth_clock":"<hex64>"} (+
 *      optional sealed wifi extras) as AES-256-GCM(K_setup, fresh 12B
 *      nonce, payload, AAD = "setup"), relayed OPAQUELY by the P4
 *      (BUS_T_SETUP_SEALED — it holds no key that could open it).
 *   5. The engine unseals, persists AES1 + AUTH_CLOCK to NVS
 *      (crypto_engine.c key-ledger pattern), closes the channel and
 *      wipes every session secret. The P4 never sees either value —
 *      not even transiently: since v5.8 the app personality runs NO
 *      crypto in the pairing path at all (§18.3 "NO keys, NO crypto
 *      code").
 *
 * Native crypto ONLY (the §8.5 primitives are X25519 + HKDF + HMAC +
 * GCM — all PSA, mbedTLS 4.1.1; no new primitive was added for this).
 * Transport: §8.5 specifies SoftAP/BLE on the C61's radio; that radio
 * path does not exist in this repo, so the P4 relays the CLI's frames
 * over the bus as a COURIER (§18.5: the bus is on-board, physical, out
 * of scope; the §8.5 crypto is end-to-end CLI<->C61 regardless).
 *
 * Posture: everything failing auth (bad GCM tag, wrong AAD, tampered
 * nonce/ciphertext, malformed sealed JSON, wrong state, expired
 * window) is dropped WITHOUT acknowledgement (T2/L3). No frame ever
 * carries K_setup, AES1 or AUTH_CLOCK — the SAS digits are the
 * designed user-visible leakage.
 *
 * SPDX-License-Identifier: GPL-3.0
 */

#include <string.h>
#include <stdio.h>
#include <esp_log.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>
#include <freertos/semphr.h>

#include "setup_channel.h"

static const char *TAG = "setup";

#if defined(CONFIG_CLOCK_SETUP_CHANNEL) && CONFIG_CLOCK_SETUP_CHANNEL

#if defined(CONFIG_CLOCK_ENGINE_BUILD) && CONFIG_CLOCK_ENGINE_BUILD
/* ==== C61 engine personality ============================================ */

#include <nvs.h>
#include <esp_timer.h>
#include <esp_random.h>
#include <psa/crypto.h>

#include "bus_server.h"
#include "crypto_engine.h"
#include "net_client.h"
#include "ws_client.h"

#define NVS_NS        "clock"        /* same namespace as AES1/AUTH_CLOCK */
#define NVS_PASS      "setup_pass"   /* QR artifact (base32 of 20 random
                                      * bytes) — the ONLY thing the channel
                                      * persists; NO key material ever
                                      * touches NVS (§8.5) */
#define NVS_WIFI_SSID "wifi_ssid"   /* optional sealed-payload extras — the
                                      * SAME keys net_client.c wifi_start()
                                      * reads, so the deferred net start
                                      * after pairing picks them up on the
                                      * same boot */
#define NVS_WIFI_PASS "wifi_pass"

/* §2 SETUP_WINDOW: 60 s. One window bounds the WHOLE dance (request ->
 * SAS -> confirm -> sealed payload), measured from the SETUP_REQUEST. */
#define SETUP_WINDOW_MS (60u * 1000u)

/* §8.5 step 2, spelled exactly. */
#define INFO_SETUP "clock-v5/setup"

/* --- native PSA X25519 helpers (engine personality only) ---------------- */

#define ECC_TYPE PSA_KEY_TYPE_ECC_KEY_PAIR(PSA_ECC_FAMILY_MONTGOMERY)
#define ECC_BITS 255

/* Generate a fresh ephemeral X25519 keypair (volatile PSA slot; pub is
 * the 32-byte Montgomery u-coordinate, little-endian). §8.5 step 1. */
static psa_status_t x25519_gen(psa_key_id_t *id, uint8_t pub[32])
{
    psa_key_attributes_t a = PSA_KEY_ATTRIBUTES_INIT;
    psa_set_key_type(&a, ECC_TYPE);
    psa_set_key_bits(&a, ECC_BITS);
    psa_set_key_usage_flags(&a, PSA_KEY_USAGE_DERIVE);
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

/* §8.5 step 2: out[32] = HKDF-SHA256(ikm = X25519(priv, peer_pub),
 * salt = "", info = "clock-v5/setup") — the agreement and the KDF are
 * ONE native PSA operation. The SALT input is deliberately OMITTED:
 * PSA treats a missing salt as HashLen zero bytes (RFC 5869's
 * salt-not-provided default, HMAC-equivalent to salt = "") — the
 * exact pattern crypto_engine.c hkdf_info uses for its salt=""
 * derivations. */
static psa_status_t x25519_k_setup(psa_key_id_t priv,
                                   const uint8_t peer_pub[32],
                                   uint8_t out[32])
{
    psa_key_derivation_operation_t op = PSA_KEY_DERIVATION_OPERATION_INIT;
    psa_status_t st = psa_key_derivation_setup(
        &op, PSA_ALG_KEY_AGREEMENT(PSA_ALG_ECDH,
                                   PSA_ALG_HKDF(PSA_ALG_SHA_256)));
    if (st == PSA_SUCCESS) {
        st = psa_key_derivation_key_agreement(
            &op, PSA_KEY_DERIVATION_INPUT_SECRET, priv, peer_pub, 32);
    }
    if (st == PSA_SUCCESS) {
        st = psa_key_derivation_input_bytes(
            &op, PSA_KEY_DERIVATION_INPUT_INFO,
            (const uint8_t *)INFO_SETUP, strlen(INFO_SETUP));
    }
    if (st == PSA_SUCCESS) {
        st = psa_key_derivation_output_bytes(&op, out, 32);
    }
    psa_key_derivation_abort(&op);
    return st;
}

/* §8.5 step 3: SAS = first 4 bytes of HMAC-SHA256(K_setup, "sas") as
 * 6 zero-padded decimal digits. The 4 bytes are read as u32be and
 * rendered "%06u" of (v % 1000000) so EXACTLY SETUP_SAS_DIGITS (6, §2)
 * digits show — the only reading under which "6 zero-padded decimal
 * digits" is exact for an arbitrary 32-bit value (a plain "%06u" of
 * the full u32 could render up to 10 digits, contradicting §2). Both
 * ends compute the identical string; the user compares them. */
static void sas_digits(const uint8_t k_setup[32], char out[7])
{
    uint8_t mac[32] = { 0 };
    psa_key_attributes_t a = PSA_KEY_ATTRIBUTES_INIT;
    psa_set_key_type(&a, PSA_KEY_TYPE_HMAC);
    psa_set_key_usage_flags(&a, PSA_KEY_USAGE_SIGN_MESSAGE);
    psa_set_key_algorithm(&a, PSA_ALG_HMAC(PSA_ALG_SHA_256));
    psa_key_id_t id = 0;
    psa_status_t st = psa_import_key(&a, k_setup, 32, &id);
    if (st == PSA_SUCCESS) {
        size_t ml = 0;
        st = psa_mac_compute(id, PSA_ALG_HMAC(PSA_ALG_SHA_256),
                             (const uint8_t *)"sas", 3, mac, sizeof(mac), &ml);
        psa_destroy_key(id);
    }
    if (st != PSA_SUCCESS) {
        /* Fail-safe: zero mac digits then simply never match the
         * CLI's — the user rejects and the session restarts. */
        ESP_LOGE(TAG, "SAS HMAC failed: %ld", (long)st);
        memset(mac, 0, sizeof(mac));
    }
    uint32_t v = ((uint32_t)mac[0] << 24) | ((uint32_t)mac[1] << 16) |
                 ((uint32_t)mac[2] << 8) | (uint32_t)mac[3];
    snprintf(out, 7, "%06u", (unsigned)(v % 1000000u));
}

/* AES-256-GCM unseal under K_setup (§8.5 step 4) — one-shot PSA,
 * crypto_engine.c pattern: import key from RAM, 12-byte nonce, the
 * 16-byte GCM tag is the tail of the sealed input. Layout:
 * sealed = nonce(12) || ct || tag(16). */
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

/* --- session state (bus rx task + announce task; s_lock guards) --------- */

typedef enum {
    SETUP_ANNOUNCING = 0,   /* no CLI yet: broadcast the ephemeral pub */
    SETUP_AWAIT_CONFIRM,    /* K_setup derived + SAS shown; user comparing */
    SETUP_AWAIT_SEALED,     /* user confirmed; awaiting the CLI's seal */
} setup_state_t;

static SemaphoreHandle_t s_lock;
static psa_key_id_t s_eph;            /* volatile PSA slot, per session */
static uint8_t s_eph_pub[32];
static uint8_t s_n1[16];              /* pairing session id (UX only) */
static char s_pass[33];               /* QR artifact */
static uint8_t s_k_setup[32];         /* §8.5 K_setup — RAM only, wiped */
static setup_state_t s_state;
static volatile bool s_channel_on;   /* open while unprovisioned */
static uint64_t s_deadline_ms;        /* session deadline (SETUP_WINDOW) */

static uint64_t now_ms(void)
{
    return (uint64_t)(esp_timer_get_time() / 1000);
}

/* All session_* helpers run with s_lock held (or before it exists in
 * setup_channel_start, which is single-threaded). */
static void session_wipe_locked(void)
{
    if (s_eph) {
        psa_destroy_key(s_eph);
        s_eph = 0;
    }
    memset(s_k_setup, 0, sizeof(s_k_setup));
    memset(s_eph_pub, 0, sizeof(s_eph_pub));
    s_state = SETUP_ANNOUNCING;
    s_deadline_ms = 0;
}

/* Draw a FRESH pairing identity: ephemeral X25519 keypair (volatile
 * PSA slot) + session id. §8.5 step 1 — BOTH sides ephemeral, per
 * session; the previous session's secrets are destroyed first so a
 * rejected/expired session's K_setup can never be confirmed after a
 * restart. */
static bool session_new_locked(void)
{
    session_wipe_locked();
    psa_status_t st = x25519_gen(&s_eph, s_eph_pub);
    if (st != PSA_SUCCESS) {
        ESP_LOGE(TAG, "ephemeral X25519 generate failed: %ld", (long)st);
        return false;
    }
    esp_fill_random(s_n1, sizeof(s_n1));
    return true;
}

/* SETUP_WINDOW (§2, 60 s) from the SETUP_REQUEST; checked lazily on
 * every incoming frame and every announce iteration. Expiry tears the
 * session down (fresh ephemeral) but leaves the CHANNEL open while
 * the engine is unprovisioned — a missed window must not brick
 * pairing until reboot (the §15 re-provision trap). */
static void session_expire_locked(void)
{
    if (s_state != SETUP_ANNOUNCING && s_deadline_ms != 0 &&
        now_ms() > s_deadline_ms) {
        ESP_LOGW(TAG, "SETUP_WINDOW (%us) expired — session torn down, "
                 "fresh ephemeral", (unsigned)(SETUP_WINDOW_MS / 1000));
        session_new_locked();
    }
}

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

/* Load-or-create the QR password (NVS) — a stable, human-checkable
 * pairing artifact for the settings panel. The ONLY thing the
 * channel persists. */
static bool pass_init(void)
{
    nvs_handle_t h;
    if (nvs_open(NVS_NS, NVS_READWRITE, &h) != ESP_OK) {
        return false;
    }
    size_t len = sizeof(s_pass);
    if (nvs_get_str(h, NVS_PASS, s_pass, &len) == ESP_OK &&
        strnlen(s_pass, sizeof(s_pass)) == 32) {
        nvs_close(h);
        return true;
    }
    uint8_t pw[20];
    esp_fill_random(pw, sizeof(pw));
    base32_enc(pw, sizeof(pw), s_pass);
    esp_err_t e = nvs_set_str(h, NVS_PASS, s_pass);
    if (e == ESP_OK) {
        e = nvs_commit(h);
    }
    nvs_close(h);
    if (e != ESP_OK) {
        return false;
    }
    ESP_LOGI(TAG, "new pairing password generated (QR artifact)");
    return true;
}

/* --- sealed-payload JSON (§8.5 step 4, authenticated by the GCM tag) --- */

typedef struct {
    const char *aes1, *auth, *ssid, *pass;
    size_t aes1_l, auth_l, ssid_l, pass_l;
} sealed_fields_t;

static size_t jw_ws(const char *js, size_t len, size_t p)
{
    while (p < len && (js[p] == ' ' || js[p] == '\t' ||
                       js[p] == '\n' || js[p] == '\r')) {
        p++;
    }
    return p;
}

/* Read a JSON string starting at p (on the opening quote). Returns the
 * RAW span between the quotes and the position after the closing one.
 * Plain ASCII only: escapes and control chars are rejected — the
 * sealed payload is machine-generated text (an escaped value is
 * malformed and dropped). */
static bool jw_str(const char *js, size_t len, size_t p,
                   const char **val, size_t *val_len, size_t *next)
{
    if (p >= len || js[p] != '"') {
        return false;
    }
    p++;
    size_t end = p;
    while (end < len && js[end] != '"') {
        unsigned char c = (unsigned char)js[end];
        if (c == '\\' || c < 0x20) {
            return false;
        }
        end++;
    }
    if (end >= len) {
        return false;
    }
    *val = js + p;
    *val_len = end - p;
    *next = end + 1;
    return true;
}

/* Walk the flat sealed JSON object {"k":"v",...} IN ORDER. All §8.5
 * fields are top-level strings. Unknown keys are skipped (§5 forward
 * compatibility); the FIRST occurrence of a known key wins (a
 * duplicate can never override the real field). Strictly bounded;
 * rejects any malformed structure or trailing garbage. The content is
 * only ever read AFTER the GCM tag verified, so it is trusted CLI
 * output — this parser is about correctness, not trust. */
static bool sealed_json_parse(const char *js, size_t len, sealed_fields_t *f)
{
    memset(f, 0, sizeof(*f));
    size_t p = jw_ws(js, len, 0);
    if (p >= len || js[p] != '{') {
        return false;
    }
    p = jw_ws(js, len, p + 1);
    if (p < len && js[p] == '}') {
        p++;
    } else {
        while (p < len) {
            const char *key;
            size_t key_l, after_key;
            if (!jw_str(js, len, p, &key, &key_l, &after_key)) {
                return false;
            }
            p = jw_ws(js, len, after_key);
            if (p >= len || js[p] != ':') {
                return false;
            }
            p = jw_ws(js, len, p + 1);
            const char *val;
            size_t val_l, after_val;
            if (!jw_str(js, len, p, &val, &val_l, &after_val)) {
                return false;
            }
            if (key_l == 4 && !f->aes1 && memcmp(key, "aes1", 4) == 0) {
                f->aes1 = val;
                f->aes1_l = val_l;
            } else if (key_l == 10 && !f->auth &&
                       memcmp(key, "auth_clock", 10) == 0) {
                f->auth = val;
                f->auth_l = val_l;
            } else if (key_l == 9 && !f->ssid &&
                       memcmp(key, "wifi_ssid", 9) == 0) {
                f->ssid = val;
                f->ssid_l = val_l;
            } else if (key_l == 9 && !f->pass &&
                       memcmp(key, "wifi_pass", 9) == 0) {
                f->pass = val;
                f->pass_l = val_l;
            }
            /* unknown keys: skipped (self-describing) */
            p = jw_ws(js, len, after_val);
            if (p < len && js[p] == ',') {
                p = jw_ws(js, len, p + 1);
                continue;
            }
            if (p < len && js[p] == '}') {
                p++;
                break;
            }
            return false;
        }
    }
    return jw_ws(js, len, p) == len;
}

static int b64v(char c)
{
    if (c >= 'A' && c <= 'Z') {
        return c - 'A';
    }
    if (c >= 'a' && c <= 'z') {
        return c - 'a' + 26;
    }
    if (c >= '0' && c <= '9') {
        return c - '0' + 52;
    }
    if (c == '+') {
        return 62;
    }
    if (c == '/') {
        return 63;
    }
    return -1;
}

/* Strict standard base64 (RFC 4648, padded): decodes EXACTLY `want`
 * bytes or fails — length must be a multiple of 4, '=' only in the
 * final group's tail, no data after the padding. */
static bool b64_decode_exact(const char *in, size_t in_len, uint8_t *out,
                             size_t want)
{
    if (in_len < 4 || (in_len & 3u) != 0) {
        return false;
    }
    size_t groups = in_len >> 2;
    size_t pad = 0;
    if (in[in_len - 1] == '=') {
        pad++;
    }
    if (pad && in[in_len - 2] == '=') {
        pad++;
    }
    if (groups * 3 - pad != want) {
        return false;
    }
    size_t o = 0;
    for (size_t g = 0; g < groups; g++) {
        const char *q = in + g * 4;
        int v[4] = { 0 };
        for (int j = 0; j < 4; j++) {
            if ((size_t)(3 - j) < pad && g == groups - 1) {
                if (q[j] != '=') {
                    return false;
                }
            } else {
                if (q[j] == '=') {
                    return false;
                }
                v[j] = b64v(q[j]);
                if (v[j] < 0) {
                    return false;
                }
            }
        }
        uint32_t x = ((uint32_t)v[0] << 18) | ((uint32_t)v[1] << 12) |
                     ((uint32_t)v[2] << 6) | (uint32_t)v[3];
        uint8_t b3[3] = { (uint8_t)(x >> 16), (uint8_t)(x >> 8),
                          (uint8_t)(x) };
        size_t take = 3 - ((g == groups - 1) ? pad : 0);
        for (size_t k = 0; k < take; k++) {
            out[o++] = b3[k];
        }
    }
    return o == want;
}

/* Strictly LOWERCASE hex (§5: "Hex fields lowercase") — exactly 64
 * chars in, 32 bytes out. */
static bool hex32_decode(const char *in, uint8_t out[32])
{
    for (size_t i = 0; i < 64; i++) {
        int v;
        if (in[i] >= '0' && in[i] <= '9') {
            v = in[i] - '0';
        } else if (in[i] >= 'a' && in[i] <= 'f') {
            v = in[i] - 'a' + 10;
        } else {
            return false;
        }
        if ((i & 1u) == 0) {
            out[i >> 1] = (uint8_t)(v << 4);
        } else {
            out[i >> 1] |= (uint8_t)v;
        }
    }
    return true;
}

static void wifi_store(const char *ssid, const char *pass)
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
        ESP_LOGI(TAG, "wifi creds stored (inside the CLI's sealed "
                 "payload) — net start will pick them up");
    } else {
        ESP_LOGE(TAG, "wifi NVS write failed: %d", e);
    }
}

/* --- v5.11 (wave-7 F4): the acked K_ota_bus export ------------------------
 *
 * The v5.10 export was fire-and-forget: ota_update_enroll_bus_mac()
 * returns void, so a lost bus frame or a failed P4 NVS write left
 * engine=NEW key / P4=OLD (or no) key — a one-sided desync invisible
 * until the first OTA_AVAIL silently failed to authenticate, and then
 * only fixable by a full re-pair. The export is now a two-step dance:
 *
 *   engine: persist K_ota_bus (NVS) -> BUS_T_OTA_BUS_KEY(32 raw bytes)
 *   P4    : (ota task, off the bus rx path) enroll to NVS
 *           "otakey"/"busmac" -> BUS_T_OTA_BUS_KEY_ACK(8) = the first
 *           8 bytes of HMAC-SHA256(K_ota_bus, "ota-bus-ack") — a proof
 *           the P4 HOLDS the key, not merely that a frame arrived
 *   engine: verify the ack against its own stored key; on timeout or
 *           mismatch, re-export ONCE, then report the desync honestly.
 *
 * Contexts: sealed_install arms the dance from the bus rx task (with
 * s_lock held); the ack lands in the same bus rx task; a small watcher
 * task owns the timeout + the single re-export. The bus rx task must
 * NOT block on the ack — it is the thread that would receive it.
 * s_lock guards every s_kbus access; nobody holds it across a
 * blocking call (the watcher polls with vTaskDelay between takes), so
 * there is no deadlock. */
#define OTA_BUS_ACK_TIMEOUT_MS 2000   /* 20 x 100 ms polls; the P4's
                                       * enroll+ack is an NVS write away
                                       * (ms) — 2 s covers a busy ota
                                       * task with orders of margin */

static struct {
    uint8_t  key[32];       /* the exported K_ota_bus (RAM copy for the
                             * re-export; wiped when the dance settles) */
    uint8_t  expect[8];     /* HMAC(key, "ota-bus-ack")[0..8) — what a
                             * correct P4 ack must equal */
    volatile bool armed;    /* dance in flight (armed until settled) */
    volatile bool acked;    /* a VERIFYING ack was seen */
    volatile bool failed;   /* both exports went un-acked */
    volatile uint32_t gen;  /* arm counter: a watcher spawned for an
                             * earlier dance must neither re-export nor
                             * settle a newer one (re-pairing inside the
                             * previous dance's 2 x 2 s window — possible
                             * in-process, e.g. an NVS-erase + re-pair
                             * without reboot) */
} s_kbus;

setup_ota_bus_export_state_t setup_channel_ota_bus_export_state(void)
{
    if (s_kbus.acked) {
        return SETUP_OTA_BUS_CONFIRMED;
    }
    if (s_kbus.failed) {
        return SETUP_OTA_BUS_FAILED;
    }
    return s_kbus.armed ? SETUP_OTA_BUS_WAITING : SETUP_OTA_BUS_IDLE;
}

/* expect[8] = first 8 bytes of HMAC-SHA256(key, "ota-bus-ack") — the
 * same PSA one-shot idiom as sas_digits(). */
static bool ota_bus_ack_expect(const uint8_t key[32], uint8_t expect[8])
{
    uint8_t msg[11];
    size_t mlen = bus_ota_bus_ack_mac_msg(msg);
    uint8_t mac[32] = { 0 };
    psa_key_attributes_t a = PSA_KEY_ATTRIBUTES_INIT;
    psa_set_key_type(&a, PSA_KEY_TYPE_HMAC);
    psa_set_key_usage_flags(&a, PSA_KEY_USAGE_SIGN_MESSAGE);
    psa_set_key_algorithm(&a, PSA_ALG_HMAC(PSA_ALG_SHA_256));
    psa_key_id_t id = 0;
    psa_status_t st = psa_import_key(&a, key, 32, &id);
    if (st == PSA_SUCCESS) {
        size_t ml = 0;
        st = psa_mac_compute(id, PSA_ALG_HMAC(PSA_ALG_SHA_256),
                             msg, mlen, mac, sizeof(mac), &ml);
        psa_destroy_key(id);
    }
    if (st != PSA_SUCCESS) {
        ESP_LOGE(TAG, "K_ota_bus ack HMAC failed: %ld", (long)st);
        return false;
    }
    memcpy(expect, mac, 8);
    return true;
}

/* Watcher: owns the ack timeout and the single re-export. Spawned per
 * pairing with its GENERATION as the argument — if a new pairing arms
 * while an older dance is still waiting (possible in-process: NVS
 * erase + re-pair without a reboot), the older watcher must neither
 * re-export the new key nor settle/clobber the new dance's state: it
 * exits silently as soon as it sees a generation other than its own. */
static void ota_bus_ack_task(void *arg)
{
    const uint32_t my_gen = (uint32_t)(uintptr_t)arg;
    for (int attempt = 2; attempt >= 1; attempt--) {
        /* attempt 1 was the inline export from sealed_install; this
         * loop re-exports only for the retry. */
        if (attempt == 1) {
            xSemaphoreTake(s_lock, portMAX_DELAY);
            uint8_t key[32];
            memcpy(key, s_kbus.key, 32);
            bool mine = s_kbus.armed && !s_kbus.acked &&
                        s_kbus.gen == my_gen;
            xSemaphoreGive(s_lock);
            if (mine) {
                ESP_LOGW(TAG, "K_ota_bus ack timeout — re-exporting once "
                         "(wave-7 F4)");
                bus_server_ota_bus_key(key);
            }
            memset(key, 0, sizeof(key));
        }
        for (int i = 0; i < OTA_BUS_ACK_TIMEOUT_MS / 100; i++) {
            xSemaphoreTake(s_lock, portMAX_DELAY);
            bool done = s_kbus.acked || s_kbus.failed ||
                        s_kbus.gen != my_gen;
            xSemaphoreGive(s_lock);
            if (done) {
                break;
            }
            vTaskDelay(pdMS_TO_TICKS(100));
        }
        xSemaphoreTake(s_lock, portMAX_DELAY);
        bool superseded = s_kbus.gen != my_gen;
        bool ok = s_kbus.acked;
        bool dead = s_kbus.failed;
        xSemaphoreGive(s_lock);
        if (superseded) {
            vTaskDelete(NULL);   /* the newer watcher owns the dance */
        }
        if (ok || dead) {
            break;
        }
    }
    xSemaphoreTake(s_lock, portMAX_DELAY);
    if (s_kbus.gen != my_gen) {
        xSemaphoreGive(s_lock);
        vTaskDelete(NULL);   /* superseded between the check and here */
    }
    if (s_kbus.acked) {
        ESP_LOGI(TAG, "K_ota_bus enrollment CONFIRMED by the P4's ack "
                 "(proof-of-hold verified)");
    } else {
        s_kbus.failed = true;
        ESP_LOGE(TAG, "K_ota_bus export un-acked after retry — P4 "
                 "enrollment NOT proven; OTA control frames will not "
                 "authenticate until the next re-pair (wave-7 F4)");
    }
    s_kbus.armed = false;
    memset(s_kbus.key, 0, sizeof(s_kbus.key));
    memset(s_kbus.expect, 0, sizeof(s_kbus.expect));
    xSemaphoreGive(s_lock);
    vTaskDelete(NULL);
}

/* Validate + install a GCM-opened sealed payload. Returns true only
 * when AES1 + AUTH_CLOCK landed in NVS; on ANY failure the caller
 * keeps the session armed (silent drop, no ack — a CLI retries). */
static bool sealed_install(const char *js, size_t len)
{
    sealed_fields_t f;
    if (!sealed_json_parse(js, len, &f) || !f.aes1 || !f.auth) {
        return false;
    }
    uint8_t aes1[32] = { 0 }, auth[32] = { 0 };
    char ssid[33] = { 0 }, pass[65] = { 0 };
    bool ok = b64_decode_exact(f.aes1, f.aes1_l, aes1, 32);
    if (ok) {
        ok = f.auth_l == 64 && hex32_decode(f.auth, auth);
    }
    if (ok && f.ssid) {
        if (f.ssid_l < 1 || f.ssid_l > BUS_SETUP_WIFI_SSID_MAX) {
            ok = false;
        } else {
            memcpy(ssid, f.ssid, f.ssid_l);
        }
    }
    if (ok && f.pass) {
        if (f.pass_l > BUS_SETUP_WIFI_PASS_MAX) {
            ok = false;
        } else {
            memcpy(pass, f.pass, f.pass_l);
        }
    }
    if (!ok) {
        memset(aes1, 0, sizeof(aes1));
        memset(auth, 0, sizeof(auth));
        return false;
    }
    /* §8.5 step 5 via the existing key-ledger install (§3): NVS blob
     * pair + subkeys derived in RAM, exactly the layout
     * crypto_engine_init() reads at boot. */
    esp_err_t e = crypto_engine_setup_install(aes1, auth);
    memset(aes1, 0, sizeof(aes1));
    memset(auth, 0, sizeof(auth));
    if (e != ESP_OK) {
        return false;   /* NVS failure: session stays armed for a retry */
    }
    if (ssid[0]) {
        wifi_store(ssid, pass);
    }
    /* v5.10 (F4) / v5.11 (wave-7 F4): pairing completion is the ONLY
     * moment the OTA bus MAC key can be enrolled (the P4 is a §8.5
     * courier — it can derive nothing from this session). The ENGINE
     * generates K_ota_bus, keeps it in its own NVS under the exact key
     * ota_engine.c load_k_ota_bus() reads ("ota_bus" in namespace
     * "clock"), and exports the raw bytes to the P4 over the trusted
     * on-board bus (§18.5) — the one bus-scoped secret the P4 itself
     * needs (OTA handshake integrity, never a content key). Order
     * matters: persist FIRST, export only what persisted. Since v5.11
     * the export is ACKED (see the s_kbus block above): the P4 answers
     * with a proof-of-hold HMAC once its NVS write committed, and this
     * side re-exports once on timeout before reporting a desync — a
     * lost frame or failed P4 write can no longer leave the two stores
     * silently one-sided until the next re-pair. */
    {
        uint8_t kbus[32];
        esp_fill_random(kbus, sizeof(kbus));
        nvs_handle_t hk;
        esp_err_t ke = nvs_open(NVS_NS, NVS_READWRITE, &hk);
        if (ke == ESP_OK) {
            ke = nvs_set_blob(hk, "ota_bus", kbus, 32);
            if (ke == ESP_OK) {
                ke = nvs_commit(hk);
            }
            nvs_close(hk);
        }
        if (ke == ESP_OK) {
            bool ack_armed = false;
            if (ota_bus_ack_expect(kbus, s_kbus.expect)) {
                memcpy(s_kbus.key, kbus, 32);
                s_kbus.acked = false;
                s_kbus.failed = false;
                s_kbus.armed = true;
                s_kbus.gen++;
                ack_armed = true;
            } else {
                /* HMAC failure: export anyway (the P4 enroll is better
                 * than nothing) but do not arm a dance that can never
                 * verify — logged honestly, state stays IDLE. */
                ESP_LOGW(TAG, "K_ota_bus exported WITHOUT ack verification "
                         "(ack HMAC unavailable)");
            }
            bus_server_ota_bus_key(kbus);
            ESP_LOGI(TAG, "K_ota_bus generated + persisted + exported "
                     "(v5.10 §18.5)%s", ack_armed ? " — awaiting P4 ack" : "");
            if (ack_armed) {
                /* the watcher owns the 2 s timeout + the single
                 * re-export; its argument pins THIS dance's generation
                 * (see ota_bus_ack_task). */
                if (xTaskCreate(ota_bus_ack_task, "otabusack", 4096,
                                (void *)(uintptr_t)s_kbus.gen,
                                4, NULL) != pdPASS) {
                    s_kbus.armed = false;
                    s_kbus.failed = true;
                    memset(s_kbus.key, 0, sizeof(s_kbus.key));
                    ESP_LOGE(TAG, "K_ota_bus ack watcher alloc failed — "
                             "enrollment not proven (key was exported)");
                }
            }
        } else {
            ESP_LOGE(TAG, "K_ota_bus NVS write failed: %d — NOT exported "
                     "(OTA control frames stay fail-closed)", ke);
        }
        memset(kbus, 0, sizeof(kbus));
    }
    return true;
}

/* --- announce task ------------------------------------------------------ */

static void announce_task(void *arg)
{
    (void)arg;
    /* engine_main starts the bus server right after setup_channel —
     * give it a beat before the first TX (unchanged pattern). */
    vTaskDelay(pdMS_TO_TICKS(1000));
    bus_setup_announce_t a;
    memset(&a, 0, sizeof(a));
    while (1) {
        if (!s_lock) {
            break;
        }
        xSemaphoreTake(s_lock, portMAX_DELAY);
        if (!s_channel_on) {
            xSemaphoreGive(s_lock);
            break;
        }
        if (!s_eph) {
            /* ephemeral generation failed earlier — publishing an
             * all-zero pub would mislead the CLI; stay silent and let
             * the next boot retry (crypto failures are not
             * self-healing mid-boot). */
            xSemaphoreGive(s_lock);
            vTaskDelay(pdMS_TO_TICKS(2000));
            continue;
        }
        session_expire_locked();
        memcpy(a.pub, s_eph_pub, 32);
        memcpy(a.nonce, s_n1, 16);
        memcpy(a.pass, s_pass, sizeof(a.pass));
        xSemaphoreGive(s_lock);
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

/* --- public entry points (bus_server RX dispatches here) ---------------- */

void setup_channel_start(void)
{
    psa_crypto_init();
    if (!pass_init()) {
        ESP_LOGE(TAG, "QR password init failed — setup channel not opened");
        return;   /* retried next boot */
    }
    if (!session_new_locked()) {
        return;   /* crypto failure: retried next boot */
    }
    s_lock = xSemaphoreCreateMutex();
    if (!s_lock) {
        ESP_LOGE(TAG, "setup lock alloc failed");
        return;
    }
    s_channel_on = true;
    if (xTaskCreate(announce_task, "setupann", 4096, NULL, 4, NULL) != pdPASS) {
        s_channel_on = false;
        session_wipe_locked();
        vSemaphoreDelete(s_lock);
        s_lock = NULL;
        ESP_LOGE(TAG, "announce task alloc failed");
        return;
    }
    ESP_LOGI(TAG, "§8.5 setup channel open (ephemeral X25519, QR "
             "'%s|%s|<pub64hex>')", BUS_SETUP_QR_PREFIX, s_pass);
}

/* SETUP_REQUEST (the CLI's ephemeral pub, relayed by the P4): derive
 * K_setup + SAS, show the digits, await the user's confirm. */
void setup_channel_on_request(const uint8_t *body, uint16_t len)
{
    if (!s_lock) {
        return;
    }
    xSemaphoreTake(s_lock, portMAX_DELAY);
    do {
        if (!s_channel_on) {
            break;   /* already provisioned — silently ignored */
        }
        session_expire_locked();
        if (len < sizeof(bus_setup_request_t)) {
            ESP_LOGW(TAG, "short SETUP_REQUEST (%u bytes) — dropped", len);
            break;
        }
        if (s_state != SETUP_ANNOUNCING) {
            /* CLI retry / second CLI: restart the dance with a FRESH
             * ephemeral so the old session's K_setup+SAS can never be
             * confirmed after the restart. */
            ESP_LOGW(TAG, "SETUP_REQUEST mid-session — session restarted");
            if (!session_new_locked()) {
                break;
            }
        }
        uint8_t cli_pub[32];
        memcpy(cli_pub, body, sizeof(cli_pub));
        if (x25519_k_setup(s_eph, cli_pub, s_k_setup) != PSA_SUCCESS) {
            /* Bad peer point (e.g. all-zero pub) or PSA failure: reset
             * the session, keep announcing — fail-safe. */
            ESP_LOGW(TAG, "K_setup derivation failed — session reset");
            session_new_locked();
            break;
        }
        char digits[7];
        sas_digits(s_k_setup, digits);
        s_state = SETUP_AWAIT_CONFIRM;
        s_deadline_ms = now_ms() + SETUP_WINDOW_MS;
        /* §8.5 step 3 (split clock): relay the digits to the P4
         * display — the engine holds the secret, the P4 only shows 6
         * public digits. */
        bus_server_sas_show(digits);
        ESP_LOGI(TAG, "K_setup derived, SAS relayed to the display "
                 "(CLI shows its own digits)");
    } while (0);
    xSemaphoreGive(s_lock);
}

/* SAS_CONFIRM (the USER's answer, from the P4's confirm/deny buttons). */
void setup_channel_on_confirm(bool ok)
{
    if (!s_lock) {
        return;
    }
    xSemaphoreTake(s_lock, portMAX_DELAY);
    do {
        if (!s_channel_on) {
            break;
        }
        session_expire_locked();
        if (s_state != SETUP_AWAIT_CONFIRM) {
            break;   /* late/duplicate/spurious: no ack, no state change */
        }
        if (!ok) {
            /* §8.5: the digits do NOT match — tear the session down and
             * draw a FRESH ephemeral (a rejected session's K_setup/SAS
             * can never be confirmed afterwards). */
            ESP_LOGW(TAG, "SAS mismatch reported — session torn down, "
                     "fresh ephemeral");
            session_new_locked();
            break;
        }
        s_state = SETUP_AWAIT_SEALED;   /* ONE window covers the dance */
    } while (0);
    xSemaphoreGive(s_lock);
}

/* SETUP_SEALED (the CLI's sealed provisioning blob, relayed opaquely
 * by the P4). GCM-open under K_setup with AAD "setup"; on success
 * persist AES1 + AUTH_CLOCK (§8.5 steps 4-5) and close the channel. */
void setup_channel_on_sealed(const uint8_t *body, uint16_t len)
{
    if (!s_lock) {
        return;
    }
    xSemaphoreTake(s_lock, portMAX_DELAY);
    do {
        if (!s_channel_on) {
            break;
        }
        session_expire_locked();
        if (s_state != SETUP_AWAIT_SEALED) {
            ESP_LOGW(TAG, "sealed payload before SAS_CONFIRM — dropped, "
                     "no ack");
            break;
        }
        if (len < 12 + 16 || len > BUS_SETUP_SEALED_MAX) {
            ESP_LOGW(TAG, "sealed payload len %u out of bounds — dropped",
                     len);
            break;
        }
        /* static: the bus rx task is the only caller — keeps 512 B off
         * its 4 KB stack (net_rows.c buffer idiom). */
        static uint8_t pt[BUS_SETUP_SEALED_MAX];
        size_t pt_len = 0;
        if (aead_open(s_k_setup, (const uint8_t *)"setup", 5, body, len,
                      pt, sizeof(pt) - 1, &pt_len) != PSA_SUCCESS) {
            /* Wrong key / tampered ct or nonce / wrong AAD: silent drop
             * (T2/L3) — the session stays armed for a CLI retry. */
            ESP_LOGW(TAG, "sealed payload tag failed — dropped, no ack");
            break;
        }
        pt[pt_len] = 0;
        if (!sealed_install((const char *)pt, pt_len)) {
            ESP_LOGW(TAG, "sealed payload malformed — dropped, no ack");
            break;
        }
        ESP_LOGI(TAG, "pairing complete — AES1 + AUTH_CLOCK unsealed "
                 "under K_setup and persisted to NVS");
        s_channel_on = false;   /* announce task exits -> net duties */
        session_wipe_locked();  /* §8.5 step 5: close + wipe all secrets */
    } while (0);
    xSemaphoreGive(s_lock);
}

/* bus_server RX (BUS_T_OTA_BUS_KEY_ACK, v5.11 wave-7 F4): the P4's
 * proof it holds K_ota_bus. Exactly BUS_OTA_BUS_ACK_LEN bytes and a
 * byte-exact HMAC match count as the enrollment confirmation; a wrong
 * size or mismatch is logged and DROPPED — the recovery path is the
 * watcher's timeout re-export, never anything an unverified ack could
 * trigger (a wrong-key ack means the P4 enrolled an older key: the
 * re-export overwrites it with the current one). */
void setup_channel_on_ota_bus_ack(const uint8_t *body, uint16_t len)
{
    if (!s_lock) {
        return;
    }
    xSemaphoreTake(s_lock, portMAX_DELAY);
    do {
        if (!s_kbus.armed || s_kbus.acked || s_kbus.failed) {
            break;   /* late/duplicate ack after the dance settled */
        }
        if (len != BUS_OTA_BUS_ACK_LEN ||
            memcmp(body, s_kbus.expect, BUS_OTA_BUS_ACK_LEN) != 0) {
            ESP_LOGW(TAG, "K_ota_bus ack mismatch (len %u) — ignored, "
                     "retry budget owns the recovery", (unsigned)len);
            break;
        }
        s_kbus.acked = true;
    } while (0);
    xSemaphoreGive(s_lock);
}

#else  /* ==== P4 / S3 tester personality ================================== */

#include "bus_client.h"
#include "display.h"
#include "ui_settings.h"   /* ui_settings_setup_update / _setup_sas */

/* The P4 is a COURIER + display in the §8.5 pairing: it relays the
 * CLI's frames (SETUP_REQUEST / SETUP_SEALED) and renders the SAS
 * digits + the user's confirm/deny answer. It runs NO crypto here —
 * it never derives, holds or sees K_setup, AES1 or AUTH_CLOCK, not
 * even transiently (§18.3 / §8.5 "the P4 never sees either value").
 * The sealed blob crosses it as opaque AEAD ciphertext it has no key
 * to open. */

static bool s_p4_paired;
static bool s_announce_seen;
static bool s_ota_enroll_fail;   /* v5.11 wave-7 F4: this side's
                                  * K_ota_bus enroll failed (the ack we
                                  * sent was under a key that did NOT
                                  * land in NVS — or the enroll never
                                  * ran); OTA control frames will not
                                  * authenticate until a re-pair */
static char s_qr[128];     /* "shclock1|<pass32>|<pub64hex>" + NUL */
static char s_pass_ui[33];

/* state: 1 = QR active (unpaired), 2 = paired,
 * 3 = paired but the K_ota_bus enroll failed (v5.11 wave-7 F4 — the
 * engine's re-pair is the fix; surfaced so a "paired" clock does not
 * hide a dead OTA path). Called from the bus rx task and the P4 ota
 * task — LVGL needs display_lock (same pattern as ROWS_BATCH in
 * bus_client.c). */
static void ui_notify(int state)
{
    display_lock();
    ui_settings_setup_update(state, s_qr[0] ? s_qr : NULL,
                             s_pass_ui[0] ? s_pass_ui : NULL);
    display_unlock();
}

/* The pairing panel state implied by what we know right now. The
 * enroll result can land before the first provisioned heartbeat (the
 * export+ack round trip is ms, the heartbeat cadence 2 s), so the
 * heartbeat path must not blanket-overwrite a standing error. */
static int ui_pair_state(void)
{
    if (!s_p4_paired) {
        return 1;
    }
    return s_ota_enroll_fail ? 3 : 2;
}

/* bus_client RX (BUS_T_SAS_SHOW, §8.5 step 3): show the engine's 6 SAS
 * digits on the pairing panel next to the CLI's own digits — the user
 * compares them and answers with the panel's buttons, which send
 * BUS_T_SAS_CONFIRM. Called from the bus rx task under display_lock. */
void setup_channel_on_sas(const char digits[7])
{
    display_lock();
    ui_settings_setup_sas(digits);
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
    /* QR material only — the pub field is the engine's per-session
     * EPHEMERAL X25519 pub (§8.5 step 1): the QR is valid for THIS
     * pairing session; a new session rotates it (the engine tears
     * down + redraws on expiry/mismatch/restart). */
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
            ui_notify(ui_pair_state());
        }
    } else if (s_p4_paired) {
        /* Engine lost its keys (NVS erase / re-pair): re-arm. */
        s_p4_paired = false;
        s_ota_enroll_fail = false;   /* fresh dance, fresh enroll */
        ESP_LOGW(TAG, "engine un-provisioned — re-arming pairing");
    }
}

/* ota_update.c (P4 ota task), v5.11 wave-7 F4: the result of THIS
 * side's K_ota_bus enroll, reported per attempt (the engine re-exports
 * once on ack timeout, so a transient NVS failure may recover on the
 * second frame). ok=false surfaces on the pairing panel as state 3;
 * a later ok=true restores the paired panel. */
void setup_channel_ota_enroll_result(bool ok)
{
    if (ok) {
        if (!s_ota_enroll_fail) {
            return;
        }
        s_ota_enroll_fail = false;
        ESP_LOGI(TAG, "K_ota_bus enrollment recovered — pairing panel "
                 "restored");
    } else {
        if (s_ota_enroll_fail) {
            return;
        }
        s_ota_enroll_fail = true;
        ESP_LOGW(TAG, "K_ota_bus enroll FAILED — OTA control frames will "
                 "not authenticate until a re-pair");
    }
    if (s_p4_paired) {
        ui_notify(ui_pair_state());
    }
    /* not paired yet: the QR is still up; the standing error surfaces
     * when the provisioned heartbeat lands (ui_pair_state above). */
}

/* Graceful degradation on the tester (no C61): If no SETUP_ANNOUNCE
 * arrives within CLOCK_SETUP_WAIT_SECONDS, log and continue. The
 * announce handler stays armed regardless. */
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

/* ota_update.c references these behind the same feature guard; the
 * no-op keeps the link whole when the channel is compiled out. */
void setup_channel_ota_enroll_result(bool ok)
{
    (void)ok;
}

#endif /* CONFIG_CLOCK_SETUP_CHANNEL */
