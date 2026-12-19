#pragma once
/*
 * ui_clock_face.h
 *
 * SPDX-License-Identifier: GPL-3.0
 */

#include <lvgl.h>
#include <stdbool.h>

#ifdef __cplusplus
extern "C" {
#endif

void ui_clock_face_init(void);
void ui_clock_face_tick(void);

/* The wallpaper setting (local UI DISPLAY section): build_face() gates
 * the glTF render pipeline on it. Public so the settings screen and
 * the host harness read back the SAME value build_face() consults. */
bool ui_clock_face_wallpaper_wanted(void);

/* View switcher (GT911 touch/sim swipe driven): cycle
 * clock face -> calendar -> settings -> history -> clock face. Callers
 * outside the LVGL pump task must hold display_lock()/display_unlock(). */
void ui_clock_face_show(void);
void ui_view_next(void);

/* Attach the swipe-to-cycle gesture to a screen object (used by the
 * clock face + calendar + settings + history screens so every view
 * cycles). */
void ui_view_attach_gesture(lv_obj_t *screen);

#ifdef __cplusplus
}
#endif
