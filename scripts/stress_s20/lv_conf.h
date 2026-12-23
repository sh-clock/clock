/* lv_conf.h — host harness LVGL config, FIDELITY-MIRRORED from the
 * target sdkconfigs (line refs: sdkconfig.s3hw / sdkconfig.p4):
 *
 *   LV_COLOR_DEPTH 16      <- CONFIG_LV_COLOR_DEPTH=16
 *                            (s3hw:4101, p4:4498) — LVGL's generated
 *                            conf maps CONFIG_LV_COLOR_DEPTH straight
 *                            to LV_COLOR_DEPTH (lv_conf_internal.h:4999)
 *                            => LV_COLOR_FORMAT_DEFAULT RGB565, so host
 *                            snapshots are RGB565-quantized exactly like
 *                            the target renders them.
 *   LV_USE_STDLIB_MALLOC 0 <- CONFIG_LV_USE_STDLIB_MALLOC=0 +
 *                            CONFIG_LV_USE_BUILTIN_MALLOC=y
 *                            (s3hw:3989/3979, p4:4386/4376). 0 is
 *                            LV_STDLIB_BUILTIN (Kconfig LV_STDLIB_*
 *                            values: builtin=0, clib=1, ...): LVGL's
 *                            builtin TLSF allocator, auto-selected as
 *                            LV_USE_TLSF (lv_conf_internal.h:5007;
 *                            sdkconfig CONFIG_LV_USE_TLSF=y s3hw:4037,
 *                            p4:4434). No more unbounded glibc malloc
 *                            on host: a page that OOMs the 64 KB pool
 *                            here would OOM identically on target.
 *   LV_MEM_SIZE 77824      <- CONFIG_LV_MEM_SIZE=77824 (Builtin Malloc
 *                            Settings; s3hw:4013, p4:4410) — the TLSF
 *                            pool mirrors the target pool byte-for-byte.
 *                            S34 bump 64K->76K: the HW-switch settings
 *                            row's ~1.3 KB dropped biggest_free below
 *                            the wallpaper transform's 4800 B need
 *                            (the S29 SEGV class, caught by the suite).
 *
 * Display-level note (why 16 is the right mirror): the s3hw SPI panel
 * path renders RGB565 (main/private/display_s3.inc: RGB565 draw
 * buffers + byte-swap flush), so 16-bit here is EXACTLY the s3hw view.
 * The P4 DSI and sim paths override their lv_display_t to RGB888 at
 * runtime (display_p4.inc .color_format=RGB888, display.c
 * lv_display_set_color_format) — for those the harness is now the
 * STRICTER (565-quantized) view: a color assertion that passes here
 * also passes at their 888 precision.
 *
 * NOT mirrored (host-only, deliberate): LV_USE_STDLIB_STRING/SPRINTF
 * stay 1 — the target uses the builtin string/sprintf
 * (CONFIG_LV_USE_BUILTIN_STRING=y s3hw:3995, BUILTIN_SPRINTF=y
 * s3hw:4009), but that choice only swaps the memcpy/vsnprintf
 * implementation, never pixel values or heap layout. */
#pragma once
#define LV_COLOR_DEPTH 16
#define LV_MEM_SIZE 77824
#define LV_FONT_MONTSERRAT_14 1
#define LV_FONT_MONTSERRAT_20 1
#define LV_FONT_MONTSERRAT_28 1
#define LV_FONT_MONTSERRAT_48 1
#define LV_USE_FONT_DEFAULT 1
#define LV_USE_LABEL 1
#define LV_USE_OBJ 1
#define LV_TICK_CUSTOM 0
#define LV_USE_OS LV_OS_NONE
#define LV_USE_STDLIB_STRING 1
#define LV_USE_STDLIB_MALLOC 0
#define LV_USE_STDLIB_SPRINTF 1
/* QR code widget ON: build_host_harness.sh now compiles exactly
 * src/libs/qrcode/qrcodegen.c (the only file lv_qrcode.c —
 * src/widgets/qrcode — needs from src/libs); the rest of libs/ stays
 * excluded. This makes the settings panel's pairing QR render in the
 * harness, so "settings shows the pairing QR when unpaired" is
 * visually auditable on host. Canvas (lv_qrcode subclasses
 * lv_canvas_class) defaults to LV_USE_CANVAS 1 with no Kconfig. */
#define LV_USE_QRCODE 1
