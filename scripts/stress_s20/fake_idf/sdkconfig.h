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
/* S50: pps_time.c's pump reads the tick lead (P4 sdkconfig default is
 * 15 ms; C61 is 0). The pps host test never runs the pump — the
 * symbol only needs to exist for main/pps_time.c to compile. */
#define CONFIG_CLOCK_1PPS_TICK_LEAD_MS 15

/* S24 host-build note: main/alarm_engine.c (43252af) calls
 * ring_date_of() at :186/:214 before its static definition at :353.
 * The IDF toolchains accept the implicit declaration; host gcc 14
 * errors on the conflicting types at the definition. This static
 * prototype in the harness's force-included header makes the host
 * build interpret the file exactly like the target toolchain does;
 * the main source is deliberately NOT modified (reported as a
 * finding, not patched around in the product code). */
static const char *ring_date_of(const char *alm);
