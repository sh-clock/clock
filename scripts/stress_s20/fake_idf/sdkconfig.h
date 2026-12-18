/* sdkconfig.h — stress_s20 host fake (mirrors Kconfig defaults).
 *
 * Differences vs scripts/host_harness/fake_idf/sdkconfig.h: the
 * GLT wallpaper path is ON (this harness links the REAL
 * gltf_wallpaper.c + gltf_tex.c + cgltf + stb, like scripts/wp_render
 * does) with the scfeff asset (the default per session 18), so the
 * screenshots are TRUE renders of the product, not composites.
 * SPDX-License-Identifier: GPL-3.0 */
#pragma once
#define CONFIG_CLOCK_ALARM_SNOOZE_MIN 10
#define CONFIG_CLOCK_ALARM_EXIT_ABSENCE_SECONDS 30
/* ON: build_face() attaches the real glTF wallpaper lv_image. */
#define CONFIG_CLOCK_GLT_WALLPAPER 1
#define CONFIG_CLOCK_GLT_ASSET_SCFEFF 1
#define CONFIG_CLOCK_ENGINE_BUILD 0
/* v5.2 setup channel ON (settings panel pairing row) — as the UI
 * visual harness builds it. */
#define CONFIG_CLOCK_SETUP_CHANNEL 1
