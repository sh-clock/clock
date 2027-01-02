/*
 * audio_hw.c — MAX98357A I2S amplifier (pins IO4/5/6, AMP_SD IO9) with
 * the volume ramp the alarm needs: 5% -> the user-settable target
 * percent (clock_settings_t.alarm_volume_max) over the user-settable
 * ramp seconds (alarm_ramp_seconds). A generated sine is scaled by the
 * ramp; the shutdown pin gates the final output.
 *
 * SPDX-License-Identifier: GPL-3.0
 */

#include <string.h>
#include <math.h>
#include <esp_log.h>
#include <driver/i2s_std.h>
#include <esp_check.h>
#include <esp_timer.h>
#include <driver/gpio.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>

#include "clock_model.h"
#include "sensor_hal.h"

static void ramp_task_decl(void *arg);

static const char *TAG = "audio";

/* User spec: "Alarm starts at full brightness leds + 5% volume. it ramps
 * up over a user settlable period of time" — the ramp begins audibly
 * at 5%, never silent. */
#define AUDIO_RAMP_START_PCT 5

static i2s_chan_handle_t s_tx;
static volatile bool s_ramping;
static volatile int s_target_pct;
/* Ramp start as the LOW 32 bits of esp_timer micros (wave-10 P3): the
 * old int64 stamp is TWO 32-bit stores on this 32-bit core, and the
 * ramp task's read could tear mid-write (a ramp just started with a
 * half-updated start time computes a garbage elapsed). A u32 stamp is
 * a single atomic word store; the u32 subtraction below wraps cleanly
 * for any ramp under ~71 min (the ramp cap is 3600 s). */
static volatile uint32_t s_ramp_start_us;
static volatile int s_ramp_seconds;

esp_err_t sensor_hal_audio_init(void)
{
    i2s_chan_config_t ch = I2S_CHANNEL_DEFAULT_CONFIG(I2S_NUM_0, I2S_ROLE_MASTER);
    ESP_RETURN_ON_ERROR(i2s_new_channel(&ch, &s_tx, NULL), TAG, "chan");

    i2s_std_config_t std = {
        .clk_cfg = I2S_STD_CLK_DEFAULT_CONFIG(16000),
        .slot_cfg = I2S_STD_PHILIPS_SLOT_DEFAULT_CONFIG(I2S_DATA_BIT_WIDTH_16BIT,
                                                         I2S_SLOT_MODE_MONO),
        .gpio_cfg = {
            .mclk = I2S_GPIO_UNUSED,
            .bclk = SENSOR_HAL_I2S_BCLK,
            .ws   = SENSOR_HAL_I2S_LRC,
            .dout = SENSOR_HAL_I2S_DIN,
            .din  = I2S_GPIO_UNUSED,
            .invert_flags = { .mclk_inv = false, .bclk_inv = false, .ws_inv = false },
        },
    };
    ESP_RETURN_ON_ERROR(i2s_channel_init_std_mode(s_tx, &std), TAG, "std");
    /* CRITICAL: without enable(), i2s_channel_write blocks forever
     * (semaphore only given on enable — i2s_common.c). Alarm mute fix. */
    ESP_RETURN_ON_ERROR(i2s_channel_enable(s_tx), TAG, "enable");

    gpio_config_t io = {
        .pin_bit_mask = 1ULL << SENSOR_HAL_AMP_SD,
        .mode = GPIO_MODE_OUTPUT,
    };
    gpio_config(&io);
    /* MAX98357A SD_MODE: LOW = shutdown, HIGH = active (datasheet
     * Table 5; Adafruit breakout R1 pulls SD to Vin). Keep LOW (amp
     * off) at boot so the speaker is not live until an alarm ramps. */
    gpio_set_level(SENSOR_HAL_AMP_SD, 0);
    /* The ramp task synthesizes the alarm tone; it must run for any
     * sound to be produced (audit: it was never started). */
    if (xTaskCreate(ramp_task_decl, "ramp", 4096, NULL, 8, NULL) != pdPASS) {
        return ESP_ERR_NO_MEM;
    }
    return ESP_OK;
}

void sensor_hal_alarm_ramp_start(int target_pct, int ramp_seconds)
{
    if (target_pct > 100) {
        target_pct = 100;
    }
    if (target_pct < 0) {
        target_pct = 0;
    }
    if (ramp_seconds < 0) {
        ramp_seconds = 0;
    }
    s_ramp_start_us = (uint32_t)esp_timer_get_time();
    s_target_pct = target_pct;
    s_ramp_seconds = ramp_seconds;
    s_ramping = true;
    gpio_set_level(SENSOR_HAL_AMP_SD, 1);   // HIGH = amp active (Left)
}

void sensor_hal_alarm_ramp_stop(void)
{
    s_ramping = false;
    gpio_set_level(SENSOR_HAL_AMP_SD, 0);   // LOW = shutdown
}

static void ramp_task_decl(void *arg)
{
    static int16_t samples[256];
    while (1) {
        if (!s_ramping) {
            vTaskDelay(pdMS_TO_TICKS(100));
            continue;
        }
        /* u32 wrap-safe delta (see s_ramp_start_us): exact for ramps
         * shorter than 2^32 us (~71 min); the ramp cap is 3600 s. */
        uint32_t el = (uint32_t)esp_timer_get_time() - s_ramp_start_us;
        int pct;
        if (s_ramp_seconds > 0 && s_target_pct > AUDIO_RAMP_START_PCT) {
            /* 5% -> target over ramp_seconds: pct = START + (target -
             * START) * elapsed/ramp. Never below START while ramping,
             * never above target. A target <= START or a zero ramp
             * jumps straight to the target. */
            pct = AUDIO_RAMP_START_PCT +
                  (int)((int64_t)(s_target_pct - AUDIO_RAMP_START_PCT) *
                        (int64_t)el / ((int64_t)s_ramp_seconds * 1000000LL));
            if (pct < AUDIO_RAMP_START_PCT) {
                pct = AUDIO_RAMP_START_PCT;
            }
            if (pct > s_target_pct) {
                pct = s_target_pct;
            }
        } else {
            pct = s_target_pct;
        }
        /* amplitude scale: 0..100% * 0.9 headroom */
        float amp = 0.9f * pct / 100.0f;
        for (size_t i = 0; i < 256; i++) {
            samples[i] = (int16_t)(amp * 20000.0f *
                                   sinf(2.0f * (float)M_PI * 880.0f *
                                        (float)i / 16000.0f));
        }
        size_t w;
        i2s_channel_write(s_tx, samples, sizeof(samples), &w, portMAX_DELAY);
    }
}


