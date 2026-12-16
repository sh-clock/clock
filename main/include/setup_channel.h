#pragma once
/*
 * setup_channel.h — X25519 setup channel over the P4<->C61 bus
 * (protocol v5.2 bootstrap + v5.3 wifi provisioning; see bus_proto.h
 * for the wire format and the derived-key formulas).
 *
 * The engine personality (CONFIG_CLOCK_ENGINE_BUILD) owns the static
 * X25519 identity + NVS keys and answers SETUP_REQUEST; the app
 * personality (P4 + S3 tester) drives the ephemeral side, renders the
 * QR and degrades gracefully when no engine answers.
 *
 * SPDX-License-Identifier: GPL-3.0
 */

#include <stdbool.h>
#include <stdint.h>
#include <esp_err.h>

#include "bus_proto.h"

#ifdef __cplusplus
extern "C" {
#endif

/* --- C61 engine personality --------------------------------------------- */

/* engine_main: load-or-create the static X25519 identity (NVS) and, if
 * still unprovisioned, announce it on the bus until pairing lands. */
void setup_channel_start(void);

/* bus_server RX: SETUP_REQUEST body (bus_setup_request_t + optional
 * v5.3 wifi TLVs) — verify the HMAC key confirmation, derive and
 * install AES1 + AUTH_CLOCK, then persist any sealed wifi_ssid/pass
 * to the SAME NVS keys net_client.c reads (clock/wifi_ssid,
 * clock/wifi_pass). Runs in the bus rx task context. */
void setup_channel_on_request(const uint8_t *body, uint16_t len);

/* --- P4 / S3 tester personality ----------------------------------------- */

/* bus_client_start: spawn the setup watcher (logs + continues when no
 * SETUP_ANNOUNCE arrives within CLOCK_SETUP_WAIT_SECONDS — the tester
 * has no C61). */
esp_err_t setup_channel_p4_start(void);

/* bus_client RX: SETUP_ANNOUNCE — store the QR material, run the
 * ephemeral X25519 + HKDF + HMAC dance, send SETUP_REQUEST. */
void setup_channel_on_announce(const bus_setup_announce_t *a);

/* bus_client RX: HEARTBEAT bit0 (engine provisioned) — the pairing
 * success signal; a 1->0 transition re-arms pairing. */
void setup_channel_on_heartbeat(bool provisioned);

#ifdef __cplusplus
}
#endif
