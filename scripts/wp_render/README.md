# wp_render — host gcc render harness for the glTF wallpaper

Renders the firmware's OWN wallpaper core (the REAL
`main/gltf_wallpaper.c`, compiled unmodified) on a plain Linux host —
no ESP-IDF needed — and machine-verifies every frame.

```
make -C scripts/wp_render               # room: compile + render + verify + publish
make -C scripts/wp_render wp_render_harness    # compile only
make -C scripts/wp_render render               # frames -> build/frames/*.ppm
make -C scripts/wp_render verify               # PNGs + README -> download/gltf_wallpaper/
make -C scripts/wp_render ASSET=su0303    # same for the SU0303 test asset
                                           # -> download/gltf_wallpaper_su0303/
```

Layout:

- `fake/` — fake-IDF headers: controllable `esp_timer` (the harness sets
  the exact per-frame clock), `heap_caps_malloc` -> `malloc` with PSRAM
  accounting, FreeRTOS stubs that RECORD task creation (name/stack/
  priority; the loop itself is driven deterministically), an LVGL stub
  with the EXACT LVGL 9.6.0 `lv_image_dsc_t` layout (bitfields and
  offsets statically asserted), fake `sdkconfig.h`.
- `wp_render_harness.c` — the driver: asserts `ld -r -b binary` byte
  identity of the linked GLB vs the file, replicates `gltf_wp_task`'s
  loop body 1:1 (attach gating, CLOCK_MODE_ACTIVE gating, step(),
  display_lock/lv_obj_invalidate/display_unlock), renders the
  documented timeline (40 frames t=0..19.5 s @ 2 fps, night_standby,
  active_return) into a CANARY-GUARDED 200x120 framebuffer, frame 0
  cross-checked through `gltf_wallpaper_image_dsc.data`, writes PPMs +
  `stats.json`.
- `verify_render.py` — independent Python re-verification (stats
  recount vs the C side, non-blank/motion/night/RGB565-exactness
  checks, numpy-float32 bake-mirror semantic anchor), PNG export with
  a save/reload round-trip self-check, README generation.
- `analyze_glb.py` — standalone GLB 2.0 structure analyzer
  (meshes/accessors/attributes/materials/bounds/triangle counts).
- `su0303_notes.md` — SU0303-specific README section (structure,
  adaptation decisions, coverage numbers, limitations).

The room regression profile this harness pins: 40 frames, non-black
50.6%..97.5% (avg 72.3%), 10..18 distinct colors, mean|d| 3.20..7.31,
changed 9.2%..24.6%, bake-mirror 20/30 expected colors, night 100%
black, active_return == frame_0026 byte-identical.

SPDX-License-Identifier: GPL-3.0
