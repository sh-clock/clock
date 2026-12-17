# glTF wallpaper — SCFEFF test asset render (host harness)

This is the SAME host pipeline as the room render (the REAL
`main/gltf_wallpaper.c` + `main/gltf_tex.c`, compiled unmodified, linked
against the repo copy of the SCFEFF upload — byte-identical to
`/home/z/my-project/upload/SCFEFF.glb`, sha256 asserted by the harness
— via `ld -r -b binary`, byte-identity asserted), rendered through the
same asset-tolerance adaptations SU0303 already required (DFS node
flattening, texture-only material chain, largest-area cap selection,
bake-time scene fit). See `analysis.json` in this directory for the
machine-generated structure dump (including the texture inventory the
wallpaper binds at bake time). SCFEFF is the BRIGHTER follow-up asset
(2.34x SU0303's texture-palette luma, 16.8x its rendered whole-frame
luma — quantified below).

## SCFEFF structure (ipd2gltf v11 export, Silent Hill 1 IPD converter — same generator as SU0303)

| property | SCFEFF | SU0303 (previous default) |
|---|---|---|
| GLB size | 1,175,648 B | 902,224 B |
| meshes / nodes | 5 / 8 (NESTED: 3 root nodes, all 5 mesh nodes are children) | 47 / 87 (NESTED: 40 empty root groups) |
| vertices / triangles | 845 / 570 (cap is 512 — over by 58) | 2,251 / 1,356 (over by 844) |
| vertex attributes | POSITION, NORMAL, TEXCOORD_0 — NO COLOR_0 | identical |
| indices | UNSIGNED_SHORT, all primitives indexed | identical |
| materials | 9, all `baseColorTexture` with embedded PNGs, no `baseColorFactor`, none emissive; 1 (material 2) alphaMode BLEND (rendered opaque — alpha ignored, documented) | 4, same shape; 2 BLEND (0, 2) |
| images | 9 PNGs embedded in the BIN chunk: 7x 256x256 + 2x 128x256, 157,032 PNG bytes | 4 PNGs: 3x 256x256 + 1x 128x256 |
| samplers | all LINEAR/LINEAR with REPEAT/REPEAT (the rasterizer samples NEAREST regardless — documented) | NEAREST/NEAREST, REPEAT/REPEAT |
| POSITION bounds | min [-63.82, -1.62, 15.49] max [-56.40, 3.42, 22.02] — 58.5 m off the camera frame (C bake log), extent 7.42 x 5.04 x 6.53 m | ~190 m off-frame |
| node transforms | none — all identity (the bake-mirror assumption holds) | identical |

## Brightness (the point of this asset), Rec.601 luma 0..255

- **Texture palettes** (every decoded texel, PIL): SCFEFF mean
  **40.47**, max texel 107.0, every texture 90-100% opaque (only tex_2
  has 9.6% black texels); SU0303 mean **17.27**, max 49.0, tex_2 87.7%
  transparent-black — **2.34x brighter at the palette level**.
- **Rendered frames** (this render, all 24000 px incl. black
  background): SCFEFF **14.21** mean luma vs SU0303 **0.84** —
  **16.8x** (more of the frame is covered AND the texels are
  brighter); wallpaper content only (non-black px): **28.45 vs 7.31 =
  3.9x**. Brightest rendered pixel 73.4 vs 33.7.
- **Coverage:** non-black 37.3..78.9% per frame, avg 50.7% (SU0303:
  10-13%) — SCFEFF fills about half the frame.

## Adaptation decisions (all already in main/gltf_wallpaper.c from SU0303, none new)

1. **Nested nodes** — the bake flattens the scene depth-first
   (`wp_collect_nodes`); SCFEFF's 3 root nodes -> 5 mesh nodes on
   children are found. No new code.
2. **Texture-only materials** — the full glTF material chain
   (baseColorTexture -> embedded PNG -> RGB565 cache -> per-pixel
   nearest texel x flat lambert shade); 14 prims bound, 9 PNGs decoded
   (log: "textures: 14 prims bound, 9 decoded PNG(s), 1048576 bytes
   RGB565 PSRAM cache").
3. **570 > 512 triangles** — deterministic largest-area reduction:
   the kept 512 of 570 carry **97.7% of the total world-space area**
   (C log + independent Python computation agree; SU0303 was 72.5%
   because it was 2.65x more over the cap). The 58 dropped faces are
   small detail faces of materials 0 (32), 3 (24), 1 (2) — ALL NINE
   materials keep faces (SU0303 lost materials 2/3 entirely).
4. **Off-frame geometry** — the asset sits 58.5 m from the camera
   frame; the one-time bake-time fit recenters it on the look-at point
   (0, 0.62, 0) and scales it uniformly (scale 0.26947) into the
   1.25 m orbit.

## What to expect in the frames

The textured scene (bright PSX palette, real texel colors under flat
lambert shading — a lit interior, not SU0303's near-black night house)
orbiting the fixed room camera at 2 fps, 20 s per revolution. The
renderer output is verified the same three ways: every frame's
non-black pixels must be colors the independent Python mirror predicts
from the GLB's own PNGs (stb and PIL agree byte-for-byte on every
sampled texel), 0 fallback-gray leaks per frame, and the
distinct-color count must be >= 16 per frame (measured 56-68; the old
textureless render showed 3-5; SU0303 measured 21-30).
