/*
 * sim_hw.c — homemade hardware emulators behind CONFIG_CLOCK_SENSOR_SIM.
 *
 * Emulation targets (built from vendor datasheet behaviour):
 *   - ST7701S 4.3" DSI panel: RGB888 framebuffer 480x800. The real
 *     panel's init sequence (DSI long/short packets) affects only
 *     physical timing, not app logic; we emulate the pixel interface.
 *   - WS2812B: GRB888 800kHz timing only matters on real wire; we keep
 *     the GRB byte order semantics from the datasheet.
 *   - MAX98357A: 3W/4ohm — we record the volume envelope the ramp
 *     produces so tests can assert ramp shape (5% -> target over
 *     N seconds, no steps above the cap).
 *   - SSD1306: GDDRAM 128x64, 8 pages x 128 columns, bit0 = top row of
 *     the page byte per the datasheet's vertical byte layout.
 *
 * SPDX-License-Identifier: GPL-3.0
 */

#include <string.h>
#include <stdlib.h>
#include <stdio.h>
#include <esp_log.h>
#include <esp_heap_caps.h>
#include <esp_timer.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>

#include "sim_hw.h"
#include "status_display.h"
#include "pps_time.h"

static const char *TAG = "simhw";

/* ---------------- main screen ---------------------------------------- */

static uint8_t *s_fb;   /* 480*800*3 = 1.15MB: allocated at init (SPIRAM) */
static bool s_screen_on = true;

uint8_t *sim_hw_screen_fb(void)
{
    if (!s_fb) {
        s_fb = heap_caps_calloc(1, SIM_HW_SCREEN_W * SIM_HW_SCREEN_H * 3,
                                MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
        if (!s_fb) {
            s_fb = heap_caps_calloc(1, SIM_HW_SCREEN_W * SIM_HW_SCREEN_H * 3,
                                    MALLOC_CAP_8BIT);
        }
    }
    return s_fb;
}

void sim_hw_screen_power(bool on)
{
    if (!on && s_screen_on) {
        if (s_fb) { memset(s_fb, 0, (size_t)SIM_HW_SCREEN_W * SIM_HW_SCREEN_H * 3); }   // dark = black, per NIGHT modes
    }
    s_screen_on = on;
}

void sim_hw_screen_blit(const uint8_t *rgb, uint16_t x, uint16_t y,
                        uint16_t w, uint16_t h)
{
    if (!s_screen_on || !s_fb) {
        return;   /* framebuffer not allocated: drop, never crash */
    }
    for (uint16_t row = 0; row < h; row++) {
        if (y + row >= SIM_HW_SCREEN_H) {
            break;
        }
        size_t dst = ((size_t)(y + row) * SIM_HW_SCREEN_W + x) * 3;
        size_t src = ((size_t)row * w) * 3;
        size_t bytes = (size_t)w * 3;
        if (x + w > SIM_HW_SCREEN_W) {
            bytes = (SIM_HW_SCREEN_W - x) * 3;
        }
        memcpy(s_fb + dst, rgb + src, bytes);
    }
}

void sim_hw_screen_snapshot(const char *path)
{
    if (!s_fb) {
        return;
    }
    FILE *f = fopen(path, "wb");
    if (!f) {
        ESP_LOGE(TAG, "snapshot open failed");
        return;
    }
    fprintf(f, "P6\n%d %d\n255\n", SIM_HW_SCREEN_W, SIM_HW_SCREEN_H);
    fwrite(s_fb, 1, (size_t)SIM_HW_SCREEN_W * SIM_HW_SCREEN_H * 3, f);
    fclose(f);
}

/* ---------------- WS2812B --------------------------------------------- */

static uint8_t s_ws[SIM_HW_WS2812_N][3];    // GRB order per datasheet
static bool s_ws_flash;

esp_err_t sim_hw_ws2812_init(void)
{
    memset(s_ws, 0, sizeof(s_ws));
    return ESP_OK;
}

void sim_hw_ws2812_flash(bool on)
{
    s_ws_flash = on;
    for (int i = 0; i < SIM_HW_WS2812_N; i++) {
        if (on) {
            /* full brightness WHITE: GRB all 0xFF */
            s_ws[i][0] = 0xFF; s_ws[i][1] = 0xFF; s_ws[i][2] = 0xFF;
        } else {
            s_ws[i][0] = 0x00; s_ws[i][1] = 0x00; s_ws[i][2] = 0x00;
        }
    }
}

void sim_hw_ws2812_power(bool on)
{
    if (!on) {
        memset(s_ws, 0, sizeof(s_ws));
    }
}

const uint8_t (*sim_hw_ws2812_pixels(void))[3]
{
    return s_ws;
}

/* ---------------- audio envelope -------------------------------------- */

static int s_audio_vol;           // percent 0..100
static int s_audio_target;        // percent
static int64_t s_ramp_start_us;
static int s_ramp_seconds;
static bool s_audio_running;
static int s_env[64];             // sampled volume for the audit
static int s_env_len;

/* User spec: "Alarm starts at full brightness leds + 5% volume. it ramps
 * up over a user settlable period of time" — same curve as audio_hw.c
 * so envelope tests assert the real behaviour. */
#define SIM_HW_AUDIO_RAMP_START_PCT 5

esp_err_t sim_hw_audio_init(void)
{
    s_audio_vol = 0;
    return ESP_OK;
}

void sim_hw_audio_ramp_start(int target_pct, int ramp_seconds)
{
    if (target_pct > 100) {
        target_pct = 100;   // hard cap
    }
    if (target_pct < 0) {
        target_pct = 0;
    }
    if (ramp_seconds < 0) {
        ramp_seconds = 0;
    }
    s_audio_target = target_pct;
    s_ramp_seconds = ramp_seconds;
    s_ramp_start_us = esp_timer_get_time();
    s_audio_running = true;
    s_env_len = 0;
}

void sim_hw_audio_ramp_stop(void)
{
    s_audio_running = false;
    s_audio_vol = 0;
}

int sim_hw_audio_volume(void)
{
    if (!s_audio_running) {
        return 0;
    }
    int64_t el = esp_timer_get_time() - s_ramp_start_us;
    int pct;
    if (s_ramp_seconds > 0 && s_audio_target > SIM_HW_AUDIO_RAMP_START_PCT) {
        /* 5% -> target: pct = 5 + (target-5)*elapsed/ramp, clamped
         * [5, target] — floor of 5 while running, never above target. */
        pct = SIM_HW_AUDIO_RAMP_START_PCT +
              (int)((int64_t)(s_audio_target - SIM_HW_AUDIO_RAMP_START_PCT) * el /
                    ((int64_t)s_ramp_seconds * 1000000LL));
        if (pct < SIM_HW_AUDIO_RAMP_START_PCT) {
            pct = SIM_HW_AUDIO_RAMP_START_PCT;
        }
        if (pct > s_audio_target) {
            pct = s_audio_target;
        }
    } else {
        /* Zero ramp or target <= start: straight to the target. */
        pct = s_audio_target;
    }
    s_audio_vol = pct;
    if (s_env_len < 64) {
        s_env[s_env_len++] = pct;
    }
    return s_audio_vol;
}

const int *sim_hw_audio_envelope(int *len)
{
    *len = s_env_len;
    return s_env;
}

/* ---------------- SSD1306 statusbar ----------------------------------- */
/* 128x64, 8 pages of 128 bytes. Text via the app's 8x16 font: each
 * glyph is 8 wide x 16 tall => spans 2 pages. We render with the same
 * 5x7-ish ASCII subset used by the real driver. */

static uint8_t s_gddram[128 * 8];
static bool s_ssd1306_on;

esp_err_t sim_hw_ssd1306_init(void)
{
    memset(s_gddram, 0, sizeof(s_gddram));
    s_ssd1306_on = true;
    status_display_target_gddram_set(s_gddram);
    return ESP_OK;
}

void sim_hw_ssd1306_statusbar(const clock_status_t *st, const clock_sensors_t *sn)
{
    (void)st; (void)sn;
    /* rendering is done by status_display.c through the font; the sim
     * just owns GDDRAM. */
}

const uint8_t *sim_hw_ssd1306_gddram(void)
{
    return s_gddram;
}

void sim_hw_ssd1306_snapshot(const char *path)
{
    FILE *f = fopen(path, "wb");
    if (!f) {
        return;
    }
    fprintf(f, "P5\n128 64\n255\n");
    for (int p = 0; p < 8; p++) {
        for (int x = 0; x < 128; x++) {
            uint8_t col = s_gddram[p * 128 + x];
            for (int bit = 0; bit < 8; bit++) {
                fputc(((col >> bit) & 1) ? 255 : 0, f);
            }
        }
    }
    fclose(f);
}

/* ---------------- PPS simulation ---------------------------------------- */

void pps_sim_edge(void)
{
    /* The second_pump task in pps_time.c owns epoch advancement; the
     * sim edge only marks "a PPS arrived" (count + seen flags), exactly
     * like the MCPWM ISR would on real hardware. */
    extern void pps_sim_mark_edge(void);
    pps_sim_mark_edge();
}

/* ---------------- GT911 touch simulation ------------------------------ */
/* Headless touch source: lines of "x y state" (LOGICAL landscape
 * coords, state 1=press / 0=release) from a file, re-opened on each
 * pass so the harness can rewrite it between passes. Samples are fed
 * into gt911_inject_sample() — the same indev pipeline as real hw. */

#include "gt911.h"

#ifndef SIM_HW_TOUCH_EVENTS_PATH
#define SIM_HW_TOUCH_EVENTS_PATH "/tmp/touch_events"
#endif

static void sim_hw_touch_task(void *arg)
{
    (void)arg;
    char path[128];
    snprintf(path, sizeof(path), "%s", SIM_HW_TOUCH_EVENTS_PATH);
    while (1) {
        FILE *f = fopen(path, "r");
        if (f) {
            char line[96];
            while (fgets(line, sizeof(line), f)) {
                int x, y, st;
                if (line[0] == '#' || line[0] == '\n' ||
                        sscanf(line, "%d %d %d", &x, &y, &st) != 3) {
                    continue;
                }
                /* A press line is held ~150 ms then auto-released so a
                 * harness "tap" is a complete press/release cycle and
                 * a swipe is a series of press lines. */
                gt911_sample_t s = { 0 };
                s.x = x;
                s.y = y;
                s.pressed = st != 0;
                s.points = st ? 1 : 0;
                gt911_inject_sample(&s);
                if (st) {
                    vTaskDelay(pdMS_TO_TICKS(150));
                    gt911_sample_t rel = { 0 };
                    rel.pressed = false;
                    rel.points = 0;
                    gt911_inject_sample(&rel);
                }
            }
            fclose(f);
        }
        vTaskDelay(pdMS_TO_TICKS(200));
    }
}

void sim_hw_touch_post(int32_t logical_x, int32_t logical_y, bool pressed)
{
    gt911_sample_t s = { 0 };
    s.x = logical_x;
    s.y = logical_y;
    s.pressed = pressed;
    s.points = pressed ? 1 : 0;
    gt911_inject_sample(&s);
}

esp_err_t sim_hw_touch_init(void)
{
    if (xTaskCreate(sim_hw_touch_task, "simtouch", 4096, NULL, 5, NULL)
            != pdPASS) {
        return ESP_ERR_NO_MEM;
    }
    ESP_LOGI(TAG, "sim touch source up (%s)", SIM_HW_TOUCH_EVENTS_PATH);
    return ESP_OK;
}



/* Register our GDDRAM as the status display target (called from
 * sim_hw_ssd1306_init). */
void sim_hw_ssd1306_set_target(void)
{
    status_display_target_gddram_set(s_gddram);
}
