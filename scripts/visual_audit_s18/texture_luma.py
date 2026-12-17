#!/usr/bin/env python3
"""S18 texture luma decomposition — WHY the scfeff wallpaper is brighter.

Decodes every embedded PNG of both assets straight from the GLBs (PIL,
same RGB565 quantization the bake cache uses) and measures the mean
Rec.601 luma of the texels. Decomposes the full-frame brightness gain
into: (a) brighter texels per visible pixel, (b) larger screen coverage.

  full-frame mean-luma ratio = coverage ratio x texel-luma ratio
"""
import io
import json
import sys

import numpy as np
from PIL import Image

sys.path.insert(0, "/home/z/my-project/repos/clock/scripts/visual_audit_s18")
from analyze_glb_s18 import read_glb

def luma8(rgb):
    f = rgb.astype(np.float64)
    return 0.299 * f[:, :, 0] + 0.587 * f[:, :, 1] + 0.114 * f[:, :, 2]

def tex_report(glb_path):
    gltf, blob = read_glb(glb_path)
    rows = []
    for i, im in enumerate(gltf["images"]):
        bv = gltf["bufferViews"][im["bufferView"]]
        png = blob[bv.get("byteOffset", 0): bv.get("byteOffset", 0) + bv["byteLength"]]
        rgba = np.array(Image.open(io.BytesIO(png)).convert("RGBA"))
        rgb = rgba[:, :, :3]
        # the exact RGB565->RGB888 the bake cache would show
        r = rgba[:, :, 0].astype(np.uint32)
        g = rgba[:, :, 1].astype(np.uint32)
        b = rgba[:, :, 2].astype(np.uint32)
        t16 = ((r & 0xF8) << 8) | ((g & 0xFC) << 3) | (b >> 3)
        r8 = ((t16 >> 11) & 0x1F).astype(np.uint8); r8 = (r8 << 3) | (r8 >> 2)
        g8 = ((t16 >> 5) & 0x3F).astype(np.uint8); g8 = (g8 << 2) | (g8 >> 4)
        b8 = (t16 & 0x1F).astype(np.uint8); b8 = (b8 << 3) | (b8 >> 2)
        q = np.stack([r8, g8, b8], axis=2)
        a = rgba[:, :, 3]
        op = a > 127                      # opaque texels
        rows.append({
            "image": i, "wxh": [rgba.shape[1], rgba.shape[0]],
            "png_bytes": int(len(png)),
            "mean_luma_all": round(float(luma8(q).mean()), 2),
            "mean_luma_opaque": round(float(luma8(q)[op].mean()) if op.any() else 0.0, 2),
            "opaque_pct": round(100.0 * op.mean(), 1),
            "max_luma_opaque": round(float(luma8(q)[op].max()) if op.any() else 0.0, 1),
        })
    return rows

su = tex_report("/tmp/wt_s18/main/assets/su0303.glb")
sc = tex_report("/tmp/snap18_work/scfeff.glb")

def wmean(rows):
    w = np.array([r["wxh"][0] * r["wxh"][1] for r in rows], dtype=float)
    v = np.array([r["mean_luma_opaque"] for r in rows], dtype=float)
    return float((w * v).sum() / w.sum())

su_avg, sc_avg = wmean(su), wmean(sc)
out = {
    "su0303_textures": su,
    "scfeff_textures": sc,
    "area_weighted_mean_texel_luma_opaque": {
        "su0303": round(su_avg, 2), "scfeff": round(sc_avg, 2),
        "ratio": round(sc_avg / su_avg, 2)},
    "note": "full-frame ratio (16.83x) = coverage ratio (~4.4x: 50.7% vs 11.5% non-black avg) x texel-luma ratio (~3.8x)",
}
with open("/home/z/my-project/download/snapshot_s18/texture_luma.json", "w") as f:
    json.dump(out, f, indent=1)
print(json.dumps(out["area_weighted_mean_texel_luma_opaque"], indent=1))
print("su0303:", [(r["image"], r["mean_luma_opaque"]) for r in su])
print("scfeff:", [(r["image"], r["mean_luma_opaque"]) for r in sc])
