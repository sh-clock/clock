#pragma once
/*
 * fake/sdkconfig.h — host harness shim for the generated sdkconfig.h.
 * Mirrors the Kconfig defaults that gate the wallpaper code path
 * (Kconfig.projbuild: CLOCK_GLT_WALLPAPER default y). The SU0303 build
 * adds -DCONFIG_CLOCK_GLT_ASSET_SU0303 on the command line instead.
 *
 * SPDX-License-Identifier: GPL-3.0
 */
#define CONFIG_CLOCK_GLT_WALLPAPER 1
