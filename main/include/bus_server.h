#pragma once
/*
 * bus_server.h — C61-side bus endpoint.
 *
 * SPDX-License-Identifier: GPL-3.0
 */

#include <esp_err.h>
#include <stdbool.h>
#include <stdint.h>

#include "bus_proto.h"   /* bus_setup_announce_t (v5.2) */

#ifdef __cplusplus
extern "C" {
#endif

esp_err_t bus_server_start(void);
void bus_server_net_state(bool up, int8_t rssi);
void bus_server_config_ver(uint32_t ep);
void bus_server_time(uint32_t epoch, int32_t tz_off);
void bus_server_rows_batch(const uint8_t *body, uint16_t len);
bool bus_server_radios_suspended(void);
/* v5.2 setup channel: announce the C61 X25519 identity while
 * unprovisioned (setup_channel.c owns the cadence). Since v5.8 the
 * announced pub is the per-session EPHEMERAL X25519 pub (§8.5 step 1).
 */
void bus_server_setup_announce(const bus_setup_announce_t *a);
/* §8.5 step 3 (split clock): relay the 6 SAS digits to the P4 display
 * (BUS_T_SAS_SHOW; body = 6 ASCII digits + NUL). Digits only — no key
 * material ever rides this frame. */
void bus_server_sas_show(const char digits[7]);
/* v5.4/v5.5 OTA: key provisioning + update offer to the P4. Both
 * bodies are pre-sealed by ota_engine.c under K_ota_bus; the sender
 * just frames them (the v5.5 offer body is bus_ota_avail_t: ver + MAC). */
void bus_server_ota_key(const bus_ota_key_t *k);

/* v5.10 (F4): export the engine-generated K_ota_bus (32 raw bytes) to
 * the P4 at pairing completion — the one bus-scoped secret the P4
 * needs (OTA handshake MAC key), sent over the trusted on-board bus
 * (§18.5). See the v5.10 note in bus_proto.h. */
void bus_server_ota_bus_key(const uint8_t k_ota_bus[32]);
void bus_server_ota_avail(const bus_ota_avail_t *a);
/* v5.5 §18.4 bus-streaming OTA, engine -> P4. BEGIN/COMMIT bodies are
 * pre-sealed by ota_engine.c under K_ota_bus; block packs
 * {seq, len, data[len]} (wire body 6+len bytes, NOT the padded struct)
 * so the last block may carry a short tail; abort frames carry the
 * one-byte reason. */
void bus_server_ota_begin(const bus_ota_begin_t *b);
void bus_server_ota_block(uint32_t seq, const uint8_t *data, uint16_t len);
void bus_server_ota_commit(const bus_ota_commit_t *c);
void bus_server_ota_abort(uint8_t reason);

/* v5.6 §10/§11: relay a sealed + validated exit proof to the P4 —
 * BUS_T_EXIT_PROOF_SEALED; the P4 stops the escalation (alarm_engine_
 * notify_exit_proof). Called by ws_client.c when a ui exit_proof WS
 * frame (or the local EXIT_PROOF sealed under K_c2u) matches the
 * outstanding require_exit occurrence. */
void bus_server_exit_proof_sealed(const char *alm, const char *date,
                                  const char *occ);

/* §10 ui status "state" (advisory) -> §18.4 sketch PRESENCE relay
 * (BUS_T_PRESENCE, u8 present): the phone's user-presence verdict,
 * mapped by ws_client.c ("present"/"night" -> 1, "away" -> 0). The P4
 * folds it into its alarm-engine presence model (radar-dark windows). */
void bus_server_presence(bool present);

#ifdef __cplusplus
}
#endif
void bus_server_event(uint8_t kind, const char *alm, const char *date,
                      const char *occ, uint32_t ts);
