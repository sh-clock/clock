#pragma once
/*
 * gltf_wallpaper.h — live software-rendered glTF game-room wallpaper
 * (ACTIVE power mode only; every other mode keeps the pure black
 * background per the spec).
 *
 * Data flow: the Kconfig-selected GLB (CLOCK_GLT_ASSET: the generated
 * room scene, or the SU0303 test asset with its documented grayscale /
 * triangle-cap limitations — see main/gltf_wallpaper.c) is embedded
 * into the firmware image (CMake EMBED_FILES) as _binary_<asset>_glb_*
 * and parsed once by gltf_wallpaper_init() into flat-shaded triangles in
 * PSRAM. A low-priority task software-renders the orbiting camera into a
 * 200x120 RGB565 framebuffer (gltf_wallpaper_image_dsc) at 2 fps while a
 * lv_image is attached and the clock is in CLOCK_MODE_ACTIVE.
 *
 * Locking: gltf_wallpaper_attach() is called from LVGL context (the UI
 * tick task / pump, both under display_lock()); the render task only
 * calls lv_obj_invalidate() under display_lock() and re-reads the target
 * under the lock, so a screen rebuild can never race an invalidate.
 *
 * SPDX-License-Identifier: GPL-3.0
 */

#include <lvgl.h>
#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Framebuffer descriptor for the 200x120 RGB565 wallpaper: use it as the
 * src of an lv_image (the UI upscales it to fill the screen). Its .data
 * is filled in by gltf_wallpaper_init() (PSRAM, black before the first
 * rendered frame). */
extern lv_image_dsc_t gltf_wallpaper_image_dsc;

/* One-shot (idempotent): parse the embedded room.glb with cgltf, bake
 * flat lambert shading per triangle into PSRAM and spawn the 2 fps
 * "gltf_wp" render task. Safe to call on every face rebuild. */
void gltf_wallpaper_init(void);

/* Point the render task at the lv_image to invalidate each frame, or
 * detach with NULL. Called under display_lock() from UI context. */
void gltf_wallpaper_attach(lv_obj_t *img_or_null);

/* Render one frame of the orbiting-camera scene into out (w x h RGB565,
 * little-endian uint16 per pixel). Returns true when a frame was drawn.
 * Called by the render task; exposed for host tests. */
bool gltf_wallpaper_step(uint16_t *out, int w, int h);

#ifdef __cplusplus
}
#endif
