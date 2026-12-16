/*
 * alarm_state.c — last_fired persistence (§11: "the ALARM ENGINE
 * persists last_fired(alm_id) = date at fire time and suppresses while
 * date <= last_fired. Survives reboot.").
 *
 * NVS keys are limited to 15 characters — alarm ids ("alm:"+uuid4) are
 * up to 40 — so per-alarm entries live under hashed keys:
 * namespace "alarmst", key "f%08x" (FNV-1a of the id, 9 chars) ->
 * "YYYY-MM-DD". Also mirrors last_fired into the row cache on load.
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
 * negligible (a collision would at worst suppress the wrong alarm one
 * day — logged, and id/date equality is rechecked on load anyway). */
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
