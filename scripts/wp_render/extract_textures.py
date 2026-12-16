#!/usr/bin/env python3
"""extract_textures.py — texture inventory of a GLB (SU0303 evidence).

For every image referenced by a texture -> source image chain (the
wallpaper binds material.pbrMetallicRoughness.baseColorTexture), dump
mimeType, bufferView range, PNG byte size, decoded WxH, RGBA bytes, the
sampler (wrapS/wrapT/magFilter/minFilter) if the texture declares one,
and which materials reference it. Optionally --png-dir writes the raw
embedded PNG bytes to files (for `file` / PIL inspection).

Usage:
  python3 extract_textures.py FILE.glb [--json out.json] [--png-dir DIR]
"""
import argparse
import json
import os
import sys

from PIL import Image  # noqa: F401  (dimensions via PIL, verified below)
import io
import struct

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from analyze_glb import read_glb  # noqa: E402

WRAP = {10497: "REPEAT", 33071: "CLAMP_TO_EDGE", 33648: "MIRRORED_REPEAT"}
MAG = {9728: "NEAREST", 9729: "LINEAR"}
MINF = {9728: "NEAREST", 9729: "LINEAR", 9984: "NEAREST_MIPMAP_NEAREST",
        9985: "LINEAR_MIPMAP_NEAREST", 9986: "NEAREST_MIPMAP_LINEAR",
        9987: "LINEAR_MIPMAP_LINEAR"}


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("glb")
    ap.add_argument("--json", default=None)
    ap.add_argument("--png-dir", default=None)
    args = ap.parse_args()

    gltf, bin_blob = read_glb(args.glb)
    images = gltf.get("images", [])
    textures = gltf.get("textures", [])
    samplers = gltf.get("samplers", [])
    materials = gltf.get("materials", [])

    # which materials bind which texture (baseColorTexture chain)?
    mat_tex = {}   # material index -> texture index
    for mi, m in enumerate(materials):
        t = m.get("pbrMetallicRoughness", {}).get("baseColorTexture")
        if t and "index" in t:
            mat_tex[mi] = t["index"]

    if args.png_dir:
        os.makedirs(args.png_dir, exist_ok=True)

    out_rows = []
    for ti, tex in enumerate(textures):
        src = tex["source"]
        img = images[src]
        if "bufferView" not in img:
            print(f"texture[{ti}]: image uri={img.get('uri')} NOT EMBEDDED — skipped")
            continue
        bv = gltf["bufferViews"][img["bufferView"]]
        base = bv.get("byteOffset", 0)
        blob = bin_blob[base: base + bv["byteLength"]]
        mime = img.get("mimeType", "?")
        # PNG header: \x89PNG\r\n\x1a\n + IHDR (w, h big-endian u32 at +16)
        is_png = blob[:8] == b"\x89PNG\r\n\x1a\n"
        w = h = None
        if is_png:
            w, h = struct.unpack_from(">II", blob, 16)
        samp = None
        if "sampler" in tex:
            s = samplers[tex["sampler"]]
            samp = {k: v for k, v in s.items()}
        row = {
            "texture": ti,
            "source_image": src,
            "mimeType": mime,
            "png_bytes": len(blob),
            "decoded_wxh": [w, h],
            "rgba_bytes": (w * h * 4) if w else None,
            "sampler": samp,
            "used_by_materials": [mi for mi, t in mat_tex.items() if t == ti],
        }
        out_rows.append(row)
        print(f"texture[{ti}] -> image[{src}]: {mime}, {len(blob)} PNG bytes, "
              f"decoded {w}x{h} = {w * h * 4} RGBA bytes, "
              f"sampler={samp or '(default REPEAT/REPEAT LINEAR)'}"
              + (f", materials {row['used_by_materials']}"))
        if args.png_dir:
            p = os.path.join(args.png_dir, f"tex_{ti}.png")
            with open(p, "wb") as f:
                f.write(blob)
            # PIL independent decode check (dimensions + mode)
            im = Image.open(io.BytesIO(blob))
            assert im.size == (w, h), f"PIL size {im.size} != IHDR {w}x{h}"
            print(f"    -> {p} (PIL: {im.format} {im.size} {im.mode})")

    total_png = sum(r["png_bytes"] for r in out_rows)
    total_rgba = sum(r["rgba_bytes"] for r in out_rows if r["rgba_bytes"])
    total_rgb565 = sum((r["decoded_wxh"][0] * r["decoded_wxh"][1] * 2)
                      for r in out_rows if r["rgba_bytes"])
    print(f"TOTAL: {len(out_rows)} textures, {total_png} embedded PNG bytes, "
          f"{total_rgba} decoded RGBA bytes, {total_rgb565} as RGB565")
    if args.json:
        json.dump({
            "textures": out_rows,
            "total_png_bytes": total_png,
            "total_rgba_bytes": total_rgba,
            "total_rgb565_bytes": total_rgb565,
        }, open(args.json, "w"), indent=1)
        print(f"JSON -> {args.json}")


if __name__ == "__main__":
    main()
