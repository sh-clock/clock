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
#include <freertos/queue.h>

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
 * ringing require_exit alarm: exit proof + SILENCED + bus frame.
 * Feed a verdict ONLY while the radar is powered AND connected. */
void alarm_engine_set_presence(bool person_present);

/* No-data feed (radar powered off by the night modes, or
 * disconnected): honest-sensor principle — no-data is NOT "nobody in
 * the room". Absence accrual is HELD (stamp cleared, nothing latched,
 * nothing marked present); the next set_presence() verdict starts the
 * absence clock fresh, so powered-off silence can never age into the
 * §11 exit rule. The PHONE source survives this call: it covers
 * exactly the radar's blind windows (see alarm_engine_phone_presence).
 */
void alarm_engine_presence_unknown(void);

/* Phone-presence source (§10 ui status "state", advisory — relayed by
 * the engine as the §18.4 sketch PRESENCE frame from bus_client.c):
 * true = the ui reported "present"/"night" (the user is home, night =
 * asleep at home), false = "away". Only feeds the effective verdict
 * while the radar has no data (the room sensor outranks the carried
 * phone when it can actually see the room); a phone "away" that holds
 * for CLOCK_ALARM_EXIT_ABSENCE_SECONDS while the radar is dark ends a
 * ringing require_exit alarm — "person left => alarm ends" (§11). */
void alarm_engine_phone_presence(bool present);

/* Called by the event pump when a ring event is observed (opens the
 * escalation slot for require_exit alarms). */
void alarm_engine_ring_seen(const clock_alarm_event_t *ev);

/* ---- WS radar emission sink (§10/§11: ring/silenced/snoozed/missed
 * "flow back as clock events, WS only") ----------------------------------
 * Registered ONCE by the personality that owns the transport: the P4
 * registers the bus relay (BUS_T_ALARM_EVENT -> C61 -> WS); a future
 * monolithic build registers the local ws emitter instead. Called from
 * the alarm engine's emit() on the alarm task / UI tasks — must never
 * block (L4). */
typedef void (*alarm_engine_ws_sink_t)(const clock_alarm_event_t *ev);
void alarm_engine_set_ws_sink(alarm_engine_ws_sink_t sink);

/* last_fired persistence (NVS): survives reboot per §11. */
void alarm_state_save(const char *alm_id, const char *date);
void alarm_state_load_all(void);

/* ---- per-alarm option overrides (local UI; plan: "the user has the
 * option to set ALL options") ------------------------------------------
 *
 * Device-side NVS record keyed by the alarm id (same hashed-key scheme
 * as last_fired — the phone-owned row payload §11 has no per-alarm
 * option fields, so overrides live on the device only, exactly like
 * last_fired). Absent record = the global clock_settings_t values
 * drive the ring; the RING executor (audio_alarm.c) applies an armed
 * record over them. */
typedef struct {
    uint8_t  volume;    /* percent 0..100 (ramp target) */
    uint8_t  flags;     /* ALARM_OPT_* bits */
    uint16_t ramp_s;    /* ramp seconds 0..3600 */
} alarm_opts_t;

#define ALARM_OPT_ARMED     0x01   /* record applies (armed) */
#define ALARM_OPT_OVERRIDE  0x02   /* may cross the night/day boundary */
#define ALARM_OPT_LIGHT     0x04   /* LED flash on ring */
#define ALARM_OPT_SOUND     0x08   /* audio ramp on ring */
#define ALARM_OPT_HARDSW    0x10   /* session 34: THE alarm the hard toggle switch drives (periodic re-fires while the switch reads ON) */

/* ---- hard alarm switch introspection (session 34; harness-only) ------
 * The stress scenarios assert on these between scripted switch flips:
 * _linked() = an enabled alarm carries ALARM_OPT_HARDSW right now;
 * _next_ts() = the scheduled epoch of the next periodic re-fire (0 when
 * the switch is OFF / no alarm is linked). */
bool alarm_engine_hardsw_linked(void);
uint32_t alarm_engine_hardsw_next_ts(void);

/* Returns true and fills *out when an ARMED record exists for the id
 * (a record with ALARM_OPT_ARMED clear reads as absent). */
bool alarm_opts_load(const char *alm_id, alarm_opts_t *out);
/* Stores the record for alm_id (upsert). */
void alarm_opts_store(const char *alm_id, const alarm_opts_t *o);
/* Deletes the record: the alarm falls back to the global settings. */
void alarm_opts_clear(const char *alm_id);

#ifdef __cplusplus
}
#endif

/* Next firing time (unix seconds) across enabled alarms; 0 if none. */
uint32_t alarm_engine_next_ts(void);
