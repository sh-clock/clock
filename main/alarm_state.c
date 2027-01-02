/*
 * alarm_state.c — device-side per-alarm persistence (§11 + local UI):
 *  - last_fired(alm_id) = date: suppresses re-fire while
 *    date <= last_fired, survives reboot.
 *  - alarm_opts(alm_id): per-alarm option overrides for the local
 *    settings UI (volume/ramp/night-override/light/sound). Absent =
 *    the global clock_settings_t apply (audio_alarm.c falls back).
 *
 * NVS keys are limited to 15 characters — alarm ids ("alm:"+uuid4) are
 * up to 40 — so per-alarm entries live under hashed keys:
 * namespace "alarmst", key "f%08x" (FNV-1a of the id, 9 chars) ->
 * "YYYY-MM-DD"; namespace "alarmopt", key "o%08x" -> 4-byte blob
 * (alarm_opts_t). Also mirrors last_fired into the row cache on load.
 * Stale keys of deleted alarms are harmless (never read for an id not
 * in the cache) — same property as last_fired.
 *
 * SPDX-License-Identifier: GPL-3.0
 */

#include <string.h>
#include <stdio.h>
#include <esp_log.h>
#include <nvs.h>

#include "clock_model.h"
#include "clock_app.h"
#include "alarm_engine.h"

static const char *TAG = "alarmst";

#define NVS_NS "alarmst"

/* FNV-1a 32-bit: stable, tiny; collision chance over <=12 alarms is
 * negligible. NOTE (wave-10 P3, honest comment): a collision would at
 * worst suppress the WRONG alarm for one day — the load path keys
 * purely by hash and does NOT recheck id/date equality (the stored
 * value is only a date; there is no id inside the record to recheck
 * against). Accepted risk: the phone-owned row payload re-syncs from
 * the engine, so the blast radius is one missed occurrence. */
static uint32_t id_hash(const char *id)
{
    uint32_t h = 2166136261u;
    for (const char *p = id; *p; p++) {
        h ^= (uint8_t)*p;
        h *= 16777619u;
    }
    return h;
}

void alarm_state_save(const char *alm_id, const char *date)
{
    nvs_handle_t h;
    if (nvs_open(NVS_NS, NVS_READWRITE, &h) != ESP_OK) {
        ESP_LOGE(TAG, "nvs open failed");
        return;
    }
    char key[10];
    snprintf(key, sizeof(key), "f%08x", (unsigned)id_hash(alm_id));
    esp_err_t err = nvs_set_str(h, key, date);
    if (err == ESP_OK) {
        err = nvs_commit(h);
    }
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "nvs write %s: %s", key, esp_err_to_name(err));
    }
    nvs_close(h);
}

void alarm_state_load_all(void)
{
    clock_alarm_t alarms[CLOCK_ALARM_MAX];
    size_t n = clock_row_cache_alarms(alarms, CLOCK_ALARM_MAX);
    if (n == 0) {
        return;
    }
    nvs_handle_t h;
    if (nvs_open(NVS_NS, NVS_READONLY, &h) != ESP_OK) {
        return;   /* no persisted state yet */
    }
    size_t restored = 0;
    for (size_t i = 0; i < n; i++) {
        char key[10];
        snprintf(key, sizeof(key), "f%08x", (unsigned)id_hash(alarms[i].id));
        char date[11] = { 0 };
        size_t len = sizeof(date);
        if (nvs_get_str(h, key, date, &len) == ESP_OK) {
            memcpy(alarms[i].last_fired_date, date, sizeof(date) - 1);
            alarms[i].last_fired_date[sizeof(date) - 1] = 0;
            restored++;
        } else {
            alarms[i].last_fired_date[0] = 0;
        }
    }
    nvs_close(h);
    clock_row_cache_replace(alarms, n);
    ESP_LOGI(TAG, "restored last_fired for %u/%u alarms",
             (unsigned)restored, (unsigned)n);
}

/* ---- per-alarm option overrides (local settings UI) ------------------- */

#define OPTS_NS "alarmopt"

bool alarm_opts_load(const char *alm_id, alarm_opts_t *out)
{
    nvs_handle_t h;
    if (nvs_open(OPTS_NS, NVS_READONLY, &h) != ESP_OK) {
        return false;
    }
    char key[10];
    snprintf(key, sizeof(key), "o%08x", (unsigned)id_hash(alm_id));
    alarm_opts_t o;
    size_t len = sizeof(o);
    bool ok = nvs_get_blob(h, key, &o, &len) == ESP_OK &&
              len == sizeof(o) && (o.flags & ALARM_OPT_ARMED);
    nvs_close(h);
    if (ok && out) {
        *out = o;
    }
    return ok;
}

void alarm_opts_store(const char *alm_id, const alarm_opts_t *o)
{
    nvs_handle_t h;
    if (nvs_open(OPTS_NS, NVS_READWRITE, &h) != ESP_OK) {
        ESP_LOGE(TAG, "nvs open failed (opts)");
        return;
    }
    char key[10];
    snprintf(key, sizeof(key), "o%08x", (unsigned)id_hash(alm_id));
    esp_err_t err = nvs_set_blob(h, key, o, sizeof(*o));
    if (err == ESP_OK) {
        err = nvs_commit(h);
    }
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "nvs write %s: %s", key, esp_err_to_name(err));
    }
    nvs_close(h);
}

void alarm_opts_clear(const char *alm_id)
{
    nvs_handle_t h;
    if (nvs_open(OPTS_NS, NVS_READWRITE, &h) != ESP_OK) {
        return;   /* nothing persisted yet */
    }
    char key[10];
    snprintf(key, sizeof(key), "o%08x", (unsigned)id_hash(alm_id));
    esp_err_t err = nvs_erase_key(h, key);
    if (err == ESP_OK) {
        err = nvs_commit(h);
    }
    if (err != ESP_OK && err != ESP_ERR_NVS_NOT_FOUND) {
        ESP_LOGW(TAG, "nvs erase %s: %s", key, esp_err_to_name(err));
    }
    nvs_close(h);
}
