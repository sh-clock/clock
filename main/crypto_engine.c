
/*
 * crypto_engine.c — C61 crypto owner (protocol v5.0 §3).
 *
 * mbedTLS v4 (IDF 6.x): symmetric ops via the PSA Crypto API (AEAD,
 * HKDF, HMAC). Keys NEVER cross the bus (§18.2).
 *
 * SPDX-License-Identifier: GPL-3.0
 */

#include <string.h>
#include <stdio.h>
#include <esp_log.h>
#include <nvs.h>
#include <psa/crypto.h>
#include <esp_random.h>

#include "crypto_engine.h"

static const char *TAG = "crypto";

#define NVS_NS "clock"
#define NVS_AES1 "aes1"
#define NVS_AUTH "auth_clock"
#define NVS_EP "ep"

static uint8_t s_aes1[32];
static uint8_t s_k_data[32];
static uint8_t s_k_c2u[32];
static bool s_provisioned;
static uint32_t s_ep;

/* HKDF-SHA256(ikm = AES1, salt = "", info = "clock-v5/<domain>") */
static psa_status_t hkdf_info(const char *info, uint8_t out[32])
{
    psa_key_derivation_operation_t op = { 0 };
    psa_status_t st = psa_key_derivation_setup(&op, PSA_ALG_HKDF(PSA_ALG_SHA_256));
    if (st != PSA_SUCCESS) {
        goto out;
    }
    st = psa_key_derivation_input_bytes(&op, PSA_KEY_DERIVATION_INPUT_SECRET,
                                        s_aes1, sizeof(s_aes1));
    if (st == PSA_SUCCESS) {
        st = psa_key_derivation_input_bytes(&op, PSA_KEY_DERIVATION_INPUT_INFO,
                                            (const uint8_t *)info, strlen(info));
    }
    if (st == PSA_SUCCESS) {
        st = psa_key_derivation_output_bytes(&op, out, 32);
    }
out:
    psa_key_derivation_abort(&op);
    return st;
}

static void derive_subkeys(void)
{
    psa_crypto_init();
    psa_status_t st = hkdf_info("clock-v5/K_data", s_k_data);
    if (st != PSA_SUCCESS) {
        ESP_LOGE(TAG, "HKDF K_data failed: %ld — subkeys invalid", (long)st);
    }
    if (hkdf_info("clock-v5/K_c2u", s_k_c2u) != PSA_SUCCESS) {
        ESP_LOGE(TAG, "HKDF K_c2u failed — subkeys invalid");
    }
}

esp_err_t crypto_engine_init(void)
{
    nvs_handle_t h;
    esp_err_t err = nvs_open(NVS_NS, NVS_READWRITE, &h);
    if (err != ESP_OK) {
        return err;
    }
    size_t len = sizeof(s_aes1);
    if (nvs_get_blob(h, NVS_AES1, s_aes1, &len) == ESP_OK && len == 32) {
        uint8_t auth[32];
        len = 32;
        if (nvs_get_blob(h, NVS_AUTH, auth, &len) == ESP_OK) {
            s_provisioned = true;
        }
    }
    nvs_get_u32(h, NVS_EP, &s_ep);
    nvs_close(h);
    if (s_provisioned) {
        if (s_ep == 0) {
            /* §9a R4 / F8: ep=0 is not a valid epoch (§2 "first value
             * 1"). A provisioned device with no stored ep predates ep
             * tracking or was provisioned before /config ever answered:
             * default to the spec's first value and persist it, so the
             * local epoch is never a bogus 0. */
            s_ep = 1;
            if (nvs_open(NVS_NS, NVS_READWRITE, &h) == ESP_OK) {
                nvs_set_u32(h, NVS_EP, s_ep);
                nvs_commit(h);
                nvs_close(h);
            }
            ESP_LOGI(TAG, "ep missing in NVS — defaulted to 1 (§2/§9a R4)");
        }
        derive_subkeys();
        ESP_LOGI(TAG, "provisioned, ep=%u", s_ep);
    }
    return ESP_OK;
}

bool crypto_engine_provisioned(void)
{
    return s_provisioned;
}

uint32_t crypto_engine_epoch(void)
{
    return s_ep;
}

void crypto_engine_set_epoch(uint32_t ep)
{
    if (ep == 0) {
        /* §9a R4: "MUST NOT treat ep=0 as valid" — refuse the write
         * entirely (net_config_ingest already filters, this is the
         * engine-wide guard). */
        ESP_LOGW(TAG, "set_epoch(0) refused (§9a R4)");
        return;
    }
    if (ep == s_ep) {
        return;
    }
    s_ep = ep;
    nvs_handle_t h;
    if (nvs_open(NVS_NS, NVS_READWRITE, &h) == ESP_OK) {
        nvs_set_u32(h, NVS_EP, ep);
        nvs_commit(h);
        nvs_close(h);
    }
    ESP_LOGI(TAG, "epoch -> %u", ep);
}

/* AAD builders (§6 / §10) ----------------------------------------------- */

static void row_aad(const char *id, uint32_t ver, uint32_t ep,
                    uint8_t *out, size_t *out_len)
{
    size_t idn = strlen(id);
    out[0] = (uint8_t)idn;
    memcpy(out + 1, id, idn);
    out[1 + idn]     = (uint8_t)(ver >> 24);
    out[2 + idn]     = (uint8_t)(ver >> 16);
    out[3 + idn]     = (uint8_t)(ver >> 8);
    out[4 + idn]     = (uint8_t)(ver);
    out[5 + idn]     = (uint8_t)(ep >> 24);
    out[6 + idn]     = (uint8_t)(ep >> 16);
    out[7 + idn]     = (uint8_t)(ep >> 8);
    out[8 + idn]     = (uint8_t)(ep);
    *out_len = 1 + idn + 8;
}

/* AEAD decrypt with K_data / K_c2u via one-shot PSA (key from RAM). */
static psa_status_t aead_decrypt(const uint8_t key[32], const uint8_t *aad,
                                  size_t aad_len, const uint8_t *nonce,
                                  size_t nonce_len, const uint8_t *ct,
                                  size_t ct_len, uint8_t *out, size_t out_cap,
                                  size_t *out_len)
{
    psa_key_attributes_t attrs = PSA_KEY_ATTRIBUTES_INIT;
    psa_set_key_usage_flags(&attrs, PSA_KEY_USAGE_DECRYPT);
    psa_set_key_algorithm(&attrs, PSA_ALG_GCM);
    psa_set_key_type(&attrs, PSA_KEY_TYPE_AES);
    psa_set_key_bits(&attrs, 256);

    psa_key_id_t kid = 0;
    psa_status_t st = psa_import_key(&attrs, key, 32, &kid);
    if (st != PSA_SUCCESS) {
        return st;
    }
    st = psa_aead_decrypt(kid, PSA_ALG_GCM, nonce, nonce_len, aad, aad_len,
                          ct, ct_len, out, out_cap, out_len);
    psa_destroy_key(kid);
    return st;
}

esp_err_t crypto_engine_row_decrypt(const char *id, uint32_t ver, uint32_t ep,
                                    const uint8_t *nonce, size_t nonce_len,
                                    const uint8_t *ct, size_t ct_len,
                                    uint8_t *out, size_t out_cap,
                                    size_t *out_len)
{
    if (!s_provisioned || nonce_len != 12 || ct_len < 16 ||
        ct_len - 16 > out_cap) {
        return ESP_ERR_INVALID_SIZE;
    }
    uint8_t aad[1 + 64 + 8];
    size_t aad_len = 0;
    if (strlen(id) > 64) {
        return ESP_ERR_INVALID_ARG;
    }
    row_aad(id, ver, ep, aad, &aad_len);

    psa_status_t st = aead_decrypt(s_k_data, aad, aad_len, nonce, nonce_len,
                                   ct, ct_len, out, out_cap, out_len);
    if (st != PSA_SUCCESS) {
        /* Bad tag: fabricated/substituted data. The clock MUST NOT
         * acknowledge it (T2): drop. */
        ESP_LOGW(TAG, "row tag fail %s", id);
        return ESP_ERR_INVALID_STATE;
    }
    return ESP_OK;
}

esp_err_t crypto_engine_ws_decrypt(uint8_t kind, uint32_t ts,
                                   const uint8_t *nonce, size_t nonce_len,
                                   const uint8_t *ct, size_t ct_len,
                                   uint8_t *out, size_t out_cap,
                                   size_t *out_len)
{
    if (!s_provisioned || nonce_len != 12 || ct_len < 16 ||
        ct_len - 16 > out_cap) {
        return ESP_ERR_INVALID_SIZE;
    }
    uint8_t aad[7] = { 'w', 's', kind,
                       (uint8_t)(ts >> 24), (uint8_t)(ts >> 16),
                       (uint8_t)(ts >> 8), (uint8_t)(ts) };
    psa_status_t st = aead_decrypt(s_k_c2u, aad, 7, nonce, nonce_len,
                                   ct, ct_len, out, out_cap, out_len);
    return st == PSA_SUCCESS ? ESP_OK : ESP_ERR_INVALID_STATE;
}

esp_err_t crypto_engine_ws_encrypt(uint8_t kind, uint32_t ts,
                                   const uint8_t *pt, size_t pt_len,
                                   uint8_t *out, size_t out_cap,
                                   size_t *out_len)
{
    if (!s_provisioned || pt_len + 12 + 16 > out_cap) {
        return ESP_ERR_INVALID_SIZE;
    }
    uint8_t aad[7] = { 'w', 's', kind,
                       (uint8_t)(ts >> 24), (uint8_t)(ts >> 16),
                       (uint8_t)(ts >> 8), (uint8_t)(ts) };

    psa_key_attributes_t attrs = PSA_KEY_ATTRIBUTES_INIT;
    psa_set_key_usage_flags(&attrs, PSA_KEY_USAGE_ENCRYPT);
    psa_set_key_algorithm(&attrs, PSA_ALG_GCM);
    psa_set_key_type(&attrs, PSA_KEY_TYPE_AES);
    psa_set_key_bits(&attrs, 256);
    psa_key_id_t kid = 0;
    if (psa_import_key(&attrs, s_k_c2u, 32, &kid) != PSA_SUCCESS) {
        return ESP_ERR_INVALID_STATE;
    }
    esp_fill_random(out, 12);   // fresh nonce per write (§6)
    psa_status_t st = psa_aead_encrypt(kid, PSA_ALG_GCM, out, 12, aad, 7,
                                       pt, pt_len, out + 12, out_cap - 12,
                                       out_len);
    psa_destroy_key(kid);
    if (st != PSA_SUCCESS) {
        return ESP_ERR_INVALID_STATE;
    }
    *out_len += 12;
    return ESP_OK;
}

void crypto_engine_occ_hex(const char *alm, const char *date, char out[17])
{
    uint8_t msg[64 + 12];
    size_t m = 0;
    memcpy(msg, "occ:", 4); m = 4;
    size_t al = strlen(alm);
    if (al > 48) al = 48;
    memcpy(msg + m, alm, al); m += al;
    msg[m++] = ':';
    size_t dl = strlen(date);
    if (dl > 10) dl = 10;
    memcpy(msg + m, date, dl); m += dl;

    uint8_t mac[32] = { 0 };
    psa_key_attributes_t attrs = PSA_KEY_ATTRIBUTES_INIT;
    /* psa_mac_compute requires SIGN_MESSAGE (SIGN_HASH is rejected by
     * the slot policy) — fixed per audit #1. */
    psa_set_key_usage_flags(&attrs, PSA_KEY_USAGE_SIGN_MESSAGE);
    psa_set_key_algorithm(&attrs, PSA_ALG_HMAC(PSA_ALG_SHA_256));
    psa_set_key_type(&attrs, PSA_KEY_TYPE_HMAC);
    psa_key_id_t kid = 0;
    psa_status_t st = psa_import_key(&attrs, s_k_c2u, 32, &kid);
    if (st == PSA_SUCCESS) {
        size_t ml = 0;
        st = psa_mac_compute(kid, PSA_ALG_HMAC(PSA_ALG_SHA_256), msg, m,
                             mac, sizeof(mac), &ml);
        psa_destroy_key(kid);
    }
    if (st != PSA_SUCCESS) {
        ESP_LOGE(TAG, "occ HMAC failed: %ld", (long)st);
    }
    static const char hex[] = "0123456789abcdef";
    for (int i = 0; i < 8; i++) {
        out[i * 2]     = hex[mac[i] >> 4];
        out[i * 2 + 1] = hex[mac[i] & 0xF];
    }
    out[16] = 0;
}

esp_err_t crypto_engine_setup_install(const uint8_t aes1[32],
                                      const uint8_t auth[32])
{
    /* §8.5 setup channel (v5.8): AES1 + AUTH_CLOCK arrived SEALED under
     * K_setup and were unsealed in setup_channel.c — they crossed the
     * bus only as AEAD ciphertext the P4 relayed without ever holding
     * a key that could open it. Persists exactly like the boot-time NVS
     * layout so crypto_engine_init() finds them next boot. */
    nvs_handle_t h;
    if (nvs_open(NVS_NS, NVS_READWRITE, &h) != ESP_OK) {
        return ESP_FAIL;
    }
    esp_err_t err = nvs_set_blob(h, NVS_AES1, aes1, 32);
    if (err == ESP_OK) {
        err = nvs_set_blob(h, NVS_AUTH, auth, 32);
    }
    if (err == ESP_OK) {
        err = nvs_commit(h);
    }
    nvs_close(h);
    if (err != ESP_OK) {
        return err;
    }
    memcpy(s_aes1, aes1, sizeof(s_aes1));
    s_provisioned = true;   /* AES1 + AUTH_CLOCK now both present */
    derive_subkeys();
    ESP_LOGI(TAG, "setup: AES1 + AUTH_CLOCK installed, subkeys derived");
    return ESP_OK;
}
