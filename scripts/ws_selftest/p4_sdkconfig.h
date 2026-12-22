#pragma once
/* p4_sdkconfig.h — the CONFIG_ macros the P4-side sources compiled by
 * the p4_selftest read (bus_client.c / alarm_engine.c / clock_app.c /
 * alarm_state.c / row_json.c). Same values the target sdkconfigs pin
 * (Kconfig defaults). Passed with -include for the p4_selftest binary
 * only — the engine-side ws_selftest binary needs none of these. */
#define CONFIG_IDF_TARGET_ESP32P4 1     /* bus on UART4, pins 14/15 */
#define CONFIG_CLOCK_SENSOR_SIM 0        /* no sim loopback task */
#define CONFIG_CLOCK_SETUP_CHANNEL 0    /* no P4 setup watcher here */
#define CONFIG_CLOCK_NIGHT_LUX_THRESHOLD 5
#define CONFIG_CLOCK_ALARM_VOLUME_MAX 60
#define CONFIG_CLOCK_ALARM_RAMP_SECONDS 120
#define CONFIG_CLOCK_ALARM_EXIT_ABSENCE_SECONDS 30
#define CONFIG_CLOCK_ABSENCE_TIMEOUT_MIN 10
