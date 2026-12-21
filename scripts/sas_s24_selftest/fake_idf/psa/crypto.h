/* psa/crypto.h shim — the §8.5 primitives setup_channel.c +
 * crypto_engine.c use (X25519 keygen/agreement+HKDF, AES-256-GCM,
 * HMAC-SHA256, plain HKDF) mapped onto OpenSSL EVP. NO crypto is
 * written here. Included by TWO .c files: each gets its own static
 * slot table, which is fine — no key crosses a TU on this path
 * (setup_channel.c derives/unseals with its own slots; crypto_engine.c
 * installs + derives subkeys with its own). */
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
#define PSA_ERROR_NOT_SUPPORTED -134
#define PSA_ERROR_INVALID_ARGUMENT -135
#define PSA_ERROR_BUFFER_TOO_SMALL -136
#define PSA_ERROR_INVALID_SIGNATURE -149

typedef struct psa_key_attributes_s {
    uint32_t usage; uint32_t alg; uint16_t type; uint16_t bits;
} psa_key_attributes_t;
#define PSA_KEY_ATTRIBUTES_INIT { 0, 0, 0, 0 }
static inline void psa_set_key_usage_flags(psa_key_attributes_t *a, uint32_t u) { a->usage = u; }
static inline void psa_set_key_algorithm(psa_key_attributes_t *a, uint32_t g) { a->alg = g; }
static inline void psa_set_key_type(psa_key_attributes_t *a, uint16_t t) { a->type = t; }
static inline void psa_set_key_bits(psa_key_attributes_t *a, uint16_t b) { a->bits = b; }

#define PSA_KEY_USAGE_ENCRYPT 0x0100u
#define PSA_KEY_USAGE_DECRYPT 0x0200u
#define PSA_KEY_USAGE_SIGN_MESSAGE 0x0040u
#define PSA_KEY_USAGE_VERIFY_MESSAGE 0x0080u
#define PSA_KEY_USAGE_DERIVE 0x0200u
#define PSA_KEY_USAGE_EXPORT 0x0101u
#define PSA_ALG_GCM 0x09001000u
#define PSA_ALG_SHA_256 0x02000002u
#define PSA_ALG_HMAC(x) (0x03800000u | ((uint32_t)(x) & 0x1FFu))
#define PSA_ALG_HKDF(hash) 0x01000100u
#define PSA_ALG_ECDH 0x20000000u
#define PSA_ALG_KEY_AGREEMENT(a, k) (0x10000000u | (a) | (k))
#define PSA_KEY_TYPE_AES 0x2400u
#define PSA_KEY_TYPE_HMAC 0x1100u
#define PSA_KEY_TYPE_ECC_KEY_PAIR(fam) (uint16_t)(0x7000u | (uint16_t)(fam))
#define PSA_ECC_FAMILY_MONTGOMERY 0x29u
#define PSA_KEY_DERIVATION_INPUT_SECRET 0x0101u
#define PSA_KEY_DERIVATION_INPUT_INFO 0x0103u
#define PSA_KEY_DERIVATION_INPUT_SALT 0x0102u

typedef uint32_t psa_key_id_t;
typedef uint64_t psa_key_derivation_step_t;

typedef struct {
    uint8_t secret[256]; size_t secret_len;
    uint8_t info[256]; size_t info_len;
    uint8_t salt[256]; size_t salt_len; int has_salt;
} psa_key_derivation_operation_t;
/* the real psa/crypto.h zero-initializer for the op above */
#define PSA_KEY_DERIVATION_OPERATION_INIT { 0 }

typedef struct { int used; int is_x25519; uint8_t key[32]; uint8_t pub[32]; }
    fake_slot_t;
#define PSA_SLOTS 24
static fake_slot_t s_psa_slots[PSA_SLOTS];

static inline psa_status_t psa_crypto_init(void) { return PSA_SUCCESS; }
static inline void psa_destroy_key(psa_key_id_t id)
{
    if (id >= 1 && id <= PSA_SLOTS) {
        memset(&s_psa_slots[id - 1], 0, sizeof(fake_slot_t));
    }
}

/* X25519 keygen via OpenSSL (the shim's only key generator). */
static inline psa_status_t psa_generate_key(const psa_key_attributes_t *a,
                                            psa_key_id_t *id)
{
    if (a->type != PSA_KEY_TYPE_ECC_KEY_PAIR(PSA_ECC_FAMILY_MONTGOMERY) ||
        a->bits != 255) {
        return PSA_ERROR_NOT_SUPPORTED;
    }
    int slot = -1;
    for (int i = 0; i < PSA_SLOTS; i++) {
        if (!s_psa_slots[i].used) { slot = i; break; }
    }
    if (slot < 0) { return PSA_ERROR_GENERIC_ERROR; }
    EVP_PKEY_CTX *ctx = EVP_PKEY_CTX_new_id(EVP_PKEY_X25519, NULL);
    psa_status_t st = PSA_ERROR_GENERIC_ERROR;
    if (ctx && EVP_PKEY_keygen_init(ctx) == 1) {
        EVP_PKEY *pk = NULL;
        if (EVP_PKEY_keygen(ctx, &pk) == 1) {
            size_t plen = 32;
            if (EVP_PKEY_get_raw_public_key(pk, s_psa_slots[slot].pub, &plen) == 1 &&
                EVP_PKEY_get_raw_private_key(pk, s_psa_slots[slot].key, &plen) == 1 &&
                plen == 32) {
                s_psa_slots[slot].used = 1;
                s_psa_slots[slot].is_x25519 = 1;
                *id = (psa_key_id_t)(slot + 1);
                st = PSA_SUCCESS;
            }
            EVP_PKEY_free(pk);
        }
    }
    EVP_PKEY_CTX_free(ctx);
    return st;
}

static inline psa_status_t psa_export_public_key(psa_key_id_t id,
                                                uint8_t *out, size_t cap,
                                                size_t *out_len)
{
    if (id < 1 || id > PSA_SLOTS || !s_psa_slots[id - 1].used ||
        !s_psa_slots[id - 1].is_x25519 || cap < 32) {
        return PSA_ERROR_BUFFER_TOO_SMALL;
    }
    memcpy(out, s_psa_slots[id - 1].pub, 32);
    *out_len = 32;
    return PSA_SUCCESS;
}

/* symmetric keys (AES/HMAC) are imported as raw 32B material. */
static inline psa_status_t psa_import_key(const psa_key_attributes_t *a,
                                          const uint8_t *data, size_t len,
                                          psa_key_id_t *id)
{
    (void)a;
    if (len != 32) { return PSA_ERROR_BUFFER_TOO_SMALL; }
    for (int i = 0; i < PSA_SLOTS; i++) {
        if (!s_psa_slots[i].used) {
            s_psa_slots[i].used = 1;
            s_psa_slots[i].is_x25519 = 0;
            memcpy(s_psa_slots[i].key, data, 32);
            *id = (psa_key_id_t)(i + 1);
            return PSA_SUCCESS;
        }
    }
    return PSA_ERROR_GENERIC_ERROR;
}

static inline psa_status_t psa_key_derivation_setup(
    psa_key_derivation_operation_t *op, uint32_t alg)
{
    (void)alg;
    memset(op, 0, sizeof(*op));
    return PSA_SUCCESS;
}

static inline psa_status_t psa_key_derivation_input_bytes(
    psa_key_derivation_operation_t *op, psa_key_derivation_step_t step,
    const uint8_t *data, size_t len)
{
    if (step == PSA_KEY_DERIVATION_INPUT_SECRET) {
        if (len > sizeof(op->secret)) { return PSA_ERROR_BUFFER_TOO_SMALL; }
        memcpy(op->secret, data, len); op->secret_len = len;
        return PSA_SUCCESS;
    }
    if (step == PSA_KEY_DERIVATION_INPUT_INFO) {
        if (len > sizeof(op->info)) { return PSA_ERROR_BUFFER_TOO_SMALL; }
        memcpy(op->info, data, len); op->info_len = len;
        return PSA_SUCCESS;
    }
    if (step == PSA_KEY_DERIVATION_INPUT_SALT) {
        if (len > sizeof(op->salt)) { return PSA_ERROR_BUFFER_TOO_SMALL; }
        memcpy(op->salt, data, len); op->salt_len = len; op->has_salt = 1;
        return PSA_SUCCESS;
    }
    return PSA_ERROR_NOT_SUPPORTED;
}

/* X25519 raw agreement into the op's SECRET (PSA key_agreement). */
static inline psa_status_t psa_key_derivation_key_agreement(
    psa_key_derivation_operation_t *op, psa_key_derivation_step_t step,
    psa_key_id_t private_key, const uint8_t *peer_key, size_t peer_len)
{
    if (step != PSA_KEY_DERIVATION_INPUT_SECRET || peer_len != 32) {
        return PSA_ERROR_INVALID_ARGUMENT;
    }
    if (private_key < 1 || private_key > PSA_SLOTS ||
        !s_psa_slots[private_key - 1].used ||
        !s_psa_slots[private_key - 1].is_x25519) {
        return PSA_ERROR_GENERIC_ERROR;
    }
    EVP_PKEY *pk = EVP_PKEY_new_raw_private_key(
        EVP_PKEY_X25519, NULL, s_psa_slots[private_key - 1].key, 32);
    psa_status_t st = PSA_ERROR_GENERIC_ERROR;
    if (pk) {
        EVP_PKEY_CTX *ctx = EVP_PKEY_CTX_new(pk, NULL);
        if (ctx && EVP_PKEY_derive_init(ctx) == 1 &&
            EVP_PKEY_derive_set_peer(ctx, EVP_PKEY_new_raw_public_key(
                EVP_PKEY_X25519, NULL, peer_key, 32)) == 1) {
            uint8_t shared[32];
            size_t slen = 32;
            if (EVP_PKEY_derive(ctx, shared, &slen) == 1 && slen == 32) {
                memcpy(op->secret, shared, 32);
                op->secret_len = 32;
                st = PSA_SUCCESS;
            }
        }
        EVP_PKEY_CTX_free(ctx);
        EVP_PKEY_free(pk);
    }
    return st;
}

/* HKDF-SHA256; a missing salt input == 32 zero bytes (RFC 5869 +
 * PSA semantics, the crypto_engine.c no-salt pattern). */
static inline psa_status_t psa_key_derivation_output_bytes(
    psa_key_derivation_operation_t *op, uint8_t *out, size_t len)
{
    if (op->secret_len == 0) { return PSA_ERROR_GENERIC_ERROR; }
    EVP_PKEY_CTX *p = EVP_PKEY_CTX_new_id(EVP_PKEY_HKDF, NULL);
    psa_status_t st = PSA_ERROR_GENERIC_ERROR;
    uint8_t zeros[32] = { 0 };
    const uint8_t *salt = op->has_salt ? op->salt : zeros;
    size_t salt_len = op->has_salt ? op->salt_len : 32;
    if (p && EVP_PKEY_derive_init(p) == 1 &&
        EVP_PKEY_CTX_set_hkdf_md(p, EVP_sha256()) == 1 &&
        EVP_PKEY_CTX_set1_hkdf_salt(p, salt, (int)salt_len) == 1 &&
        EVP_PKEY_CTX_set1_hkdf_key(p, op->secret, (int)op->secret_len) == 1 &&
        (op->info_len == 0 ||
         EVP_PKEY_CTX_add1_hkdf_info(p, op->info, (int)op->info_len) == 1)) {
        size_t olen = len;
        if (EVP_PKEY_derive(p, out, &olen) == 1 && olen == len) {
            st = PSA_SUCCESS;
        }
    }
    EVP_PKEY_CTX_free(p);
    return st;
}

static inline void psa_key_derivation_abort(psa_key_derivation_operation_t *op)
{
    memset(op, 0, sizeof(*op));
}

static inline psa_status_t psa_mac_compute(psa_key_id_t id, uint32_t alg,
                                           const uint8_t *in, size_t in_len,
                                           uint8_t *out, size_t cap,
                                           size_t *out_len)
{
    (void)alg; (void)cap;
    if (id < 1 || id > PSA_SLOTS || !s_psa_slots[id - 1].used) {
        return PSA_ERROR_GENERIC_ERROR;
    }
    unsigned int ml = 0;
    if (!HMAC(EVP_sha256(), s_psa_slots[id - 1].key, 32, in, in_len, out,
              &ml)) {
        return PSA_ERROR_GENERIC_ERROR;
    }
    *out_len = ml;
    return PSA_SUCCESS;
}

static inline psa_status_t psa_aead_encrypt(psa_key_id_t id, uint32_t alg,
    const uint8_t *nonce, size_t nonce_len, const uint8_t *aad,
    size_t aad_len, const uint8_t *pt, size_t pt_len, uint8_t *out,
    size_t out_cap, size_t *out_len)
{
    (void)alg; (void)out_cap;
    if (id < 1 || id > PSA_SLOTS || !s_psa_slots[id - 1].used) {
        return PSA_ERROR_GENERIC_ERROR;
    }
    EVP_CIPHER_CTX *c = EVP_CIPHER_CTX_new();
    psa_status_t st = PSA_ERROR_GENERIC_ERROR;
    int n = 0, total = 0;
    uint8_t tag[16];
    if (EVP_EncryptInit_ex(c, EVP_aes_256_gcm(), NULL, NULL, NULL) == 1 &&
        EVP_CIPHER_CTX_ctrl(c, EVP_CTRL_GCM_SET_IVLEN, (int)nonce_len, NULL) == 1 &&
        EVP_EncryptInit_ex(c, NULL, NULL, s_psa_slots[id - 1].key, nonce) == 1 &&
        EVP_EncryptUpdate(c, NULL, &n, aad, (int)aad_len) == 1 &&
        (pt_len == 0 || EVP_EncryptUpdate(c, out, &n, pt, (int)pt_len) == 1)) {
        total = n;
        if (EVP_EncryptFinal_ex(c, out + total, &n) == 1 &&
            EVP_CIPHER_CTX_ctrl(c, EVP_CTRL_GCM_GET_TAG, 16, tag) == 1) {
            total += n;
            memcpy(out + total, tag, 16);
            *out_len = (size_t)total + 16;
            st = PSA_SUCCESS;
        }
    }
    EVP_CIPHER_CTX_free(c);
    return st;
}

static inline psa_status_t psa_aead_decrypt(psa_key_id_t id, uint32_t alg,
    const uint8_t *nonce, size_t nonce_len, const uint8_t *aad,
    size_t aad_len, const uint8_t *ct, size_t ct_len, uint8_t *out,
    size_t out_cap, size_t *out_len)
{
    (void)alg;
    if (id < 1 || id > PSA_SLOTS || !s_psa_slots[id - 1].used) {
        return PSA_ERROR_GENERIC_ERROR;
    }
    if (ct_len < 16) { return PSA_ERROR_INVALID_SIGNATURE; }
    size_t body = ct_len - 16;
    if (body > out_cap) { return PSA_ERROR_BUFFER_TOO_SMALL; }
    EVP_CIPHER_CTX *c = EVP_CIPHER_CTX_new();
    psa_status_t st = PSA_ERROR_GENERIC_ERROR;
    int n = 0, total = 0;
    if (EVP_DecryptInit_ex(c, EVP_aes_256_gcm(), NULL, NULL, NULL) == 1 &&
        EVP_CIPHER_CTX_ctrl(c, EVP_CTRL_GCM_SET_IVLEN, (int)nonce_len, NULL) == 1 &&
        EVP_DecryptInit_ex(c, NULL, NULL, s_psa_slots[id - 1].key, nonce) == 1 &&
        EVP_DecryptUpdate(c, NULL, &n, aad, (int)aad_len) == 1 &&
        (body == 0 || EVP_DecryptUpdate(c, out, &n, ct, (int)body) == 1)) {
        total = n;
        if (EVP_CIPHER_CTX_ctrl(c, EVP_CTRL_GCM_SET_TAG, 16, (void *)(ct + body)) == 1 &&
            EVP_DecryptFinal_ex(c, out + total, &n) == 1) {
            total += n;
            *out_len = (size_t)total;
            st = PSA_SUCCESS;
        }
    }
    EVP_CIPHER_CTX_free(c);
    return st;
}
