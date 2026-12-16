#pragma once
/*
 * alarm_engine.h — alarm trigger authority (protocol §11).
 *
 * SPDX-License-Identifier: GPL-3.0
 */

#include "clock_model.h"
#include <esp_err.h>
#include <stdbool.h>
#include <freertos/FreeRTOS.h>

#ifdef __cplusplus
extern "C" {
#endif

esp_err_t alarm_engine_start(void);
QueueHandle_t alarm_engine_event_queue(void);

/* UI callbacks for the alarm interaction model. */
void alarm_engine_silence(const char *alm);
void alarm_engine_snooze(const char *alm, uint16_t minutes);
void alarm_engine_notify_exit_proof(const char *alm, const char *date);

/* ---- user-facing termination surface (UI buttons; callable from any
 * task — internally locked against the scheduler tick) ---- */

/* True while an alarm is audibly ringing (banner/UI + sim feed on it). */
bool alarm_is_active(void);

/* Tap SILENCE: stops ramping/audio/LEDs and marks the ringing alarm
 * done (emits SILENCED). require_exit alarms are NOT hand-silenceable
 * (§11): they end via exit proof or the escalation cap. */
void alarm_user_silence(void);

/* Hold SNOOZE: re-rings the ringing alarm in `minutes` minutes
 * (hard-capped at 30). require_exit alarms are exempt. */
void alarm_user_snooze(uint16_t minutes);

/* LD2450 verdict, fed by the sensor task (LD2450 is the PRIMARY
 * presence sensor during ALARM — the LD6003 is powered down then).
 * "Nobody in the room for CLOCK_ALARM_EXIT_ABSENCE_SECONDS" ends a
 * ringing require_exit alarm: exit proof + SILENCED + bus frame. */
void alarm_engine_set_presence(bool person_present);

/* Called by the event pump when a ring event is observed (opens the
 * escalation slot for require_exit alarms). */
void alarm_engine_ring_seen(const clock_alarm_event_t *ev);

/* last_fired persistence (NVS): survives reboot per §11. */
void alarm_state_save(const char *alm_id, const char *date);
void alarm_state_load_all(void);

#ifdef __cplusplus
}
#endif

/* Next firing time (unix seconds) across enabled alarms; 0 if none. */
uint32_t alarm_engine_next_ts(void);
