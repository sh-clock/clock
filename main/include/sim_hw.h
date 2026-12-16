#pragma once
/*
 * sim_hw.h — homemade hardware emulators (screen framebuffer, WS2812,
 * audio envelope, SSD1306 statusbar) used when CONFIG_CLOCK_SENSOR_SIM=y.
 *
 * These are the "EMULATE ALL HARDWARE COMPONENTS using a HOMEMADE
 * EMULATOR built VIA reputable DOCUMENTATION" required by the
 * commandments: ST7701S/DSI panel behaviour is emulated at the RGB888
 * framebuffer level (init sequence effects are not needed for logic
 * testing), SSD1306 at the GDDRAM/page level per the Solmon OLED
 * datasheet layout, WS2812 as GRB888 pixel strip, MAX98357A as a volume
 * envelope recorder. QEMU exposes the framebuffer over VNC/PPM dumps
 * for pixel peeping.
 *
 * SPDX-License-Identifier: GPL-3.0
 */

#include "clock_model.h"
#include <esp_err.h>
#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Logical (app) canvas for the main screen: LANDSCAPE 800x480 — the clock
 * is mounted horizontally (user directive). The physical ST7701S panel is
 * 480x800 portrait-native (Waveshare 4.3-DSI-TOUCH-A spec); the real-hw P4
 * DSI path keeps the native scan and LVGL renders rotated 90deg (see
 * display_p4.inc). The sim panel here IS the logical canvas, so
 * screenshots/QEMU visual checks show exactly what the user sees. */
#ifdef CONFIG_CLOCK_SIM_SCREEN_SMALL
/* 240x160x3 = 115KB: fits S3 internal heap (~250KB after LVGL+app) */
#define SIM_HW_SCREEN_W 240
#define SIM_HW_SCREEN_H 160
#else
#define SIM_HW_SCREEN_W 800
#define SIM_HW_SCREEN_H 480
#endif

uint8_t *sim_hw_screen_fb(void);          // RGB888, W*H*3 bytes
void sim_hw_screen_power(bool on);
void sim_hw_screen_blit(const uint8_t *rgb, uint16_t x, uint16_t y,
                        uint16_t w, uint16_t h);
void sim_hw_screen_snapshot(const char *path);   // write PPM (host tests)

/* WS2812B strip: 10 LEDs. */
#define SIM_HW_WS2812_N 10
esp_err_t sim_hw_ws2812_init(void);
void sim_hw_ws2812_flash(bool on);
void sim_hw_ws2812_power(bool on);
const uint8_t (*sim_hw_ws2812_pixels(void))[3];   // [N][3] GRB

/* MAX98357A + speaker: volume envelope trace for the ramp audit. */
esp_err_t sim_hw_audio_init(void);
void sim_hw_audio_ramp_start(int target_pct, int ramp_seconds);
void sim_hw_audio_ramp_stop(void);
int  sim_hw_audio_volume(void);            // current percent
const int *sim_hw_audio_envelope(int *len); // sampled ramp for tests

/* SSD1306 statusbar: 128x64 GDDRAM emulated per datasheet (pages,
 * column addressing) — text rendered by the app's 8x16 font. */
esp_err_t sim_hw_ssd1306_init(void);
void sim_hw_ssd1306_statusbar(const clock_status_t *st, const clock_sensors_t *sn);
const uint8_t *sim_hw_ssd1306_gddram(void);  // 128*64/8 = 1024 bytes
void sim_hw_ssd1306_snapshot(const char *path);

/* PPS simulation edge (drives pps_time in sim builds). */
void pps_sim_edge(void);

/* GT911 touch simulation (QEMU/harness): a task reads touch events
 * from a file (default /tmp/touch_events) — one event per line:
 *   "<x> <y> <0|1>"  (x,y LOGICAL landscape coords, 1=pressed)
 * Lines are consumed as single touches: a "press" line injects a
 * PRESSED sample that is auto-RELEASED after ~150 ms, so a swipe is a
 * quick series of press lines. Blank/comment (#) lines are skipped.
 * sim_hw_touch_init() starts the task; the file is re-opened on every
 * pass so a harness can (re)write it between passes. The events feed
 * gt911_inject_sample() so the SIM uses the exact same indev pipeline
 * as real hardware (the indev read callback is shared).
 * Programmable hook: sim_hw_touch_post(x, y, pressed) injects directly
 * (for tests compiled into the harness). */
esp_err_t sim_hw_touch_init(void);
void sim_hw_touch_post(int32_t logical_x, int32_t logical_y, bool pressed);

#ifdef __cplusplus
}
#endif
