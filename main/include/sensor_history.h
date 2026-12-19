#pragma once
/*
 * sensor_history.h — historical sensor readings for the graph UI.
 *
 * Two layers:
 *
 *  1. RAM ring, one independent ring per sensor kind, minute-resolution
 *     samples, CONFIG_CLOCK_SD_HISTORY_RAM_HOURS hours (default 48 h =
 *     2880 samples/kind) — serves the graph UI's queries from RAM.
 *  2. Persistent layer: one CSV line per minute, in daily files
 *     (YYYY-MM-DD.csv) on storage — TF card (SDMMC+FATFS) on the P4,
 *     wear-levelled FAT on the internal "storage" partition on the S3
 *     tester, plain files under $SENSOR_HISTORY_DIR on host builds.
 *     At boot the newest daily files are read back into the RAM rings,
 *     so the graph is immediately useful after a reboot.
 *
 * The five functions below are the PINNED API the graph UI codes
 * against; changing a signature breaks the UI build.
 *
 * SPDX-License-Identifier: GPL-3.0
 */

#include <stdint.h>
#include <stdbool.h>
#include <stddef.h>
#include <esp_err.h>

#include "clock_model.h"

#ifdef __cplusplus
extern "C" {
#endif

/* Kinds kept in the history (GPS/uncertainty/presence are excluded by
 * design: they are not graphable series). Order is part of the CSV
 * column order (ts,co2,hr,temp,hum,lux). */
typedef enum {
    SENSOR_HIST_CO2,      /* SCD30 co2_ppm            */
    SENSOR_HIST_HR,       /* LD6003 heart_rate_bpm    */
    SENSOR_HIST_TEMP,     /* SCD30 temperature_c     */
    SENSOR_HIST_HUM,      /* SCD30 humidity_pct      */
    SENSOR_HIST_LUX,      /* VEML7700 lux            */
    SENSOR_HIST_KIND_COUNT
} sensor_hist_kind_t;

/* Decimate the 1 Hz sensor snapshot into the history. Called from the
 * sensor task after the snapshot updates (~1 Hz).
 *
 * Decimation rule: the first push in each minute that carries at least
 * one valid reading records that minute (ring insert + CSV line);
 * later pushes in the same minute are ignored, minutes with no valid
 * reading at all stay gaps. Invalid kinds are gaps (empty CSV field,
 * no ring sample) — disconnected sensors are not recorded as zeroes.
 *
 * With CONFIG_CLOCK_SENSORS_SIM the store records the simulated feed
 * the same way — no sim-specific code in the store. */
void sensor_history_push(const clock_sensors_t *snap);

/* Oldest-first minute-resolution samples of one kind, from the RAM
 * rings. Returns up to max_n of the NEWEST samples inside the last
 * `hours` hours (ts strictly newer than now - hours*3600, and not in
 * the future), ordered oldest first. Returns the number of samples
 * written to out_ts_min[]/out_val[] (0..max_n).
 *
 * max_n == 0 (or NULL arrays) is a counting query: returns how many
 * matching samples exist without writing anything. */
size_t sensor_history_query(sensor_hist_kind_t kind, uint32_t hours,
                            uint32_t *out_ts_min, float *out_val,
                            size_t max_n);

/* Mount the persistent layer (TF card on P4 / internal partition on
 * S3 / env dir on host). Call once at boot, before the sensor task
 * pushes. Absent storage is NOT fatal: one LOGW, then the store keeps
 * the RAM window only and sensor_history_storage_ok() stays false.
 * Non-ESP (host) builds need no Kconfig: a plain directory is used. */
esp_err_t sensor_history_storage_init(void);

/* False until/unless the persistent layer mounted and stays healthy.
 * A write failure later (card removed, partition full) degrades the
 * same way: RAM window only. The ring always records. */
bool sensor_history_storage_ok(void);

/* Human-readable state for the graph UI ("TF card /sdcard (SDMMC
 * 4-bit)", "flash /history (wear-levelled FAT)", "host ...", or an
 * honest degraded explanation ending in "in-RAM window only"). */
const char *sensor_history_storage_desc(void);

#ifdef __cplusplus
}
#endif
