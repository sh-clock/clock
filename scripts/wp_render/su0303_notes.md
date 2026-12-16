# glTF wallpaper — SU0303 test asset render (host harness)

This is the SAME host pipeline as the room render (the REAL
`main/gltf_wallpaper.c` + `main/gltf_tex.c`, compiled unmodified, linked
against `/home/z/my-project/upload/SU0303.glb` via `ld -r -b binary`,
byte-identity asserted), rendered through the asset-tolerance
adaptations the SU0303 structure required. See `analysis.json` in this
directory for the machine-generated structure dump (now including the
texture inventory the wallpaper binds at bake time).

## SU0303 structure (ipd2gltf v11 export, Silent Hill 1 IPD converter)

| property | value |
|---|---|
| meshes / nodes | 47 / 87 (NESTED: 40 empty root group nodes, every mesh on a child node) |
| vertices / triangles | 2 251 / 1 356 (cap is 512 — over by 844) |
| vertex attributes | POSITION, NORMAL, TEXCOORD_0 — NO COLOR_0 |
| indices | UNSIGNED_SHORT, all primitives indexed |
| materials | 4, all `baseColorTexture` with embedded PNGs, no `baseColorFactor` (glTF default white), none emissive; 0/2 are alphaMode BLEND (rendered opaque — alpha ignored, documented) |
| images | 4 PNGs embedded in the BIN chunk: 256x256, 256x256, 128x256, 256x256, all sampled NEAREST with REPEAT/REPEAT |
| POSITION bounds | min [131.60, -4.00, -143.40] max [148.00, 3.40, -136.60] — ~190 m away from the camera frame |

## Texture support (the flagship feature this render exercises)

The rasterizer now samples the material textures per pixel: at bake,
each PNG is decoded ONCE into a PSRAM RGB565 cache (stb_image v2.34,
vendored verbatim in `third_party/stb/`, PSRAM-first allocations, 2 MB
RGBA cap with integer box downsample — none triggered here: the largest
decode is 256 KB); each primitive binds to its material's
baseColorTexture with the glTF sampler's wrap modes (REPEAT here). In
the fill loop, u,v are interpolated per pixel from the exact int64 edge
accumulators (barycentric, recomputed fresh — no incremental drift),
wrapped (REPEAT default), sampled NEAREST, and the texel is multiplied
by the triangle's flat lambert shade. The result: the house renders
with its REAL palette — 21-30 distinct colors per frame instead of the
3-5 flat grays of the textureless render (a broken sampler would fall
back to flat grays and the verification would fail: every non-black
pixel is asserted to be a mirror-predicted texel x shade color, 0
leaked fallback pixels per frame).

The textures are DARK (a night-time PSX asset: max channel 57/255,
tex_2 is 87.7% transparent-black, tex_0 16.9% black), so non-black
sits at ~10-13% (was 16-21% flat-gray: covered pixels now include
genuinely black texels). Distinct colors are the real proof of working
sampling — they went 3-5 -> 21-30.

## Adaptation decisions (all in main/gltf_wallpaper.c, documented there)

1. **Nested nodes** — the bake flattens the scene depth-first
   (`wp_collect_nodes`), so meshes on child nodes are found. No-op for
   the flat room scene (identical iteration order).
2. **Texture-only materials** — the full glTF material chain:
   material -> pbrMetallicRoughness.baseColorTexture -> texture ->
   source image (embedded PNG) decoded to the RGB565 cache; prims
   without textures keep the COLOR_0 -> baseColorFactor -> white
   fallback chain. Simplifications (documented in the code): affine
   (non-perspective) UV interpolation, nearest-neighbor only, alpha
   ignored, COLOR_0 x texture not multiplied (no shipped asset uses
   both).
3. **1 356 > 512 triangles** — deterministic reduction keeping the
   LARGEST triangles by world-space area (area descending, face index
   ascending on ties), baked in original order. Coverage: the kept 512
   of 1 356 triangles carry **72.5% of the total world-space area**
   (big silhouette faces kept, small detail faces dropped). All kept
   faces belong to materials 0 (372) and 1 (140) — materials 2/3 exist
   only on small detail faces that the cap drops.
4. **Off-frame geometry** — the asset sits ~190 m from the camera
   frame; a one-time bake-time fit recenters it on the camera's
   look-at point (0, 0.62, 0) and scales it uniformly to a 1 m largest
   half-extent so it sits inside the 1.25 m orbit. No-op for room.glb
   (its bounds contain the look-at point). Log: "scene fit: asset
   189.7 m off the room camera frame; centered on the look-at point,
   scale 0.12193".

## What to expect in the frames

The textured house silhouette (dark PSX palette, real texel colors
under flat lambert shading) orbiting the fixed room camera at 2 fps,
20 s per revolution. The renderer output is verified three ways: every
frame's non-black pixels must be colors the independent Python mirror
predicts from the GLB's own PNGs (stb and PIL agree byte-for-byte on
every sampled texel), 0 fallback-gray leaks per frame, and the
distinct-color count must be >= 16 per frame (measured 21-30; the old
textureless render showed 3-5).
