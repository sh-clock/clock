#pragma once

#include "bus_proto.h"   /* bus frame types/structs (§18.4 + §8.5 setup) */
/*
 * bus_client.h — P4-side bus endpoint: talks to the C61 engine over
 * UART (or the sim loopback when the engine is simulated).
 *
 * SPDX-License-Identifier: GPL-3.0
 */

#include <esp_err.h>
#include <stdbool.h>

#ifdef __cplusplus
extern "C" {
#endif

esp_err_t bus_client_start(void);

/* True while a C61 heartbeat (bus traffic of any kind) was seen within
 * the last 5 seconds — feeds the statusbar "C61 up" field. */
bool bus_client_engine_alive(void);

/* UI: report the app power mode to the engine (TELEMETRY; night modes
 * quiesce the radios, and the C61 maps it to the §10 status "state"). */
void bus_client_telemetry(uint8_t clock_mode);

/* UI: relay exit proof (user dismissed a require_exit alarm by leaving
 * the room: LD2450 exit detection -> EXIT_PROOF to the engine). */
void bus_client_send_exit_proof(const char *alm, const char *date);

/* §8.5 setup channel: the user's SAS comparison answer (BUS_T_SAS_
 * CONFIRM, body = u8 ok). ok=true arms the engine's sealed-payload
 * phase; ok=false tears the session down with a fresh ephemeral.
 * (The P4 no longer originates SETUP_REQUEST — since v5.8 it is a
 * courier + display in the pairing, not a party: the CLI's frames are
 * relayed, never generated here.) */
void bus_client_send_sas_confirm(bool ok);

/* v5.5 §18.4 bus-streaming OTA, P4 -> engine. Both bodies are
 * pre-sealed by ota_update.c under K_ota_bus; these just frame them. */
/* Accepted update offer: ask the engine to stream it ("otastart" MAC). */
void bus_client_ota_start(const bus_ota_start_t *s);
/* Ack one streaming step (BUS_OTA_ACK_BLOCK/_BEGIN/_COMMIT + status). */
void bus_client_ota_ack(const bus_ota_ack_t *a);
/* v5.11 (wave-7 F4): K_ota_bus enrollment ACK — the first
 * BUS_OTA_BUS_ACK_LEN bytes of HMAC-SHA256(K_ota_bus, "ota-bus-ack"),
 * sent by the ota task after the NVS enroll commits (proof-of-hold). */
void bus_client_ota_bus_key_ack(const uint8_t ack[BUS_OTA_BUS_ACK_LEN]);

#ifdef __cplusplus
}
#endif

/* rows_batch_apply moved to row_json.c (the P4 row-ingest unit) and is
 * declared in row_json.h. */
#if CONFIG_CLOCK_SENSOR_SIM
void bus_engine_sim_task(void *arg);
#endif
