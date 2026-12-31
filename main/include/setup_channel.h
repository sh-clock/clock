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

/* v5.11 (wave-7 F4), engine: where the K_ota_bus export dance stands.
 * WAITING = exported, the P4's proof-of-hold ack has not verified yet;
 * CONFIRMED = ack verified (the P4 demonstrably holds the key);
 * FAILED = export + the single re-export both went un-acked (or the
 * ack mismatched) — OTA control frames will not authenticate on the
 * P4 until the next re-pair; IDLE = no export armed this boot. */
typedef enum {
    SETUP_OTA_BUS_IDLE = 0,
    SETUP_OTA_BUS_WAITING,
    SETUP_OTA_BUS_CONFIRMED,
    SETUP_OTA_BUS_FAILED,
} setup_ota_bus_export_state_t;

setup_ota_bus_export_state_t setup_channel_ota_bus_export_state(void);

/* bus_server RX (BUS_T_OTA_BUS_KEY_ACK, 0x8D): the P4's proof it holds
 * K_ota_bus — first BUS_OTA_BUS_ACK_LEN bytes of
 * HMAC-SHA256(K_ota_bus, "ota-bus-ack"). A mismatching or
 * out-of-window ack is logged and ignored (the ack-timeout re-export
 * is the recovery path, never the ack itself). Engine personality. */
void setup_channel_on_ota_bus_ack(const uint8_t *body, uint16_t len);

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

/* ota_update.c (P4 ota task), v5.11 wave-7 F4: the result of THIS
 * side's K_ota_bus enroll (NVS "otakey"/"busmac"), reported after the
 * ack was sent. ok=false surfaces on the pairing panel (state 3) —
 * the clock is paired but OTA control frames will not authenticate
 * until a re-pair; a later ok=true restores the paired state. P4
 * personality. */
void setup_channel_ota_enroll_result(bool ok);

#ifdef __cplusplus
}
#endif
