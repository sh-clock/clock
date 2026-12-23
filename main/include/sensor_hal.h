#pragma once
/*
 * sensor_hal.h — the single hardware abstraction seam.
 *
 * EVERY sensor/peripheral driver is accessed through this header. With
 * CONFIG_CLOCK_SENSOR_SIM=y the sim implementations are linked in
 * (sensors_sim.c) and no hardware peripheral is touched. The one flag
 * controls the whole build (user requirement).
 *
 * SPDX-License-Identifier: GPL-3.0
 */

#include "sdkconfig.h"
#include "clock_model.h"
#include <esp_err.h>

#ifdef __cplusplus
extern "C" {
#endif

/* ---- pin map (user's table, verbatim) ------------------------------------ */
#define SENSOR_HAL_I2C_SDA   16
#define SENSOR_HAL_I2C_SCL   17
#define SENSOR_HAL_I2C_FREQ  100000   // 100 kHz (SCD30 max)
#define SENSOR_HAL_UART1_RX  32        // LD2450 @256000
#define SENSOR_HAL_UART1_TX  33
#define SENSOR_HAL_UART1_BAUD 256000
#define SENSOR_HAL_UART3_RX  18        // LD6003 @115200
#define SENSOR_HAL_UART3_TX  19
#define SENSOR_HAL_UART3_BAUD 115200
#define SENSOR_HAL_UART2_RX  45        // GPS NMEA
#define SENSOR_HAL_UART2_TX  46
#define SENSOR_HAL_UART2_BAUD 9600
#define SENSOR_HAL_PPS_GPIO  20        // 1PPS -> MCPWM capture
#define SENSOR_HAL_RADAR_EN  21        // LD2450 MOSFET
#define SENSOR_HAL_LD6003_EN 7         // TPS62827 EN
#define SENSOR_HAL_VEML7700_INT 8
#define SENSOR_HAL_AMP_SD     9
#if CONFIG_IDF_TARGET_ESP32S3
/* S3 tester: GPIO10 is the ILI9488 SPI CS (CLOCK_S3_LCD_CS default),
 * so the WS2812 data line moves to a free pin there (provisional —
 * match the tester's actual wiring). */
#define SENSOR_HAL_WS2812_DIN 48
#else
#define SENSOR_HAL_WS2812_DIN 10        /* P4 pin map: IO10 WS_DIN */
#endif
#define SENSOR_HAL_I2S_BCLK   4
#define SENSOR_HAL_I2S_LRC    5
#define SENSOR_HAL_I2S_DIN    6
#define SENSOR_HAL_BACKLIGHT_PIN 26   // WT99 P4 DSI backlight PWM

/* Hard alarm toggle switch (owner feature, session 34): physical SPST
 * to GND with the internal pull-up, active LOW = ON (closed). ONE alarm
 * is linked to it via the per-alarm ALARM_OPT_HARDSW record flag; while
 * the switch reads ON the engine re-fires that alarm every
 * clock_settings_t.hardsw_period_min minutes (in ADDITION to its normal
 * hh:mm schedule). Pin choice, from the wiring docs:
 *  - P4 (p4_v17): IO1 — a clean chip-level spare in the LP-GPIO domain
 *    (VDD_LP, GPIO0-15 class; doc LP note: IO0/IO1 sit on the camera
 *    FPC connector, not the J3/J4 headers). Firmware never touches it.
 *  - S3 tester (s3_v9): IO38 — the doc row reads "input OK, LED idles
 *    dark" (the exact input+pull-up active-LOW idiom). IO19 (the doc's
 *    "last clean spare") is CLAIMED by the s3hw firmware (UART3 TX on
 *    18/19 via ld6003_init + USB-Serial-JTAG secondary console,
 *    sdkconfig.s3hw USJ lines), and IO5 is I2S LRC (the alarm audio
 *    path) — both unusable for a switch input on that profile. */
#if CONFIG_IDF_TARGET_ESP32S3
#define SENSOR_HAL_ALARM_SW   38        /* S3 tester: IO38 */
#else
#define SENSOR_HAL_ALARM_SW    1        /* P4: IO1 (LP-GPIO domain) */
#endif

/* ---- sensor drivers (hw or sim, one flag decides) ------------------------ */

/* Polls every sensor present in the current power mode; updates the
 * app snapshot. Called from the sensor task at ~1 Hz. */
void sensor_hal_poll_all(void);

/* Power gating: the power-mode engine calls these when transitioning. */
void sensor_hal_ld2450_power(bool on);    // RADAR_EN MOSFET
void sensor_hal_ld6003_power(bool on);    // EN pin on TPS62827
void sensor_hal_screen_power(bool on);
void sensor_hal_ws2812_power(bool on);   // run LEDs from the alarm task

/* Hard alarm switch (session 34): true while the SPST toggle is closed
 * to GND (level 0, internal pull-up). Linked alarm re-fires on that
 * edge — see alarm_engine.c hardsw_tick(). */
bool sensor_hal_alarm_switch_on(void);

/* GPS NMEA pump: parses $GxRMC/$GxGGA, sets the epoch (pps_time), and
 * updates gps fields in the snapshot. Called from its own task. */
void sensor_hal_gps_task(void *arg);

/* I2C devices present/health (for honest disconnected reporting). */
bool sensor_hal_probe_i2c_devices(void);

/* Audio (MAX98357A + I2S): alarm ramp 5%..target percent over the
 * user-settable ramp seconds (settings-driven; CONFIG_* are defaults). */
esp_err_t sensor_hal_audio_init(void);
void sensor_hal_alarm_ramp_start(int target_pct, int ramp_seconds);
void sensor_hal_alarm_ramp_stop(void);

/* WS2812B: white full-brightness flash pattern for alarm LIGHT. */
esp_err_t sensor_hal_ws2812_init(void);
void sensor_hal_ws2812_flash(bool on);

/* SSD1306 status display: statusbar (GPS, uncertainty, wifi+c61, next
 * alarm). */
esp_err_t sensor_hal_ssd1306_init(void);
void sensor_hal_ssd1306_statusbar(const clock_status_t *st, const clock_sensors_t *sn);

/* Display power for NIGHT_SLEEP (spec: the OLED is off while sleeping;
 * the init sequence ran once at boot, so wake only needs the display
 * bit back). Real hw: SSD1306 0xAE/0xAF commands; sim: no-op. */
void sensor_hal_ssd1306_off(void);
void sensor_hal_ssd1306_on(void);

#ifdef __cplusplus
}
#endif
