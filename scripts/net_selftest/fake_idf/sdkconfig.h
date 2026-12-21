#pragma once
/* sdkconfig shim — the CONFIG_ defaults clock_app.c reads (same values
 * the target sdkconfigs pin; the UI harness uses the same approach). */
#define CONFIG_CLOCK_NIGHT_LUX_THRESHOLD 5
#define CONFIG_CLOCK_ALARM_VOLUME_MAX 60
#define CONFIG_CLOCK_ALARM_RAMP_SECONDS 120
#define CONFIG_CLOCK_ABSENCE_TIMEOUT_MIN 10
