#pragma once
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

#ifdef __cplusplus
}
#endif

/* internal: shared with bus_client.c */
void rows_batch_apply(const uint8_t *body, uint16_t len);
#if CONFIG_CLOCK_SENSOR_SIM
void bus_engine_sim_task(void *arg);
#endif
