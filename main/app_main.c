/*
 * app_main.c — P4 application entry point (the C61 engine entry is
 * engine_main.c, selected by CLOCK_ENGINE_BUILD).
 *
 * Boot order (L4: alarm authority boots from cache, engine never
 * blocks it):
 *   1. NVS + row cache restore (plaintext alarm cache in NVS)
 *   2. pps_time (MCPWM capture + second pump)
 *   3. sensor HAL (real drivers or CONFIG_CLOCK_SENSOR_SIM sim layer)
 *   4. display + LVGL + clock face
 *   5. alarm engine (fires from local cache)
 *   6. bus client (talks to the C61 over UART; harmless if absent)
 *   7. UI tick task (1 Hz clock face refresh via clock_time_wait_second)
 *   8. statusbar pump (SSD1306)
 *
 * SPDX-License-Identifier: GPL-3.0
 */

#include <stdio.h>
#include <string.h>

#include <esp_log.h>
#include <esp_err.h>
#include <esp_check.h>
#include <nvs_flash.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>

#include "clock_app.h"
#include "alarm_engine.h"
#include "power_modes.h"
#include "sensor_hal.h"
#include "sensor_history.h"
#include "pps_time.h"
#include "ui_clock_face.h"
#include "ui_settings.h"
#include "ui_calendar.h"
#include "ui_history.h"
#include "status_display.h"
#include "bus_client.h"
#include "ota_update.h"
#include "audio_alarm.h"
#include "display.h"
#include "wake_word.h"
#include "inmp441.h"
#include "app_main.h"
#if !CONFIG_CLOCK_SENSOR_SIM
#include "sensors_hw.h"
#endif

static const char *TAG = "clock";

/* wave-10 P2-5: set by boot() when the audio/LED HALs came up, so the
 * degraded path never double-inits them (a second i2s_new_channel /
 * RMT install would fail — and log noise hides the real cause). */
static bool s_ws2812_up, s_audio_up;

/* One-shot init of every subsystem; returns fatal errors honestly so
 * the UI can display a degraded-mode banner rather than reboot-loop. */
static esp_err_t boot(void)
{
    /* NVS first: clock_app_init restores settings + row cache from NVS. */
    esp_err_t err = nvs_flash_init();
    if (err == ESP_ERR_NVS_NO_FREE_PAGES || err == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        ESP_RETURN_ON_ERROR(nvs_flash_erase(), TAG, "nvs erase");
        err = nvs_flash_init();
    }
    ESP_RETURN_ON_ERROR(err, TAG, "nvs");

    ESP_RETURN_ON_ERROR(clock_app_init(), TAG, "app object");

    /* Restore the plaintext alarm cache from NVS BEFORE the alarm
     * engine starts (§18.3: the engine reads a local plaintext cache;
     * it must survive reboot with the engine dead). */
    extern esp_err_t clock_row_cache_restore_nvs(void);
    clock_row_cache_restore_nvs();

    ESP_RETURN_ON_ERROR(pps_time_init(), TAG, "pps time");

    /* Sensor history store (graph UI data): TF card on P4. Degrades to
     * the in-RAM window with one LOGW if the card is absent — never
     * blocks boot (the module logs its own errors). Must run before the
     * sensor task. */
    sensor_history_storage_init();

#if CONFIG_CLOCK_SENSOR_SIM
    ESP_LOGW(TAG, "*** SENSOR SIMULATION ACTIVE (CONFIG_CLOCK_SENSOR_SIM) ***");
#else
    sensors_hw_init();
    /* INMP441 mic (wake words): own init so a missing mic never
     * blocks boot — the engine then reports not-connected. */
    inmp441_init();
    inmp441_start_drain();   /* S40: 16kHz stream needs a drain task, not a 1Hz poll */
#endif
    ESP_RETURN_ON_ERROR(wake_word_start(), TAG, "wake word");
    ESP_RETURN_ON_ERROR(display_init(), TAG, "display");
    /* User brightness (settings restored by clock_app_init above): the
     * panel init leaves the backlight at full; apply the saved percent
     * now. The power paths re-apply it on every screen on/off. */
    display_backlight_user();
    /* ui_clock_face_init() rebuilds the face screen (lv_obj_del /
     * lv_obj_create / lv_scr_load in build_face()) while the LVGL pump
     * is ALREADY running (esp_lvgl_port's task on P4 hw, the manual
     * lv_pump_task on sim) — so it must run under the display lock
     * like every other UI mutation from app context. */
    display_lock();
    ui_clock_face_init();
    display_unlock();
    /* calendar/settings build their own (hidden) screens — shown later
     * by ui_calendar_show()/ui_settings_show() from the view switcher.
     * They run while the pump is already live (lv_obj_create), so they
     * take the display lock exactly like ui_clock_face_init above. */
    display_lock();
    ui_settings_init();
    ui_calendar_init();
    ui_history_init();
    display_unlock();

    ESP_RETURN_ON_ERROR(sensor_hal_ws2812_init(), TAG, "ws2812");
    s_ws2812_up = true;
    ESP_RETURN_ON_ERROR(sensor_hal_audio_init(), TAG, "audio");
    s_audio_up = true;
    ESP_RETURN_ON_ERROR(sensor_hal_ssd1306_init(), TAG, "ssd1306");

    ESP_RETURN_ON_ERROR(alarm_engine_start(), TAG, "alarm engine");
    ESP_RETURN_ON_ERROR(audio_alarm_start(), TAG, "audio alarm");
    ESP_RETURN_ON_ERROR(bus_client_start(), TAG, "bus client");

    if (xTaskCreate(sensor_task, "sensors", 4096, NULL, 5, NULL) != pdPASS) {
        return ESP_ERR_NO_MEM;
    }
    if (xTaskCreate(gps_task_entry, "gps", 4096, NULL, 5, NULL) != pdPASS) {
        return ESP_ERR_NO_MEM;
    }
    if (xTaskCreate(ui_tick_task, "uitick", 6144, NULL, 7, NULL) != pdPASS) {
        return ESP_ERR_NO_MEM;
    }
    if (xTaskCreate(statusbar_task, "statusbar", 3072, NULL, 4, NULL) != pdPASS) {
        return ESP_ERR_NO_MEM;
    }
    return ESP_OK;
}

void app_main(void)
{
    esp_err_t err = boot();
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "boot failed: %s — running degraded (alarm priority)",
                 esp_err_to_name(err));
        /* Degraded path (wave-10 P2-5): the alarm authority still runs
         * (L4), and alarms must stay AUDIBLE + LED-visible even when
         * boot degraded — the whole point of L4 is that alarms do not
         * depend on whichever subsystem failed. audio_alarm_start() is
         * idempotent (no second executor task); the ws2812/audio HAL
         * inits are attempted only if boot() never got to them, and a
         * genuine I2S/RMT failure logs and continues (a display-only
         * degrade must not mute alarms).
         *
         * LIMITATION, stated honestly: the clock face, the alarm
         * BANNER and the SSD1306 statusbar are whatever boot() managed
         * to bring up — if the degraded cause was the display, the
         * alarm is sound+LED ONLY (no visual indication on the panel).
         * The sensor task also stays down in this path, so power-mode
         * automation and presence proofs do not run; alarms ring from
         * the row cache exactly as L4 promises. */
        static bool tried_ws2812, tried_audio;
        if (!s_ws2812_up && !tried_ws2812) {
            tried_ws2812 = true;
            esp_err_t e = sensor_hal_ws2812_init();
            if (e == ESP_OK) {
                s_ws2812_up = true;
            } else {
                ESP_LOGE(TAG, "degraded: ws2812 init failed (%s) — LED "
                         "alarm unavailable", esp_err_to_name(e));
            }
        }
        if (!s_audio_up && !tried_audio) {
            tried_audio = true;
            esp_err_t e = sensor_hal_audio_init();
            if (e == ESP_OK) {
                s_audio_up = true;
            } else {
                ESP_LOGE(TAG, "degraded: audio init failed (%s) — alarms "
                         "are SILENT (display-only)", esp_err_to_name(e));
            }
        }
        alarm_engine_start();          /* idempotent */
        audio_alarm_start();           /* idempotent (no double task) */
        if (xTaskCreate(ui_tick_task, "uitick", 6144, NULL, 7, NULL) != pdPASS) {
            ESP_LOGE(TAG, "degraded: no UI task");
        }
    }
#if CONFIG_CLOCK_SENSOR_SIM
    /* Sim: always valid — no real-flash rollback risk on a tester. */
    ota_update_boot_ok();
    ESP_LOGI(TAG, "SH-clock up (sim=1)");
#else
    /* HW: valid once display + bus are up (successful boot). A degraded
     * boot stays ESP_OTA_IMG_PENDING_VERIFY and rolls back on the next
     * reboot (CONFIG_BOOTLOADER_APP_ROLLBACK_ENABLE). */
    if (err == ESP_OK) {
        ota_update_boot_ok();
    }
    ESP_LOGI(TAG, "SH-clock up (sim=0)");
#endif
}

/* ---- periodic tasks --------------------------------------------------- */

void sensor_task(void *arg)
{
    while (1) {
        sensor_hal_poll_all();
        /* Relay the LD2450 verdict to the alarm engine: during ALARM it
         * is the primary presence sensor (the LD6003 is powered down);
         * "nobody in the room for N seconds" ends a ringing alarm.
         * Honest feed: only a POWERED, CONNECTED radar yields a verdict
         * — the night modes cut the LD2450, and no-data is NOT "nobody
         * in the room" (else a night alarm reads hours of powered-off
         * silence as absence and silences itself in its first tick). */
        clock_sensors_t sn;
        clock_sensors_load(&sn);
        /* History store: decimate the 1 Hz snapshot to one minute
         * sample per sensor kind (RAM ring + CSV) for the graph UI. */
        sensor_history_push(&sn);
        if (power_modes_ld2450_powered() && sn.ld2450_connected) {
            alarm_engine_set_presence(sn.ld2450_present);
        } else {
            alarm_engine_presence_unknown();
        }
        power_modes_tick();
        /* Wake words: drain the mic into the template matcher (a poll
         * miss costs nothing; the sim path serves injected words). */
        {
            static int16_t mic[INMP441_CHUNK];
            int n = inmp441_read(mic, INMP441_CHUNK);
            if (n > 0) {
                wake_word_feed(mic, n);
            }
        }
        vTaskDelay(pdMS_TO_TICKS(1000));
    }
}

void gps_task_entry(void *arg)
{
    sensor_hal_gps_task(arg);
}

/* UI tick: 1 Hz, aligned to the PPS-disciplined second so the clock
 * face lands on the real second (with the draw-ahead lead). */
void ui_tick_task(void *arg)
{
    while (1) {
        clock_time_wait_second();
        display_lock();
        ui_clock_face_tick();
        display_unlock();
    }
}

void statusbar_task(void *arg)
{
    /* NIGHT_SLEEP spec: the SSD1306 must be OFF while sleeping. The
     * init sequence ran once at boot, so leaving sleep only needs the
     * 0xAF display-on bit back. Track the transition (was_sleep) so
     * the mode is polled every 500 ms but the I2C bus is touched only
     * when the mode actually changes. */
    static bool was_sleep;

    while (1) {
        if (power_modes_get() == CLOCK_MODE_NIGHT_SLEEP) {
            if (!was_sleep) {
                sensor_hal_ssd1306_off();   /* 0xAE: display off */
                was_sleep = true;
            }
            /* Keep the 500 ms delay (no render) so the statusbar
             * resumes the moment the mode leaves NIGHT_SLEEP. */
            vTaskDelay(pdMS_TO_TICKS(500));
            continue;
        }
        if (was_sleep) {
            sensor_hal_ssd1306_on();        /* 0xAF: display back on */
            was_sleep = false;
        }
        clock_status_t st;
        clock_sensors_t sn;
        clock_app_t *app = clock_app();
        st = app->status;
        st.c61_up = bus_client_engine_alive();
        st.next_alarm_ts = alarm_engine_next_ts();
        clock_sensors_load(&sn);
        status_display_render(&st, &sn);
        sensor_hal_ssd1306_statusbar(&st, &sn);
        vTaskDelay(pdMS_TO_TICKS(500));
    }
}
