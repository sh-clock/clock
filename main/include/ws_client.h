#pragma once
/*
 * ws_client.h — WebSocket radar client (§10, §18.2). The C61 owns the
 * connection: it seals clock->ui events (ring/silenced/snoozed) and
 * the periodic status frames under K_c2u, applies the replay window
 * on authenticated incoming frames, and validates ui->clock
 * exit_proofs against the outstanding require_exit occurrence.
 *
 * Direction rules (§10, enforced clock-side by self-discipline): the
 * clock NEVER originates exit_proof on the WS — a local proof (P4
 * user interaction / LD2450 absence, relayed over the bus) is sealed
 * under K_c2u, validated engine-side and handed back to the P4 to
 * stop the escalation.
 *
 * SPDX-License-Identifier: GPL-3.0
 */

#include <esp_err.h>
#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

esp_err_t ws_client_start(void);

/* P4 alarm-engine emissions, relayed over the bus (BUS_T_ALARM_EVENT):
 * ring/silenced/snoozed become §10 WS event frames; missed feeds the
 * §11 status "missed" latch (never a WS frame). Never blocks: the
 * message is queued for the ws task (L4). alarm_kind is a
 * clock_alarm_event_kind_t. */
void ws_client_send_alarm_event(uint8_t alarm_kind, const char *alm,
                                const char *date, uint32_t ts,
                                bool require_exit);

/* Local exit proof (P4 -> engine EXIT_PROOF, §18.3/§18.4): sealed here
 * (occ = HMAC under K_c2u), validated against the outstanding
 * require_exit occurrence, then relayed back to the P4 as
 * BUS_T_EXIT_PROOF_SEALED to stop the escalation. NOT sent on the WS
 * (§10: a clock-class connection must not originate exit_proof). */
void ws_client_proof_local(const char *alm, const char *date);

/* Power-mode state for the periodic status frame (from bus TELEMETRY,
 * bus_server.c relays it). clock_mode is a clock_mode_t as u8. */
void ws_client_set_presence(uint8_t clock_mode);

/* Wall clock (unix seconds) used for frame ts and the replay window.
 * Weak: the host selftest overrides it with the virtual clock. */
uint32_t ws_time_now(void);

#ifdef __cplusplus
}
#endif
