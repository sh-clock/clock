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

/* Framebuffer for the main DSI screen: RGB888 (ST7701S panel).
 * The real panel is 480x800 (P4 sim + host visual tests); the S3
 * tester has no PSRAM so it uses a smaller canvas there. */
#ifdef CONFIG_CLOCK_SIM_SCREEN_SMALL
/* 160x240x3 = 115KB: fits S3 internal heap (~250KB after LVGL+app) */
#define SIM_HW_SCREEN_W 160
#define SIM_HW_SCREEN_H 240
#else
#define SIM_HW_SCREEN_W 480
#define SIM_HW_SCREEN_H 800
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

#ifdef __cplusplus
}
#endif
