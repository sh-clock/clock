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
#define SENSOR_HAL_UART2_BAUD 38400   /* UBX-M10050-KB M10 default (SPG 5.20 CFG-UART1-BAUDRATE + QUESCAN AN3126 listing) */
#define SENSOR_HAL_PPS_GPIO  20        // 1PPS -> MCPWM capture
#define SENSOR_HAL_RADAR_EN  21        // LD2450 MOSFET
#define SENSOR_HAL_LD6003_EN 7         // TPS62827 EN
/* IO8: not wired — VEML7700 has no INT pin (S45). */
#define SENSOR_HAL_AMP_SD     9
#define SENSOR_HAL_WS2812_DIN 10        /* P4 pin map: IO10 WS_DIN */
#define SENSOR_HAL_I2S_BCLK   4
#define SENSOR_HAL_I2S_LRC    5
#define SENSOR_HAL_I2S_DIN    6
/* INMP441 mic on I2S1 RX (S35): SCK/WS/SD on the adjacent clean
 * spares IO11/12/13 (p4_v18.html: IO11 clean spare; IO12/13 free
 * since the C61-RPC UART lives on IO14/15 — grep: no firmware user
 * of 12/13; the doc's "IO12/13 -> C61 handshake/reset" line is the
 * RETIRED joystick plan). */
#define SENSOR_HAL_INMP_SCK   11
#define SENSOR_HAL_INMP_WS    12
#define SENSOR_HAL_INMP_SD    13
#define SENSOR_HAL_BACKLIGHT_PIN 26   // WT99 P4 DSI backlight PWM

/* P4: IO1 (ALM_SW, p4_v19 pin row; the v18 doc landed IO1 but the
 * S34 merge kept 22 — S43 crosscheck caught the drift). */
#define SENSOR_HAL_ALARM_SW   1

/* ---- sensor drivers (hw or sim, one flag decides) ------------------------ */

/* Polls every sensor present in the current power mode; updates the
 * app snapshot. Called from the sensor task at ~1 Hz. */
void sensor_hal_poll_all(void);

/* Power gating: the power-mode engine calls these when transitioning. */
void sensor_hal_ld2450_power(bool on);    // RADAR_EN MOSFET
void sensor_hal_ld6003_power(bool on);    // EN pin on TPS62827
void sensor_hal_screen_power(bool on);
void sensor_hal_ws2812_power(bool on);   // run LEDs from the alarm task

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

/* Hard alarm toggle switch (ALARM_OPT_SWITCH interlock): true = ON.
 * SPST to GND on SENSOR_HAL_ALARM_SW (pull-up, closed=ON — active LOW); hw reads the GPIO.
 * Both names read the SAME physical switch (unified S38): hw aliases
 * one to the other; sim/stress share one static. */
bool sensor_hal_alarm_switch(void);
bool sensor_hal_alarm_switch_on(void);

#if defined(CONFIG_CLOCK_SENSOR_SIM) && CONFIG_CLOCK_SENSOR_SIM
/* Sim/harness hook: set the virtual switch position (default ON). */
void sensor_sim_alarm_switch_set(bool on);
#endif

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
