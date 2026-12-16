#pragma once
/*
 * crypto_engine.h — C61 crypto owner (protocol §3, §8.5, §18.2).
 *
 * Holds AES1 (32B) + AUTH_CLOCK (32B) in NVS cleartext; derives
 * K_data / K_c2u in RAM via HKDF-SHA256 with info strings
 * "clock-v5/K_data" / "clock-v5/K_c2u". Never exports key material
 * across the bus.
 *
 * SPDX-License-Identifier: GPL-3.0
 */

#include <stdint.h>
#include <stdbool.h>
#include <stddef.h>
#include <esp_err.h>

#ifdef __cplusplus
extern "C" {
#endif

esp_err_t crypto_engine_init(void);
bool crypto_engine_provisioned(void);

/* Row envelope decrypt (§6): AAD = u8(len(id)) || id || u32be(ver) ||
 * u32be(ep). Returns ESP_OK and fills plaintext on success; any tag
 * failure is ESP_ERR_INVALID_STATE and the row is DROPPED (never
 * surfaced to the P4). */
esp_err_t crypto_engine_row_decrypt(const char *id, uint32_t ver, uint32_t ep,
                                    const uint8_t *nonce, size_t nonce_len,
                                    const uint8_t *ct, size_t ct_len,
                                    uint8_t *out, size_t out_cap,
                                    size_t *out_len);

/* WS frame decrypt (§10): AAD = "ws" || u8(kind) || u32be(ts). */
esp_err_t crypto_engine_ws_decrypt(uint8_t kind, uint32_t ts,
                                   const uint8_t *nonce, size_t nonce_len,
                                   const uint8_t *ct, size_t ct_len,
                                   uint8_t *out, size_t out_cap,
                                   size_t *out_len);

/* WS frame encrypt for clock->ui events (ring/silenced/snoozed). */
esp_err_t crypto_engine_ws_encrypt(uint8_t kind, uint32_t ts,
                                   const uint8_t *pt, size_t pt_len,
                                   uint8_t *out, size_t out_cap,
                                   size_t *out_len);

/* occ binding (§10): hex16 of HMAC-SHA256(K_c2u,
 * "occ:" || alm || ":" || date)[0:8]. */
void crypto_engine_occ_hex(const char *alm, const char *date, char out[17]);

/* Current key epoch (from /config, kept in RAM). */
uint32_t crypto_engine_epoch(void);

/* Setup channel (v5.2 bootstrap): install the X25519-derived AES1 +
 * AUTH_CLOCK (both 32B) into NVS + RAM, mark provisioned and re-derive
 * the HKDF subkeys. Called by setup_channel.c when a SETUP_REQUEST
 * passes its HMAC key confirmation. */
esp_err_t crypto_engine_setup_install(const uint8_t aes1[32],
                                      const uint8_t auth[32]);

#ifdef __cplusplus
}
#endif
void crypto_engine_set_epoch(uint32_t ep);
