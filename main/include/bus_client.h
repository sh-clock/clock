#pragma once

#include "bus_proto.h"   /* bus_setup_request_t (v5.2 setup channel) */
/*
 * bus_client.h — P4-side bus endpoint: talks to the C61 engine over
 * UART (or the sim loopback when the engine is simulated).
 *
 * SPDX-License-Identifier: GPL-3.0
 */

#include <esp_err.h>

#ifdef __cplusplus
extern "C" {
#endif

esp_err_t bus_client_start(void);

/* True while a C61 heartbeat (bus traffic of any kind) was seen within
 * the last 5 seconds — feeds the statusbar "C61 up" field. */
bool bus_client_engine_alive(void);

/* UI: request engine suspend (night modes quiesce the radios). */
void bus_client_suspend_engine(bool suspend);

/* UI: relay exit proof (user dismissed a require_exit alarm by leaving
 * the room: LD2450 exit detection -> EXIT_PROOF to the engine). */
void bus_client_send_exit_proof(const char *alm, const char *date);

/* v5.2 setup channel: X25519/HKDF/HMAC pairing request to the C61.
 * v5.3: tlvs/tlvs_len append OPTIONAL trailing TLVs after the fixed
 * 80-byte body (sealed wifi credentials, <= BUS_SETUP_TLV_AREA_MAX);
 * tlvs_len 0 sends the plain v5.2 frame that old engines expect. */
void bus_client_send_setup_request(const bus_setup_request_t *r,
                                   const uint8_t *tlvs, uint16_t tlvs_len);

#ifdef __cplusplus
}
#endif

/* internal: shared with bus_client.c */
void rows_batch_apply(const uint8_t *body, uint16_t len);
#if CONFIG_CLOCK_SENSOR_SIM
void bus_engine_sim_task(void *arg);
#endif
