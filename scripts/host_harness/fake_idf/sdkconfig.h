/* Kconfig values for the host harness (mirror Kconfig.projbuild defaults). */
#define CONFIG_CLOCK_ALARM_SNOOZE_MIN 10
#define CONFIG_CLOCK_ALARM_EXIT_ABSENCE_SECONDS 30
#define CONFIG_CLOCK_GLT_WALLPAPER 0
#define CONFIG_CLOCK_ENGINE_BUILD 0
/* v5.2 setup channel ON so the settings panel builds its pairing row
 * and ui_settings_setup_update() is compiled into the harness build.
 * The QR itself stays OFF — see the LV_USE_QRCODE note in lv_conf.h. */
#define CONFIG_CLOCK_SETUP_CHANNEL 1
