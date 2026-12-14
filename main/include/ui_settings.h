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

#ifdef __cplusplus
}
#endif
void ui_settings_show(void);

#if defined(CONFIG_CLOCK_SETUP_CHANNEL) && CONFIG_CLOCK_SETUP_CHANNEL
/* v5.2 setup channel: pairing panel refresh (caller holds
 * display_lock; see setup_channel.c). state 1 = QR active,
 * 2 = paired. */
void ui_settings_setup_update(int state, const char *qr, const char *pass);
#endif
