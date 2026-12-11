/*
 * alarm_state.c — last_fired persistence (§11: "the ALARM ENGINE
 * persists last_fired(alm_id) = date at fire time and suppresses
 * while date <= last_fired. Survives reboot."). NVS namespace
 * "alarmst", key = alarm id, value = "YYYY-MM-DD".
 *
 * SPDX-License-Identifier: GPL-3.0
 */

#include <string.h>
#include <esp_log.h>
#include <nvs.h>

#include "clock_model.h"
#include "clock_app.h"
#include "alarm_engine.h"

static const char *TAG = "alarmst";

void alarm_state_save(const clock_alarm_t *alarms, size_t count)
{
    nvs_handle_t h;
    if (nvs_open("alarmst", NVS_READWRITE, &h) != ESP_OK) {
        ESP_LOGE(TAG, "nvs open failed");
        return;
    }
    for (size_t i = 0; i < count; i++) {
        if (alarms[i].last_fired_date[0]) {
            nvs_set_str(h, alarms[i].id, alarms[i].last_fired_date);
        }
    }
    nvs_commit(h);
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
    if (nvs_open("alarmst", NVS_READONLY, &h) != ESP_OK) {
        return;   // no persisted state yet
    }
    for (size_t i = 0; i < n; i++) {
        char date[11] = { 0 };
        size_t len = sizeof(date);
        if (nvs_get_str(h, alarms[i].id, date, &len) == ESP_OK) {
            memcpy(alarms[i].last_fired_date, date, sizeof(date) - 1);
            alarms[i].last_fired_date[sizeof(date) - 1] = 0;
        }
    }
    nvs_close(h);
    clock_row_cache_replace(alarms, n);
    ESP_LOGI(TAG, "restored last_fired for %u alarms", (unsigned)n);
}
