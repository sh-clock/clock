# glTF wallpaper — SU0303 test asset render (host harness)

This is the SAME host pipeline as the room render (the REAL
`main/gltf_wallpaper.c`, compiled unmodified, linked against the
pristine `/home/z/my-project/upload/SU0303.glb` via `ld -r -b binary`,
byte-identity asserted), rendered through the asset-tolerance
adaptations the SU0303 structure required. See `analysis.json` in this
directory for the machine-generated structure dump.

## SU0303 structure (ipd2gltf v11 export, Silent Hill 1 IPD converter)

| property | value |
|---|---|
| meshes / nodes | 47 / 87 (NESTED: 40 empty root group nodes, every mesh on a child node) |
| vertices / triangles | 2 251 / 1 356 (cap is 512 — over by 844) |
| vertex attributes | POSITION, NORMAL, TEXCOORD_0 — NO COLOR_0 |
| indices | UNSIGNED_SHORT, all primitives indexed |
| materials | 4, all `baseColorTexture` with embedded PNGs, no `baseColorFactor` (glTF default white), none emissive |
| images | 4 PNGs embedded in the BIN chunk |
| POSITION bounds | min [131.60, -4.00, -143.40] max [148.00, 3.40, -136.60] — ~190 m away from the camera frame |

## Adaptation decisions (all in main/gltf_wallpaper.c, documented there)

1. **Nested nodes** — the bake now flattens the scene depth-first
   (`wp_collect_nodes`), so meshes on child nodes are found. No-op for
   the flat room scene (identical iteration order).
2. **No COLOR_0 / texture-only materials** — the existing fallback
   chain (COLOR_0 -> baseColorFactor -> white) applies; with neither
   COLOR_0 nor baseColorFactor, every face bakes WHITE and the flat
   lambert term produces the shading. KNOWN LIMITATION: the four
   materials' real colors live in embedded PNG textures, which the
   software rasterizer cannot sample (no texture mapping by design) —
   the render is grayscale. Logged at boot: "63 prims have texture-only
   materials: flat white shading (no texture support)".
3. **1 356 > 512 triangles** — deterministic reduction keeping the
   LARGEST triangles by world-space area (area descending, face index
   ascending on ties), baked in original order. Coverage: the kept 512
   of 1 356 triangles carry **72.5% of the total world-space area**
   (big silhouette faces kept, small detail faces dropped). Under the
   cap the code path is unchanged (room.glb: 108 tris, no selection).
4. **Off-frame geometry** — the asset sits ~190 m from the camera
   frame; a one-time bake-time fit recenters it on the camera's
   look-at point (0, 0.62, 0) and scales it uniformly to a 1 m largest
   half-extent so it sits inside the 1.25 m orbit. No-op for room.glb
   (its bounds contain the look-at point). Log: "scene fit: asset
   189.7 m off the room camera frame; centered on the look-at point,
   scale 0.12193".

## What to expect in the frames

Grayscale (white -> flat lambert) house silhouette orbiting the fixed
room camera at 2 fps, 20 s per revolution. Only 3-5 distinct grays per
frame (the mostly axis-aligned low-poly faces give few lambert shades)
— the frames are NON-BLANK and show motion, but they carry none of the
asset's real colors: that would need texture sampling, which is a
reported known limitation, not a regression.

