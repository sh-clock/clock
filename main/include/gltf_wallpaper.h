#pragma once
/*
 * gltf_wallpaper.h — live software-rendered glTF game-room wallpaper
 * (ACTIVE power mode only; every other mode keeps the pure black
 * background per the spec).
 *
 * Data flow: the Kconfig-selected GLB (CLOCK_GLT_ASSET: the generated
 * room scene, or the selected test asset (scfeff default) — see main/gltf_wallpaper.c for
 * its documented triangle-cap limitation) is embedded into the
 * firmware image (CMake EMBED_FILES) as _binary_<asset>_glb_* and
 * parsed once by gltf_wallpaper_init() into flat lambert-shaded
 * triangles in PSRAM; material baseColorTexture PNGs are decoded ONCE
 * into an RGB565 texture cache (stb_image via main/gltf_tex.c) and
 * sampled per pixel by the rasterizer. A low-priority task
 * software-renders the orbiting camera into a 200x120 RGB565
 * framebuffer (gltf_wallpaper_image_dsc) at 2 fps while an lv_image
 * is attached and the clock is in CLOCK_MODE_ACTIVE.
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

/* One-shot (idempotent): parse the embedded GLB with cgltf, decode the
 * material baseColorTexture PNGs into the RGB565 cache, bake flat
 * lambert shading per triangle into PSRAM and spawn the 2 fps
 * "gltf_wp" render task. Safe to call on every face rebuild. */
void gltf_wallpaper_init(void);

/* Point the render task at the lv_image to invalidate each frame, or
 * detach with NULL. Called under display_lock() from UI context. */
void gltf_wallpaper_attach(lv_obj_t *img_or_null);

/* Render one frame of the orbiting-camera scene into out (w x h RGB565,
 * little-endian uint16 per pixel). Returns true when a frame was drawn.
 * Called by the render task; exposed for host tests. */
bool gltf_wallpaper_step(uint16_t *out, int w, int h);

/* ONE iteration of the "gltf_wp" render task's loop body (everything
 * after the task's 500 ms vTaskDelay): attach + CLOCK_MODE_ACTIVE
 * gating, one gltf_wallpaper_step() render into fb, and the locked
 * lv_obj_invalidate(). The real FreeRTOS task calls this on s_fb; the
 * host harnesses (scripts/wp_render) call it on their canary-guarded
 * framebuffers so the loop body is SHARED, never hand-copied (the
 * harness replicas had drifted once — register S19 A5). Returns true
 * when a frame was rendered + invalidated, false when the body gated
 * off (the task just sleeps and retries). */
bool wp_task_body(uint16_t *fb);

#ifdef __cplusplus
}
#endif
