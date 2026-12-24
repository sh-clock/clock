#pragma once
/*
 * sensors_sim.h — harness-only fault-injection API of the sensor
 * simulation (CONFIG_CLOCK_SENSOR_SIM builds; sensors_sim.c is only
 * compiled under that flag, so none of this exists in real-hw builds).
 *
 * Audit 2c (download/audit_testing_chain_s24/): the sim was 100 %
 * happy-path while the real drivers model CRC/garbage/timeout/
 * disconnect — so the honest disconnected-sensor UI states ("----"
 * chips, history gaps, "GPS:---- (disconn)" statusbar) were unreachable
 * in sim. These knobs model the REAL drivers' failure paths so
 * harnesses (QEMU boots, the host visual harness) can drive them.
 *
 * The app NEVER calls these; default behavior with no fault injected is
 * EXACTLY the pre-existing happy path.
 *
 * SPDX-License-Identifier: GPL-3.0
 */

#include <stdbool.h>
#include <stdint.h>
#include "wake_word.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef enum {
    SENSORS_SIM_LD2450 = 0,     /* mmWave radar (UART1)               */
    SENSORS_SIM_SCD30,          /* CO2/temp/hum (I2C 0x61, CRC8)      */
    SENSORS_SIM_VEML7700,       /* lux (I2C 0x10)                     */
    SENSORS_SIM_LD6003,         /* 60 GHz HR radar (UART3)            */
    SENSORS_SIM_GPS,            /* NMEA GNSS (UART2)                  */
    SENSORS_SIM_GT911,          /* capacitive touch (I2C 0x5D/0x14)   */
    SENSORS_SIM_SENSOR_COUNT,
} sensors_sim_sensor_t;

typedef enum {
    SENSORS_SIM_FAULT_NONE = 0,
    /* chip absent since boot: probe fails -> *_connected=false from
     * the first poll (scd30.c !s_ok, veml7700.c add_device fail,
     * ld6003.c not-wired stub, gps: no module). */
    SENSORS_SIM_FAULT_DISCONNECTED,
    /* wire cut / module hangs: no data at all. The real drivers'
     * watchdogs then flip *_connected=false after their window
     * (LD2450 5 s, LD6003 3 s, GPS 60 s; scd30's "data not ready"
     * keeps connected=true with no valid data; veml7700/gt911 have no
     * watchdog — every read errors -> immediate). */
    SENSORS_SIM_FAULT_TIMEOUT,
    /* frames arrive but every one is dropped (CRC/header invalid):
     * ld2450.c resyncs past garbage, scd30.c drops CRC-mismatch reads
     * (connected stays true, no valid data), veml7700 reads error ->
     * disconnected, ld6003/gps garbage lines never feed their
     * watchdogs -> same disconnect as TIMEOUT, gt911 clamps garbage
     * point counts -> released sample. */
    SENSORS_SIM_FAULT_GARBAGE,
} sensors_sim_fault_t;

/* Inject/clear one sensor's fault (SENSORS_SIM_FAULT_NONE restores the
 * exact happy path). Safe to call at any time; each transition logs
 * once, mirroring the real drivers' edge-triggered ESP_LOGW lines. */
void sensors_sim_inject_fault(sensors_sim_sensor_t sensor,
                               sensors_sim_fault_t fault);

/* Current knob state (harness assertions). */
sensors_sim_fault_t sensors_sim_fault_of(sensors_sim_sensor_t sensor);

/* Hard alarm switch (session 34): harness-only knob mirroring the real
 * SPST on SENSOR_HAL_ALARM_SW. Default OFF (open); flip it to script
 * "switch ON -> periodic re-fires" scenarios in sim builds. The app
 * reads it only through sensor_hal_alarm_switch_on(). */
void sensor_hal_sim_alarm_switch_set(bool on);

/* Wake word (S35 INMP441 sim): "speak" a word into the engine. */
void sensor_sim_wake_word_inject(ww_word_t word);

#ifdef __cplusplus
}
#endif
