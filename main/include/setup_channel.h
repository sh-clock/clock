#pragma once
/*
 * setup_channel.h — §8.5 setup channel (AES1 provisioning) over the
 * P4<->C61 bus; see bus_proto.h "X25519 setup channel (§8.5)" for the
 * wire protocol, the K_setup/SAS formulas and the state machine.
 *
 * The engine personality (CONFIG_CLOCK_ENGINE_BUILD) runs the §8.5
 * dance: per-session EPHEMERAL X25519, the single
 *   K_setup = HKDF-SHA256(ikm=X25519(shared), salt="",
 *                         info="clock-v5/setup"),
 * the 6-digit SAS, and the CLI's sealed {"aes1","auth_clock"} payload
 * (AAD "setup") — unsealed on the engine and persisted to NVS per the
 * §3 key ledger. The app personality (P4 + S3 tester) is a courier +
 * display: QR pairing panel, SAS digits, the user's confirm/deny
 * answer. It holds NO key material (§18.3/§8.5).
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

/* engine_main: open the channel while unprovisioned — draw the
 * per-session ephemeral X25519 keypair (volatile PSA slot) and the QR
 * password (the only thing persisted), then announce until pairing
 * lands. */
void setup_channel_start(void);

/* bus_server RX (BUS_T_SETUP_REQUEST): the CLI's ephemeral X25519
 * public (bus_setup_request_t, relayed by the P4). Derives K_setup +
 * the SAS digits and relays them to the P4 display
 * (BUS_T_SAS_SHOW); the session is bounded by SETUP_WINDOW (60 s).
 * Runs in the bus rx task context. */
void setup_channel_on_request(const uint8_t *body, uint16_t len);

/* bus_server RX (BUS_T_SAS_CONFIRM): the user compared the clock's
 * and the CLI's SAS digits. ok=true arms the sealed-payload phase;
 * ok=false tears the session down with a FRESH ephemeral. */
void setup_channel_on_confirm(bool ok);

/* bus_server RX (BUS_T_SETUP_SEALED): the CLI's sealed
 * {"aes1","auth_clock"} blob (AES-256-GCM under K_setup, AAD
 * "setup"), relayed opaquely by the P4. GCM-open, parse, persist AES1
 * + AUTH_CLOCK to NVS, close the channel, wipe the session secrets.
 * Anything failing auth is dropped silently (T2/L3). */
void setup_channel_on_sealed(const uint8_t *body, uint16_t len);

/* --- P4 / S3 tester personality ----------------------------------------- */

/* bus_client_start: spawn the setup watcher (logs + continues when no
 * SETUP_ANNOUNCE arrives within CLOCK_SETUP_WAIT_SECONDS — the tester
 * has no C61). */
esp_err_t setup_channel_p4_start(void);

/* bus_client RX (BUS_T_SETUP_ANNOUNCE): store the QR material (the
 * engine's per-session ephemeral pub + password) and refresh the
 * pairing panel. No crypto — the P4 is a courier, not a party. */
void setup_channel_on_announce(const bus_setup_announce_t *a);

/* bus_client RX (BUS_T_HEARTBEAT bit0): the pairing success signal; a
 * 1->0 transition re-arms the pairing UI. */
void setup_channel_on_heartbeat(bool provisioned);

/* bus_client RX (BUS_T_SAS_SHOW): show the engine's 6 SAS digits on
 * the pairing panel for the user to compare with the CLI's. */
void setup_channel_on_sas(const char digits[7]);

#ifdef __cplusplus
}
#endif
