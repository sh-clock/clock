/* sdkconfig.h — ld6003 host syntax gate fake (mirrors the two real
 * build profiles the gate compiles):
 *   pass 1 (P4 real-hw):    CONFIG_IDF_TARGET_ESP32P4, no SIM
 *   pass 2 (S3 not-wired):  CONFIG_IDF_TARGET_ESP32S3, no SIM
 * The gate script force-defines the target per pass via -D on the
 * command line, so this header only carries the shared clock options
 * (the stress_s20/host_harness mirrors of the Kconfig defaults).
 * SPDX-License-Identifier: GPL-3.0 */
#pragma once
#define CONFIG_CLOCK_ALARM_SNOOZE_MIN 10
#define CONFIG_CLOCK_ALARM_EXIT_ABSENCE_SECONDS 30
#define CONFIG_CLOCK_GLT_WALLPAPER 0
#define CONFIG_CLOCK_ENGINE_BUILD 0
#define CONFIG_CLOCK_SETUP_CHANNEL 1
/* CONFIG_CLOCK_SENSOR_SIM is intentionally NOT defined here: both gate
 * passes exercise the real-hw code paths (P4 driver + S3 stub). */
