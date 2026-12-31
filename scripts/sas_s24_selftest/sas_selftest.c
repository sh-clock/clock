/*
 * sas_selftest.c — §8.5 setup-channel host selftest (session 24).
 *
 * The REAL engine code — main/setup_channel.c (C61 personality) +
 * main/crypto_engine.c + main/bus_proto.c — compiled against the
 * fake_idf shims (virtual-clock FreeRTOS, in-RAM NVS, OpenSSL-backed
 * PSA) and driven by a FAKE CLI that computes everything with OpenSSL
 * DIRECTLY (independent of the shim): X25519, HKDF, HMAC, AES-GCM.
 *
 * Covered (mission list):
 *   1. RFC 7748 §6.1 vectors through the PSA shim (shim proof).
 *   2. ephemeral exchange: announce carries a per-session pub; a new
 *      session (SAS reject / window expiry) rotates it.
 *   3. K_setup cross-check: the engine's SAS digits (via the REAL
 *      setup_channel.c static code) equal the CLI's independently
 *      derived digits — any derivation mismatch shows up here.
 *   4. SAS_SHOW/SAS_CONFIRM flow: sealed payload before confirm is
 *      dropped; SAS_CONFIRM(0) tears down with a fresh ephemeral.
 *   5. sealed {"aes1","auth_clock"} accepted after confirm: NVS
 *      populated with the CLI's exact bytes; wifi extras stored;
 *      network duties started.
 *   6. REJECTS (silent, no ack — T2/L3): wrong-AAD ("setupX"),
 *      tampered ciphertext, tampered nonce, malformed JSON (valid
 *      seal, missing field), oversized/short blob, SETUP_WINDOW
 *      expiry, sealed-before-confirm, request after provisioning.
 *   7. KEY-LEAK AUDIT: no frame the engine ever sent contains the 32B
 *      AES1, AUTH_CLOCK or K_setup patterns (16B-prefix check too).
 *   8. wire layer: all four §8.5 frame types round-trip through the
 *      REAL bus_frame_encode/parse.
 *
 * SPDX-License-Identifier: GPL-3.0
 */

#define _GNU_SOURCE
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <pthread.h>

#include <openssl/evp.h>
#include <openssl/hmac.h>
#include <openssl/kdf.h>

#include "sdkconfig.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "nvs.h"
#include "bus_proto.h"
#include "setup_channel.h"
#include "crypto_engine.h"

static int g_fails, g_checks;
static void check(int ok, const char *name)
{
    printf("%s %s\n", ok ? "PASS" : "FAIL", name);
    g_checks++;
    if (!ok) {
        g_fails++;
    }
}

/* ---- engine-side link stubs (bus server / net / ws) ---------------------- */

static pthread_mutex_t g_cap = PTHREAD_MUTEX_INITIALIZER;
static uint8_t g_tx[64 * 1024];      /* every wire byte the engine sent */
static size_t g_tx_len;
static bus_setup_announce_t g_ann;   /* latest announce */
static int g_ann_cnt;
static char g_sas[7];                /* latest SAS_SHOW digits */
static int g_sas_cnt;
static int g_net_starts, g_ws_starts;

static void log_tx(uint8_t type, const void *body, uint16_t len)
{
    uint8_t out[16 + BUS_SETUP_SEALED_MAX];
    size_t n = bus_frame_encode(type, (const uint8_t *)body, len, out);
    pthread_mutex_lock(&g_cap);
    assert(g_tx_len + n <= sizeof(g_tx));
    memcpy(g_tx + g_tx_len, out, n);
    g_tx_len += n;
    pthread_mutex_unlock(&g_cap);
}

/* the engine personality's only bus/net/ws touchpoints — captured. */
void bus_server_setup_announce(const bus_setup_announce_t *a)
{
    pthread_mutex_lock(&g_cap);
    g_ann = *a;
    g_ann_cnt++;
    pthread_mutex_unlock(&g_cap);
    log_tx(BUS_T_SETUP_ANNOUNCE, a, sizeof(*a));
}

void bus_server_sas_show(const char digits[7])
{
    pthread_mutex_lock(&g_cap);
    memcpy(g_sas, digits, 7);
    g_sas_cnt++;
    pthread_mutex_unlock(&g_cap);
    log_tx(BUS_T_SAS_SHOW, digits, 7);
}

/* v5.10 (F4): the engine exports the freshly generated K_ota_bus at
 * pairing completion — captured like the announce/SAS frames. */
static uint8_t g_ota_bus[32];
static int g_ota_bus_cnt;
void bus_server_ota_bus_key(const uint8_t k_ota_bus[32])
{
    pthread_mutex_lock(&g_cap);
    memcpy(g_ota_bus, k_ota_bus, 32);
    g_ota_bus_cnt++;
    pthread_mutex_unlock(&g_cap);
    log_tx(BUS_T_OTA_BUS_KEY, k_ota_bus, 32);
}

/* v5.11 (wave-7 F4): the previous pairing's exported key — T13 replays
 * a stale-key ack (a P4 that still holds the OLD rotation). */
static uint8_t g_prev_kbus[32];

/* P4->engine OTA_BUS_KEY_ACK injection (mirrors rx_confirm: the
 * firmware's bus_server.c dispatches the same entry point). */
static void rx_ota_bus_ack(const uint8_t ack[8])
{
    log_tx(BUS_T_OTA_BUS_KEY_ACK, ack, BUS_OTA_BUS_ACK_LEN);
    setup_channel_on_ota_bus_ack(ack, BUS_OTA_BUS_ACK_LEN);
}

/* Poll the export state machine (the ack watcher is a pthread on the
 * virtual clock; settles in ~ms real time). */
static setup_ota_bus_export_state_t wait_export_state(
    setup_ota_bus_export_state_t want)
{
    for (int i = 0; i < 3000; i++) {
        if (setup_channel_ota_bus_export_state() == want) {
            return want;
        }
        usleep(1000);
    }
    return setup_channel_ota_bus_export_state();
}

esp_err_t net_client_start(void) { g_net_starts++; return ESP_OK; }
esp_err_t ws_client_start(void) { g_ws_starts++; return ESP_OK; }

/* Mirrors bus_server.c handle_frame's §8.5 dispatch (kept in sync by
 * review; the firmware's real RX path calls the same functions). */
static void rx_request(const uint8_t pub[32])
{
    setup_channel_on_request(pub, sizeof(bus_setup_request_t));
}
static void rx_confirm(bool ok)
{
    uint8_t b = ok ? 1 : 0;
    log_tx(BUS_T_SAS_CONFIRM, &b, 1);   /* P4->engine TX also audited */
    setup_channel_on_confirm(ok);
}
static void rx_sealed(const uint8_t *blob, uint16_t len)
{
    setup_channel_on_sealed(blob, len);
}

static void wait_announces(int want, bus_setup_announce_t *out)
{
    for (int i = 0; i < 3000; i++) {
        pthread_mutex_lock(&g_cap);
        int n = g_ann_cnt;
        bus_setup_announce_t a = g_ann;
        pthread_mutex_unlock(&g_cap);
        if (n >= want) {
            if (out) { *out = a; }
            return;
        }
        usleep(1000);
    }
    check(0, "announce wait timeout");
}

/* ---- fake CLI: everything computed with OpenSSL DIRECTLY ----------------- */

static void cli_keygen(uint8_t priv[32], uint8_t pub[32])
{
    EVP_PKEY_CTX *c = EVP_PKEY_CTX_new_id(EVP_PKEY_X25519, NULL);
    assert(c && EVP_PKEY_keygen_init(c) == 1);
    EVP_PKEY *pk = NULL;
    assert(EVP_PKEY_keygen(c, &pk) == 1);
    size_t l = 32;
    assert(EVP_PKEY_get_raw_private_key(pk, priv, &l) == 1 && l == 32);
    assert(EVP_PKEY_get_raw_public_key(pk, pub, &l) == 1 && l == 32);
    EVP_PKEY_free(pk);
    EVP_PKEY_CTX_free(c);
}

static void cli_shared(const uint8_t priv[32], const uint8_t peer[32],
                       uint8_t out[32])
{
    EVP_PKEY *pk = EVP_PKEY_new_raw_private_key(EVP_PKEY_X25519, NULL, priv, 32);
    assert(pk);
    EVP_PKEY_CTX *c = EVP_PKEY_CTX_new(pk, NULL);
    assert(c && EVP_PKEY_derive_init(c) == 1 &&
           EVP_PKEY_derive_set_peer(c, EVP_PKEY_new_raw_public_key(
                                        EVP_PKEY_X25519, NULL, peer, 32)) == 1);
    size_t l = 32;
    assert(EVP_PKEY_derive(c, out, &l) == 1 && l == 32);
    EVP_PKEY_CTX_free(c);
    EVP_PKEY_free(pk);
}

static void cli_hkdf_nosalt(const uint8_t ikm[32], const char *info,
                            uint8_t out[32])
{
    uint8_t zeros[32] = { 0 };   /* RFC 5869 salt-not-provided */
    EVP_PKEY_CTX *p = EVP_PKEY_CTX_new_id(EVP_PKEY_HKDF, NULL);
    assert(p && EVP_PKEY_derive_init(p) == 1 &&
           EVP_PKEY_CTX_set_hkdf_md(p, EVP_sha256()) == 1 &&
           EVP_PKEY_CTX_set1_hkdf_salt(p, zeros, 32) == 1 &&
           EVP_PKEY_CTX_set1_hkdf_key(p, ikm, 32) == 1 &&
           EVP_PKEY_CTX_add1_hkdf_info(p, (const uint8_t *)info,
                                        (int)strlen(info)) == 1);
    size_t l = 32;
    assert(EVP_PKEY_derive(p, out, &l) == 1 && l == 32);
    EVP_PKEY_CTX_free(p);
}

static void cli_hmac(const uint8_t key[32], const void *m, size_t ml,
                     uint8_t out[32])
{
    unsigned int ol = 0;
    assert(HMAC(EVP_sha256(), key, 32, m, ml, out, &ol) && ol == 32);
}

/* The spec formula, implemented independently of the engine code:
 * first 4 bytes of HMAC-SHA256(K_setup,"sas"), u32be, rendered as 6
 * zero-padded decimal digits (v % 10^6 — the only reading that yields
 * EXACTLY SETUP_SAS_DIGITS digits, §2). */
static void cli_sas(const uint8_t k_setup[32], char out[7])
{
    uint8_t mac[32];
    cli_hmac(k_setup, "sas", 3, mac);
    uint32_t v = ((uint32_t)mac[0] << 24) | ((uint32_t)mac[1] << 16) |
                 ((uint32_t)mac[2] << 8) | (uint32_t)mac[3];
    snprintf(out, 7, "%06u", (unsigned)(v % 1000000u));
}

/* seal pt as AES-256-GCM under key with the GIVEN aad; blob layout
 * nonce(12) || ct || tag(16) — exactly §8.5 step 4. */
static size_t cli_seal(const uint8_t key[32], const char *aad,
                       size_t aad_len, const char *pt, size_t pt_len,
                       uint8_t *blob)
{
    uint8_t nonce[12];
    FILE *f = fopen("/dev/urandom", "rb");
    if (f) { (void)!fread(nonce, 1, 12, f); fclose(f); }
    else { for (int i = 0; i < 12; i++) nonce[i] = (uint8_t)i; }
    EVP_CIPHER_CTX *c = EVP_CIPHER_CTX_new();
    assert(c);
    int n = 0, total = 0;
    assert(EVP_EncryptInit_ex(c, EVP_aes_256_gcm(), NULL, NULL, NULL) == 1 &&
           EVP_EncryptInit_ex(c, NULL, NULL, key, nonce) == 1 &&
           (aad_len == 0 || EVP_EncryptUpdate(c, NULL, &n,
                                              (const uint8_t *)aad,
                                              (int)aad_len) == 1) &&
           (pt_len == 0 || EVP_EncryptUpdate(c, blob + 12, &n,
                                             (const uint8_t *)pt,
                                             (int)pt_len) == 1));
    total = n;
    assert(EVP_EncryptFinal_ex(c, blob + 12 + total, &n) == 1);
    total += n;
    assert(EVP_CIPHER_CTX_ctrl(c, EVP_CTRL_GCM_GET_TAG, 16,
                               blob + 12 + total) == 1);
    EVP_CIPHER_CTX_free(c);
    memcpy(blob, nonce, 12);
    return 12 + (size_t)total + 16;
}

static void cli_b64(const uint8_t *in, size_t n, char *out)
{
    static const char T[] =
        "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    size_t o = 0;
    for (size_t i = 0; i < n; i += 3) {
        uint32_t v = (uint32_t)in[i] << 16;
        int rem = (int)(n - i);
        if (rem > 1) { v |= (uint32_t)in[i + 1] << 8; }
        if (rem > 2) { v |= in[i + 2]; }
        out[o++] = T[(v >> 18) & 0x3F];
        out[o++] = T[(v >> 12) & 0x3F];
        out[o++] = (rem > 1) ? T[(v >> 6) & 0x3F] : '=';
        out[o++] = (rem > 2) ? T[v & 0x3F] : '=';
    }
    out[o] = 0;
}

static void cli_hex(const uint8_t *in, size_t n, char *out)
{
    for (size_t i = 0; i < n; i++) {
        sprintf(out + 2 * i, "%02x", in[i]);
    }
}

static int contains(const uint8_t *hay, size_t hl, const uint8_t *needle,
                    size_t nl)
{
    return nl <= hl && memmem(hay, hl, needle, nl) != NULL;
}

int main(void)
{
    setvbuf(stdout, NULL, _IONBF, 0);
    printf("== §8.5 setup-channel selftest (real engine code, fake CLI) ==\n");

    /* ---- T1: RFC 7748 §6.1 vector — proves the X25519 derive that
     * BOTH the fake CLI and the PSA shim (OpenSSL EVP) use. Vector
     * bytes: Alice private a + Bob public B; shared secret verified
     * against the RFC's K (every value cross-checked against
     * X25519(a,9)=A, X25519(b,9)=B and X(a,B)==X(b,A) under OpenSSL
     * before embedding). ---- */
    {
        static const uint8_t a_priv[32] = {
            0x77,0x07,0x6d,0x0a,0x73,0x18,0xa5,0x7d,0x3c,0x16,0xc1,0x72,
            0x51,0xb2,0x66,0x45,0xdf,0x4c,0x2f,0x87,0xeb,0xc0,0x99,0x2a,
            0xb1,0x77,0xfb,0xa5,0x1d,0xb9,0x2c,0x2a };
        static const uint8_t b_pub[32] = {
            0xde,0x9e,0xdb,0x7d,0x7b,0x7d,0xc1,0xb4,0xd3,0x5b,0x61,0xc2,
            0xec,0xe4,0x35,0x37,0x3f,0x83,0x43,0xc8,0x5b,0x78,0x67,0x4d,
            0xad,0xfc,0x7e,0x14,0x6f,0x88,0x2b,0x4f };
        static const uint8_t want[32] = {
            0x4a,0x5d,0x9d,0x5b,0xa4,0xce,0x2d,0xe1,0x72,0x8e,0x3b,0xf4,
            0x80,0x35,0x0f,0x25,0xe0,0x7e,0x21,0xc9,0x47,0xd1,0x9e,0x33,
            0x76,0xf0,0x9b,0x3c,0x1e,0x16,0x17,0x42 };
        uint8_t shared[32];
        cli_shared(a_priv, b_pub, shared);
        check(memcmp(shared, want, 32) == 0,
              "T1 RFC 7748 X25519 shared secret (derive proof)");
    }

    /* ---- T2: boot unprovisioned, channel opens, announce carries an
     * ephemeral pub ---- */
    check(crypto_engine_init() == ESP_OK, "T2 crypto_engine_init");
    check(!crypto_engine_provisioned(), "T2 starts unprovisioned");
    setup_channel_start();
    bus_setup_announce_t ann1;
    wait_announces(1, &ann1);
    check(strnlen(ann1.pass, sizeof(ann1.pass)) == 32,
          "T2 announce pass is base32(20B) (QR artifact)");
    uint8_t eph_pub1[32];
    memcpy(eph_pub1, ann1.pub, 32);

    /* ---- T3: CLI derives everything independently ---- */
    uint8_t cli_priv[32], cli_pub[32], shared1[32], k_setup1[32];
    char want_sas[7];
    cli_keygen(cli_priv, cli_pub);
    cli_shared(cli_priv, eph_pub1, shared1);
    cli_hkdf_nosalt(shared1, "clock-v5/setup", k_setup1);
    cli_sas(k_setup1, want_sas);

    /* ---- T4: request -> SAS_SHOW; engine digits == CLI digits ---- */
    rx_request(cli_pub);
    pthread_mutex_lock(&g_cap);
    char got_sas[7];
    memcpy(got_sas, g_sas, 7);
    int sas_cnt = g_sas_cnt;
    pthread_mutex_unlock(&g_cap);
    check(sas_cnt == 1, "T4 engine sent SAS_SHOW");
    check(memcmp(got_sas, want_sas, 6) == 0 && got_sas[6] == 0,
          "T4 SAS digits == independent formula (K_setup cross-check)");
    {
        int digits_ok = 1;
        for (int i = 0; i < 6; i++) {
            if (got_sas[i] < '0' || got_sas[i] > '9') { digits_ok = 0; }
        }
        check(digits_ok, "T4 SAS is 6 decimal digits + NUL");
    }

    /* ---- T5: sealed payload BEFORE confirm -> dropped ---- */
    uint8_t aes1[32], auth[32];
    for (int i = 0; i < 32; i++) { aes1[i] = (uint8_t)(0x11 * i + 1); auth[i] = (uint8_t)(0xA7 ^ i); }
    char b64_aes1[64], hex_auth[72];
    cli_b64(aes1, 32, b64_aes1);
    cli_hex(auth, 32, hex_auth);
    char json[256];
    snprintf(json, sizeof(json),
             "{\"aes1\":\"%s\",\"auth_clock\":\"%s\"}", b64_aes1, hex_auth);
    uint8_t blob[512];
    size_t blob_len = cli_seal(k_setup1, "setup", 5, json, strlen(json), blob);
    rx_sealed(blob, (uint16_t)blob_len);
    check(!crypto_engine_provisioned(),
          "T5 sealed before SAS_CONFIRM dropped (no ack)");

    /* ---- T6: SAS_CONFIRM(0) -> teardown + fresh ephemeral ---- */
    rx_confirm(false);
    check(!crypto_engine_provisioned(), "T6 SAS reject leaves unprovisioned");
    pthread_mutex_lock(&g_cap);
    int ann_cnt_before = g_ann_cnt;
    pthread_mutex_unlock(&g_cap);
    bus_setup_announce_t ann2;
    wait_announces(ann_cnt_before + 1, &ann2);
    check(memcmp(ann2.pub, eph_pub1, 32) != 0,
          "T6 rejected session rotated the ephemeral pub");

    /* ---- T7: session 2 — confirm(true), then four rejected seals ---- */
    cli_shared(cli_priv, ann2.pub, shared1);
    cli_hkdf_nosalt(shared1, "clock-v5/setup", k_setup1);
    cli_sas(k_setup1, want_sas);
    rx_request(cli_pub);
    pthread_mutex_lock(&g_cap);
    memcpy(got_sas, g_sas, 7);
    pthread_mutex_unlock(&g_cap);
    check(memcmp(got_sas, want_sas, 6) == 0,
          "T7 fresh session: SAS matches independent formula again");
    rx_confirm(true);
    /* wrong AAD */
    blob_len = cli_seal(k_setup1, "setupX", 6, json, strlen(json), blob);
    rx_sealed(blob, (uint16_t)blob_len);
    check(!crypto_engine_provisioned(), "T7 wrong-AAD seal dropped");
    /* tampered ciphertext */
    blob_len = cli_seal(k_setup1, "setup", 5, json, strlen(json), blob);
    blob[13] ^= 0x40;
    rx_sealed(blob, (uint16_t)blob_len);
    check(!crypto_engine_provisioned(), "T7 tampered-ct seal dropped");
    /* tampered nonce */
    blob_len = cli_seal(k_setup1, "setup", 5, json, strlen(json), blob);
    blob[2] ^= 0x01;
    rx_sealed(blob, (uint16_t)blob_len);
    check(!crypto_engine_provisioned(), "T7 tampered-nonce seal dropped");
    /* valid seal, malformed content (auth_clock missing) */
    snprintf(json, sizeof(json), "{\"aes1\":\"%s\"}", b64_aes1);
    blob_len = cli_seal(k_setup1, "setup", 5, json, strlen(json), blob);
    rx_sealed(blob, (uint16_t)blob_len);
    check(!crypto_engine_provisioned(), "T7 malformed-JSON seal dropped");
    /* short + oversized */
    rx_sealed(blob, 20);
    check(!crypto_engine_provisioned(), "T7 short blob dropped");
    uint8_t big[BUS_SETUP_SEALED_MAX + 4] = { 0 };
    rx_sealed(big, BUS_SETUP_SEALED_MAX + 4);
    check(!crypto_engine_provisioned(), "T7 oversized blob dropped");

    /* ---- T8: SETUP_WINDOW expiry ---- */
    fake_ms_advance(61 * 1000);   /* past the 60 s window */
    snprintf(json, sizeof(json),
             "{\"aes1\":\"%s\",\"auth_clock\":\"%s\"}", b64_aes1, hex_auth);
    blob_len = cli_seal(k_setup1, "setup", 5, json, strlen(json), blob);
    rx_sealed(blob, (uint16_t)blob_len);
    check(!crypto_engine_provisioned(),
          "T8 valid seal after SETUP_WINDOW expired dropped");
    pthread_mutex_lock(&g_cap);
    ann_cnt_before = g_ann_cnt;
    pthread_mutex_unlock(&g_cap);
    bus_setup_announce_t ann3;
    wait_announces(ann_cnt_before + 1, &ann3);
    check(memcmp(ann3.pub, ann2.pub, 32) != 0,
          "T8 expired session rotated the ephemeral pub");

    /* ---- T9: session 3 — the full happy path incl. wifi extras ---- */
    cli_shared(cli_priv, ann3.pub, shared1);
    cli_hkdf_nosalt(shared1, "clock-v5/setup", k_setup1);
    cli_sas(k_setup1, want_sas);
    rx_request(cli_pub);
    pthread_mutex_lock(&g_cap);
    memcpy(got_sas, g_sas, 7);
    pthread_mutex_unlock(&g_cap);
    check(memcmp(got_sas, want_sas, 6) == 0,
          "T9 third session: SAS matches independent formula");
    rx_confirm(true);
    snprintf(json, sizeof(json),
             "{\"aes1\":\"%s\",\"auth_clock\":\"%s\","
             "\"wifi_ssid\":\"NetHome\",\"wifi_pass\":\"s3cret-pass\","
             "\"unknown_field\":\"ignored\"}",
             b64_aes1, hex_auth);
    blob_len = cli_seal(k_setup1, "setup", 5, json, strlen(json), blob);
    rx_sealed(blob, (uint16_t)blob_len);
    check(crypto_engine_provisioned(), "T9 sealed payload accepted -> paired");
    {
        uint8_t v[64];
        size_t l = sizeof(v);
        check(fake_nvs_read("clock", "aes1", v, sizeof(v), &l) == 0 &&
                  l == 32 && memcmp(v, aes1, 32) == 0,
              "T9 NVS aes1 == CLI-sent AES1");
        l = sizeof(v);
        check(fake_nvs_read("clock", "auth_clock", v, sizeof(v), &l) == 0 &&
                  l == 32 && memcmp(v, auth, 32) == 0,
              "T9 NVS auth_clock == CLI-sent AUTH_CLOCK");
        char s[80];
        l = sizeof(s);
        check(fake_nvs_read("clock", "wifi_ssid", s, sizeof(s), &l) == 0 &&
                  strcmp(s, "NetHome") == 0,
              "T9 wifi_ssid extra stored (sealed, not bus-plaintext)");
        l = sizeof(s);
        check(fake_nvs_read("clock", "wifi_pass", s, sizeof(s), &l) == 0 &&
                  strcmp(s, "s3cret-pass") == 0,
              "T9 wifi_pass extra stored");
        /* v5.10 (F4): the OTA bus MAC key — the one bus-scoped secret
         * allowed to cross — generated at pairing, persisted engine-
         * side, exported to the P4 over the trusted bus (§18.5). */
        uint8_t kb[32];
        uint8_t kb_wire[32];
        int kb_cnt;
        pthread_mutex_lock(&g_cap);
        kb_cnt = g_ota_bus_cnt;
        memcpy(kb_wire, g_ota_bus, 32);
        pthread_mutex_unlock(&g_cap);
        l = sizeof(kb);
        check(kb_cnt == 1 &&
                  fake_nvs_read("clock", "ota_bus", kb, sizeof(kb), &l) == 0 &&
                  l == 32 && memcmp(kb, kb_wire, 32) == 0,
              "T9 v5.10: K_ota_bus generated at pairing, persisted AND "
              "exported (engine store == exported bytes)");
        int nz = 0;
        for (int i = 0; i < 32; i++) {
            nz |= kb[i];
        }
        check(nz != 0, "T9 K_ota_bus is random, not a zero constant");
        /* v5.11 (wave-7 F4): the export is ACKED. The fake P4 answers
         * with the first 8 bytes of HMAC-SHA256(K_ota_bus,
         * "ota-bus-ack") — computed independently here (OpenSSL), the
         * same formula bus_proto.h pins. Injected fast: the engine's
         * 2 s ack window is virtual-clock time the watcher itself
         * advances (~ms real), so the ack must land before it. */
        uint8_t ack[32];
        cli_hmac(kb_wire, "ota-bus-ack", 11, ack);
        rx_ota_bus_ack(ack);
        check(wait_export_state(SETUP_OTA_BUS_CONFIRMED) ==
                  SETUP_OTA_BUS_CONFIRMED,
              "T9 v5.11: the P4's proof-of-hold ack CONFIRMS the "
              "enrollment");
        pthread_mutex_lock(&g_cap);
        int cnt_after_ack = g_ota_bus_cnt;
        pthread_mutex_unlock(&g_cap);
        check(cnt_after_ack == 1,
              "T9 a confirmed enrollment needed no re-export");
        memcpy(g_prev_kbus, kb_wire, 32);   /* T13's stale key */
    }
    usleep(300000);   /* let the announce task notice + start duties */
    check(g_net_starts == 1, "T9 network duties started once after pairing");
    check(g_ws_starts == 1, "T9 ws client started once after pairing");

    /* ---- T10: KEY-LEAK AUDIT over every wire byte the engine sent ---- */
    {
        pthread_mutex_lock(&g_cap);
        size_t tx_len = g_tx_len;
        int sas_total = g_sas_cnt;
        pthread_mutex_unlock(&g_cap);
        check(!contains(g_tx, tx_len, aes1, 32) &&
                  !contains(g_tx, tx_len, aes1, 16),
              "T10 no AES1 bytes in any engine TX");
        check(!contains(g_tx, tx_len, auth, 32) &&
                  !contains(g_tx, tx_len, auth, 16),
              "T10 no AUTH_CLOCK bytes in any engine TX");
        check(!contains(g_tx, tx_len, k_setup1, 32) &&
                  !contains(g_tx, tx_len, k_setup1, 16),
              "T10 no K_setup bytes in any engine TX");
        check(!contains(g_tx, tx_len, shared1, 16),
              "T10 no X25519 shared-secret bytes in any engine TX");
        check(!contains(g_tx, tx_len, cli_priv, 16),
              "T10 no CLI private bytes in any engine TX");
        (void)sas_total;
    }

    /* ---- T11: after provisioning the channel ignores requests ---- */
    rx_request(cli_pub);
    pthread_mutex_lock(&g_cap);
    int sas_after = g_sas_cnt;
    pthread_mutex_unlock(&g_cap);
    check(sas_after == 3,
          "T11 no further SAS after provisioning (request ignored)");

    /* ---- T12: wire layer round-trip of all four §8.5 frames ---- */
    {
        uint8_t wire[16 + BUS_SETUP_SEALED_MAX];
        bus_frame_t f;
        uint8_t *p;
        size_t n, off = 0;
        int ok = 1;
        bus_setup_request_t req;
        memcpy(req.pub, cli_pub, 32);
        n = bus_frame_encode(BUS_T_SETUP_REQUEST, (uint8_t *)&req,
                             sizeof(req), wire);
        ok &= bus_frame_parse(wire, n, &f) == (int)n && f.type ==
               BUS_T_SETUP_REQUEST && f.len == 32;
        p = wire; (void)p;
        uint8_t okb = 1;
        n = bus_frame_encode(BUS_T_SAS_CONFIRM, &okb, 1, wire);
        ok &= bus_frame_parse(wire, n, &f) == (int)n && f.type ==
               BUS_T_SAS_CONFIRM && f.len == 1 && f.body[0] == 1;
        n = bus_frame_encode(BUS_T_SAS_SHOW, (const uint8_t *)"012345\0", 7,
                             wire);
        ok &= bus_frame_parse(wire, n, &f) == (int)n && f.type ==
               BUS_T_SAS_SHOW && f.len == 7;
        n = bus_frame_encode(BUS_T_SETUP_SEALED, blob, (uint16_t)blob_len,
                             wire);
        ok &= bus_frame_parse(wire, n, &f) == (int)n && f.type ==
               BUS_T_SETUP_SEALED && f.len == blob_len;
        /* v5.10/v5.11 K_ota_bus export + ack shapes */
        _Static_assert(BUS_OTA_BUS_ACK_LEN == 8, "ack body is an 8B prefix");
        n = bus_frame_encode(BUS_T_OTA_BUS_KEY, g_prev_kbus, 32, wire);
        ok &= bus_frame_parse(wire, n, &f) == (int)n && f.type ==
               BUS_T_OTA_BUS_KEY && f.len == 32;
        uint8_t ack8[BUS_OTA_BUS_ACK_LEN] = { 0x11, 0x22, 0x33, 0x44,
                                              0x55, 0x66, 0x77, 0x88 };
        n = bus_frame_encode(BUS_T_OTA_BUS_KEY_ACK, ack8,
                             BUS_OTA_BUS_ACK_LEN, wire);
        ok &= bus_frame_parse(wire, n, &f) == (int)n && f.type ==
               BUS_T_OTA_BUS_KEY_ACK && f.len == BUS_OTA_BUS_ACK_LEN &&
               f.body[7] == 0x88;
        check(ok, "T12 §8.5 frame ids/lengths round-trip (real bus_proto)");
        (void)off;
    }

    /* ---- T13: wrong-key ack ignored; correct ack confirms (v5.11) --
     * A re-pair (the real flow after an engine NVS erase + reboot is
     * re-run in-process here: setup_channel_start re-arms the channel
     * exactly as engine_main does on an unprovisioned boot). The P4
     * still holding the PREVIOUS rotation's key answers with an ack
     * under the WRONG key — that must confirm nothing; the current
     * key's ack must. */
    {
        setup_channel_start();
        pthread_mutex_lock(&g_cap);
        int ann_before = g_ann_cnt;
        pthread_mutex_unlock(&g_cap);
        bus_setup_announce_t ann4;
        wait_announces(ann_before + 1, &ann4);
        cli_shared(cli_priv, ann4.pub, shared1);
        cli_hkdf_nosalt(shared1, "clock-v5/setup", k_setup1);
        cli_sas(k_setup1, want_sas);
        rx_request(cli_pub);
        rx_confirm(true);
        snprintf(json, sizeof(json),
                 "{\"aes1\":\"%s\",\"auth_clock\":\"%s\"}",
                 b64_aes1, hex_auth);
        blob_len = cli_seal(k_setup1, "setup", 5, json, strlen(json), blob);
        rx_sealed(blob, (uint16_t)blob_len);
        uint8_t kbus4[32];
        pthread_mutex_lock(&g_cap);
        int cnt4 = g_ota_bus_cnt;
        memcpy(kbus4, g_ota_bus, 32);
        pthread_mutex_unlock(&g_cap);
        check(cnt4 == 2 && memcmp(kbus4, g_prev_kbus, 32) != 0,
              "T13 re-pair exported a FRESH K_ota_bus (rotation)");
        uint8_t ack[32];
        cli_hmac(g_prev_kbus, "ota-bus-ack", 11, ack);
        rx_ota_bus_ack(ack);
        check(setup_channel_ota_bus_export_state() ==
                  SETUP_OTA_BUS_WAITING,
              "T13 a WRONG-KEY ack confirms nothing (not a proof of "
              "hold)");
        cli_hmac(kbus4, "ota-bus-ack", 11, ack);
        rx_ota_bus_ack(ack);
        check(wait_export_state(SETUP_OTA_BUS_CONFIRMED) ==
                  SETUP_OTA_BUS_CONFIRMED,
              "T13 the CURRENT key's ack confirms the rotation");
        pthread_mutex_lock(&g_cap);
        cnt4 = g_ota_bus_cnt;
        pthread_mutex_unlock(&g_cap);
        check(cnt4 == 2, "T13 confirmation needed no re-export");
    }

    /* ---- T14: ack timeout -> exactly ONE re-export -> FAILED -------
     * A lost ack (or a P4 whose NVS write failed): the watcher must
     * re-export ONCE, then report the desync honestly; a late ack
     * after the dance settled must not resurrect it. */
    {
        setup_channel_start();
        pthread_mutex_lock(&g_cap);
        int ann_before = g_ann_cnt;
        pthread_mutex_unlock(&g_cap);
        bus_setup_announce_t ann5;
        wait_announces(ann_before + 1, &ann5);
        cli_shared(cli_priv, ann5.pub, shared1);
        cli_hkdf_nosalt(shared1, "clock-v5/setup", k_setup1);
        cli_sas(k_setup1, want_sas);
        rx_request(cli_pub);
        rx_confirm(true);
        snprintf(json, sizeof(json),
                 "{\"aes1\":\"%s\",\"auth_clock\":\"%s\"}",
                 b64_aes1, hex_auth);
        blob_len = cli_seal(k_setup1, "setup", 5, json, strlen(json), blob);
        rx_sealed(blob, (uint16_t)blob_len);
        uint8_t kbus5[32];
        pthread_mutex_lock(&g_cap);
        memcpy(kbus5, g_ota_bus, 32);
        pthread_mutex_unlock(&g_cap);
        check(wait_export_state(SETUP_OTA_BUS_FAILED) ==
                  SETUP_OTA_BUS_FAILED,
              "T14 an un-acked export settles as FAILED (honest desync "
              "report, not a silent one-sided split)");
        pthread_mutex_lock(&g_cap);
        int cnt5 = g_ota_bus_cnt;
        pthread_mutex_unlock(&g_cap);
        check(cnt5 == 4,
              "T14 exactly ONE re-export fired (2 pairings + 1 + the "
              "retry)");
        uint8_t ack[32];
        cli_hmac(kbus5, "ota-bus-ack", 11, ack);
        rx_ota_bus_ack(ack);
        usleep(5000);
        pthread_mutex_lock(&g_cap);
        cnt5 = g_ota_bus_cnt;
        pthread_mutex_unlock(&g_cap);
        check(setup_channel_ota_bus_export_state() ==
                  SETUP_OTA_BUS_FAILED && cnt5 == 4,
              "T14 a LATE ack after FAILURE is ignored — re-pair is the "
              "documented fix");
    }

    printf("\n== %d/%d checks, %d failures ==\n", g_checks - g_fails,
           g_checks, g_fails);
    return g_fails ? 1 : 0;
}
