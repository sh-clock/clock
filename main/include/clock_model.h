#pragma once
/*
 * clock_model.h — shared data model for the whole clock (P4 app, C61
 * engine, sim builds). Mirrors protocol v5.0 row types (alarms,
 * calendar buckets, todos) plus the sensor snapshot and power-mode
 * state machine.
 *
 * SPDX-License-Identifier: GPL-3.0
 */

#include <stdint.h>
#include <stdbool.h>
#include <stddef.h>
#include <time.h>

#ifdef __cplusplus
extern "C" {
#endif

/* ------------------------------------------------------------------ */
/* Clock power modes (state machine)                                    */
/* ------------------------------------------------------------------ */

typedef enum {
    CLOCK_MODE_ACTIVE = 0,     // everything on, glTF wallpaper rendering
    CLOCK_MODE_DAY_IDLE,       // screen off, LD2450 gates presence
    CLOCK_MODE_NIGHT_STANDBY,  // screen on black background + orange text, radios off
    CLOCK_MODE_NIGHT_SLEEP,    // only SCD30 + GNSS + LD6003 (if HR detectable) on LP domain
    CLOCK_MODE_ALARM,
    CLOCK_MODE_COUNT,
} clock_mode_t;

const char *clock_mode_name(clock_mode_t mode);

/* ------------------------------------------------------------------ */
/* Sensor snapshot — one struct sampled by the sensor task; the UI and */
/* power-mode logic read it atomically (seqlock-style counter).        */
/* ------------------------------------------------------------------ */

typedef struct {
    uint32_t seq;            // even = stable, odd = being written
    /* SCD30 */
    float    co2_ppm;        // ppm
    float    temperature_c;
    float    humidity_pct;
    bool     co2_valid;
    /* LD6003 */
    bool     presence;        // radar presence
    uint8_t  heart_rate_bpm;  // 0 = not detectable
    bool     hr_valid;
    uint8_t  breath_rpm;      // breaths/min, 0 when absent
    uint16_t ld6003_dist_cm;  // distance to subject, cm, 0 when absent
    /* LD2450 */
    bool     ld2450_present;  // someone in the room (gated, light rule)
    bool     ld2450_moving;   // any target above the wake-speed threshold
    int16_t  ld2450_x_mm;     // last target position
    int16_t  ld2450_y_mm;
    /* VEML7700 */
    float    lux;
    bool     lux_valid;
    /* GNSS */
    uint8_t  gps_sats;        // satellites in fix
    uint8_t  gps_signal;      // 0..4 qualitative signal intensity for status bar
    uint32_t gps_uncertainty;  // estimated 2D accuracy (m), live
    bool     gps_fix;
    /* per-sensor health for honest disconnected reporting */
    bool     scd30_connected;
    bool     ld2450_connected;
    bool     ld6003_connected;
    bool     veml7700_connected;
    bool     gps_connected;
} clock_sensors_t;

/* ------------------------------------------------------------------ */
/* Alarm rows (protocol §11 payload, decrypted form)                    */
/* ------------------------------------------------------------------ */

#define CLOCK_ALARM_MAX 12
#define CLOCK_ALARM_LABEL_MAX 64

typedef enum {
    CLOCK_ALARM_WEEKLY = 0,  // days mask, bit0=Mon .. bit6=Sun
    CLOCK_ALARM_ONCE,
} clock_alarm_kind_t;

typedef struct {
    char     id[16+36+1];            // "alm:" + uuid4 (44 bytes total with NUL)
    clock_alarm_kind_t kind;         // weekly | once
    uint8_t  days;                  // weekly only
    uint16_t date_packed;            // once only: (year-2000)<<9|month<<5|day
    uint8_t  hh, mm;
    char     label[CLOCK_ALARM_LABEL_MAX];
    bool     enabled;
    bool     require_exit;
    /* engine-side runtime state (not part of the row payload) */
    char     last_fired_date[11];    // "YYYY-MM-DD", suppresses re-fire
} clock_alarm_t;

/* Calendar bucket events (protocol §12 payload, decrypted) */
#define CLOCK_CAL_EVENTS_MAX 16

typedef struct {
    char     id[2+36+1];             // "d:"/"t:" + uuid
    uint16_t date_packed;            // (year-2000)<<9|month<<5|day
    uint8_t  hh, mm;
    char     title[CLOCK_ALARM_LABEL_MAX];
    uint8_t  priority;
} clock_cal_event_t;

typedef struct {
    char     id[4+8+1];              // "cal:" + yyyymmdd (row id)
    clock_cal_event_t events[CLOCK_CAL_EVENTS_MAX];
    uint8_t count;
} clock_cal_bucket_t;
#define CLOCK_CAL_BUCKETS_MAX 23     // §12: sliding window [today-1..today+21]

/* Todos (protocol §13 payload, decrypted) */
#define CLOCK_TODO_MAX 64

typedef struct {
    char     id[5+36+1];             // "todo:" + uuid
    char     text[CLOCK_ALARM_LABEL_MAX];
    bool     done;
    uint32_t done_at;                // unix seconds, 0 if null
    uint8_t  pri;
} clock_todo_t;

/* ------------------------------------------------------------------ */
/* Settings (local UI two-way sync; NTP is unnecessary — GPS time)     */
/* ------------------------------------------------------------------ */

typedef struct {
    /* Night/day schedule — hint, not hard enforcement */
    uint8_t  night_start_hh, night_start_mm;   // e.g. 22:00
    uint8_t  day_start_hh, day_start_mm;       // e.g. 07:00
    uint16_t night_lux_threshold;              // lx
    bool     alarm_override_schedule;          // alarm may cross boundaries
    /* Alarm ramp */
    uint8_t  alarm_volume_max;                  // percent (cap 60 default)
    uint16_t alarm_ramp_seconds;
    /* Absence timeout */
    uint16_t absence_timeout_min;               // ACTIVE -> DAY_IDLE
    /* Display (local UI DISPLAY section) */
    bool     wallpaper_on;                      // ACTIVE wallpaper render
    uint8_t  display_brightness;                 // backlight percent 10..100
    uint16_t hardsw_period_min;                  // hard-switch re-fire period, min (5..120)
    /* Wake words (S35 INMP441): template-matched 'clock on/off' */
    bool     wake_word_enabled;
    uint8_t  wake_word_sensitivity;              // 0 lax .. 100 strict
    /* WiFi/AP credentials are NOT here: they live in the engine's NVS */
} clock_settings_t;

/* Default settings; persistence layer stores a blob in NVS. */
void clock_settings_defaults(clock_settings_t *s);

/* ------------------------------------------------------------------ */
/* App status: things the SSD1306 status bar renders                    */
/* ------------------------------------------------------------------ */

typedef enum {
    CLOCK_NET_OFF = 0,
    CLOCK_NET_CONNECTING,
    CLOCK_NET_UP,
} clock_net_state_t;

typedef struct {
    clock_net_state_t net;
    int8_t   wifi_rssi;             // dBm, INT8_MIN if unknown
    bool     c61_up;                // engine bus heartbeat seen recently
    bool     c61_suspend;           // engine should quiesce radios (night)
    uint32_t next_alarm_ts;         // unix seconds of next firing, 0 if none
    uint8_t  gps_signal;
    uint32_t gps_uncertainty;
    uint32_t engine_ep;              // C61-reported key epoch (§2: EPOCH_
                                     // WIDTH u32 — F7: was uint16_t, which
                                     // truncated ep > 65535 on the P4 even
                                     // though the CONFIG_VER bus frame
                                     // carries the full u32)
} clock_status_t;

/* ------------------------------------------------------------------ */
/* Alarm engine events (drives UI + audio + WS events)                  */
/* ------------------------------------------------------------------ */

typedef enum {
    CLOCK_ALARM_RING = 0,
    CLOCK_ALARM_SNOOZED,
    CLOCK_ALARM_SILENCED,
    CLOCK_ALARM_MISSED,             // escalation cap reached (§11)
} clock_alarm_event_kind_t;

typedef struct {
    clock_alarm_event_kind_t kind;
    clock_alarm_t alarm;
    uint32_t ts;                    // unix seconds
    char     date[11];             // "YYYY-MM-DD" occurrence date
    char     occ[17];              // hex16 occurrence (§10) for WS event
} clock_alarm_event_t;

#ifdef __cplusplus
}
#endif
