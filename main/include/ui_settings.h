#pragma once
/*
 * ui_settings.h
 *
 * SPDX-License-Identifier: GPL-3.0
 */

#ifdef __cplusplus
extern "C" {
#endif

void ui_settings_init(void);
void ui_settings_show(void);

/* Per-alarm picker refresh (row cache changed; caller holds
 * display_lock — same contract as ui_calendar_refresh). Re-renders
 * the PER-ALARM OVERRIDES section from the row cache + NVS records. */
void ui_settings_alarms_refresh(void);

#if defined(CONFIG_CLOCK_SETUP_CHANNEL) && CONFIG_CLOCK_SETUP_CHANNEL
/* v5.2 setup channel: pairing panel refresh (caller holds
 * display_lock; see setup_channel.c). state 1 = QR active,
 * 2 = paired. */
void ui_settings_setup_update(int state, const char *qr, const char *pass);
#endif

#ifdef __cplusplus
}
#endif
