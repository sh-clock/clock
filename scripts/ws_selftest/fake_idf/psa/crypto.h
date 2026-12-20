/* psa/crypto.h shim — the four primitives crypto_engine.c uses
 * (HKDF-SHA256, AES-256-GCM, HMAC-SHA256) over OpenSSL EVP. No crypto
 * is written here: it is a mapping onto libcrypto. Single-include
 * (crypto_engine.c only) -> static state is fine. */
#pragma once
#include <stdint.h>
#include <stddef.h>
#include <string.h>
#include <openssl/evp.h>
#include <openssl/hmac.h>
#include <openssl/kdf.h>
typedef int psa_status_t;
#define PSA_SUCCESS 0
#define PSA_ERROR_GENERIC_ERROR -132
#define PSA_ERROR_INVALID_SIGNATURE -149
#define PSA_ERROR_BUFFER_TOO_SMALL -136
typedef struct psa_key_attributes_s { uint32_t usage; uint32_t alg; uint16_t type; uint16_t bits; } psa_key_attributes_t;
#define PSA_KEY_ATTRIBUTES_INIT { 0, 0, 0, 0 }
static inline void psa_set_key_usage_flags(psa_key_attributes_t *a, uint32_t u){ a->usage = u; }
static inline void psa_set_key_algorithm(psa_key_attributes_t *a, uint32_t g){ a->alg = g; }
static inline void psa_set_key_type(psa_key_attributes_t *a, uint16_t t){ a->type = t; }
static inline void psa_set_key_bits(psa_key_attributes_t *a, uint16_t b){ a->bits = b; }
#define PSA_KEY_USAGE_ENCRYPT 0x0100
#define PSA_KEY_USAGE_DECRYPT 0x0200
#define PSA_KEY_USAGE_SIGN_MESSAGE 0x0040
#define PSA_KEY_USAGE_VERIFY_MESSAGE 0x0080
#define PSA_ALG_GCM 0x09001000
#define PSA_ALG_SHA_256 0x020000
#define PSA_ALG_HKDF(hash) 0x01000100
#define PSA_ALG_HMAC(x) (0x03800000 | ((x) & 0x1FF))
#define PSA_KEY_TYPE_AES 0x2400
#define PSA_KEY_TYPE_HMAC 0x1100
typedef uint32_t psa_key_id_t;
typedef uint64_t psa_key_derivation_step_t;
#define PSA_KEY_DERIVATION_INPUT_SECRET 0x0101
#define PSA_KEY_DERIVATION_INPUT_INFO 0x0103
typedef struct { int phase; uint8_t ikm[256]; size_t ikm_len; uint8_t info[256]; size_t info_len; } psa_key_derivation_operation_t;
typedef uint8_t psa_key_slot_t[32];
static psa_key_slot_t s_slots[16];
static inline psa_status_t psa_crypto_init(void){ return PSA_SUCCESS; }
static inline psa_status_t psa_key_derivation_setup(psa_key_derivation_operation_t *op, uint32_t alg)
{ (void)alg; op->phase = 1; op->ikm_len = op->info_len = 0; return PSA_SUCCESS; }
static inline psa_status_t psa_key_derivation_input_bytes(psa_key_derivation_operation_t *op,
    psa_key_derivation_step_t step, const uint8_t *data, size_t len)
{
    if (step == PSA_KEY_DERIVATION_INPUT_SECRET) {
        if (len > sizeof(op->ikm)) return PSA_ERROR_BUFFER_TOO_SMALL;
        memcpy(op->ikm, data, len); op->ikm_len = len; return PSA_SUCCESS;
    }
    if (step == PSA_KEY_DERIVATION_INPUT_INFO) {
        if (len > sizeof(op->info)) return PSA_ERROR_BUFFER_TOO_SMALL;
        memcpy(op->info, data, len); op->info_len = len; return PSA_SUCCESS;
    }
    return PSA_ERROR_GENERIC_ERROR;
}
static inline psa_status_t psa_key_derivation_output_bytes(psa_key_derivation_operation_t *op,
    uint8_t *out, size_t len)
{
    EVP_PKEY_CTX *p = EVP_PKEY_CTX_new_id(EVP_PKEY_HKDF, NULL);
    if (!p) return PSA_ERROR_GENERIC_ERROR;
    psa_status_t st = PSA_ERROR_GENERIC_ERROR;
    uint8_t salt[32] = { 0 };   /* PSA "no salt" == HashLen zeros (RFC 5869) */
    if (EVP_PKEY_derive_init(p) > 0 &&
        EVP_PKEY_CTX_set_hkdf_md(p, EVP_sha256()) > 0 &&
        EVP_PKEY_CTX_set1_hkdf_salt(p, salt, sizeof(salt)) > 0 &&
        EVP_PKEY_CTX_set1_hkdf_key(p, op->ikm, (int)op->ikm_len) > 0 &&
        (op->info_len == 0 || EVP_PKEY_CTX_add1_hkdf_info(p, op->info, (int)op->info_len) > 0)) {
        size_t olen = len;
        if (EVP_PKEY_derive(p, out, &olen) > 0 && olen == len) st = PSA_SUCCESS;
    }
    EVP_PKEY_CTX_free(p);
    return st;
}
static inline void psa_key_derivation_abort(psa_key_derivation_operation_t *op){ op->phase = 0; }
static inline psa_status_t psa_import_key(const psa_key_attributes_t *a, const uint8_t *data,
    size_t len, psa_key_id_t *id)
{
    if (len != 32) return PSA_ERROR_BUFFER_TOO_SMALL;
    for (int i = 0; i < 16; i++) {
        int used = 0;
        for (int j = 0; j < 32; j++) used |= s_slots[i][j];
        if (!used) { memcpy(s_slots[i], data, 32); *id = (psa_key_id_t)(i + 1); return PSA_SUCCESS; }
    }
    (void)a;
    return PSA_ERROR_GENERIC_ERROR;
}
static inline psa_status_t psa_destroy_key(psa_key_id_t id)
{ if (id >= 1 && id <= 16) memset(s_slots[id - 1], 0, 32); return PSA_SUCCESS; }
static inline psa_status_t psa_aead_encrypt(psa_key_id_t id, uint32_t alg, const uint8_t *nonce,
    size_t nonce_len, const uint8_t *aad, size_t aad_len, const uint8_t *pt, size_t pt_len,
    uint8_t *out, size_t out_cap, size_t *out_len)
{
    (void)alg; (void)out_cap;
    EVP_CIPHER_CTX *c = EVP_CIPHER_CTX_new();
    if (!c) return PSA_ERROR_GENERIC_ERROR;
    psa_status_t st = PSA_ERROR_GENERIC_ERROR;
    int n = 0, total = 0;
    uint8_t tag[16];
    if (EVP_EncryptInit_ex(c, EVP_aes_256_gcm(), NULL, NULL, NULL) == 1 &&
        EVP_CIPHER_CTX_ctrl(c, EVP_CTRL_GCM_SET_IVLEN, (int)nonce_len, NULL) == 1 &&
        EVP_EncryptInit_ex(c, NULL, NULL, s_slots[id - 1], nonce) == 1 &&
        EVP_EncryptUpdate(c, NULL, &n, aad, (int)aad_len) == 1 &&
        (pt_len == 0 || EVP_EncryptUpdate(c, out, &n, pt, (int)pt_len) == 1)) {
        total = n;
        if (EVP_EncryptFinal_ex(c, out + total, &n) == 1 &&
            EVP_CIPHER_CTX_ctrl(c, EVP_CTRL_GCM_GET_TAG, 16, tag) == 1) {
            total += n; memcpy(out + total, tag, 16); *out_len = (size_t)total + 16;
            st = PSA_SUCCESS;
        }
    }
    EVP_CIPHER_CTX_free(c);
    return st;
}
static inline psa_status_t psa_aead_decrypt(psa_key_id_t id, uint32_t alg, const uint8_t *nonce,
    size_t nonce_len, const uint8_t *aad, size_t aad_len, const uint8_t *ct, size_t ct_len,
    uint8_t *out, size_t out_cap, size_t *out_len)
{
    (void)alg;
    if (ct_len < 16) return PSA_ERROR_INVALID_SIGNATURE;
    size_t body = ct_len - 16;
    if (body > out_cap) return PSA_ERROR_BUFFER_TOO_SMALL;
    EVP_CIPHER_CTX *c = EVP_CIPHER_CTX_new();
    if (!c) return PSA_ERROR_GENERIC_ERROR;
    psa_status_t st = PSA_ERROR_GENERIC_ERROR;
    int n = 0, total = 0;
    if (EVP_DecryptInit_ex(c, EVP_aes_256_gcm(), NULL, NULL, NULL) == 1 &&
        EVP_CIPHER_CTX_ctrl(c, EVP_CTRL_GCM_SET_IVLEN, (int)nonce_len, NULL) == 1 &&
        EVP_DecryptInit_ex(c, NULL, NULL, s_slots[id - 1], nonce) == 1 &&
        EVP_DecryptUpdate(c, NULL, &n, aad, (int)aad_len) == 1 &&
        (body == 0 || EVP_DecryptUpdate(c, out, &n, ct, (int)body) == 1)) {
        total = n;
        if (EVP_CIPHER_CTX_ctrl(c, EVP_CTRL_GCM_SET_TAG, 16, (void *)(ct + body)) == 1 &&
            EVP_DecryptFinal_ex(c, out + total, &n) == 1) {
            total += n; *out_len = (size_t)total; st = PSA_SUCCESS;
        }
    }
    EVP_CIPHER_CTX_free(c);
    return st;
}
static inline psa_status_t psa_mac_compute(psa_key_id_t id, uint32_t alg, const uint8_t *in,
    size_t in_len, uint8_t *out, size_t out_cap, size_t *out_len)
{
    (void)alg; (void)out_cap;
    unsigned int ml = 0;
    if (!HMAC(EVP_sha256(), s_slots[id - 1], 32, in, in_len, out, &ml)) return PSA_ERROR_GENERIC_ERROR;
    *out_len = ml;
    return PSA_SUCCESS;
}
