#!/usr/bin/env python3
"""verify_render.py — machine verification, PNG export and README
generation for the wp_render host harness output.

Independently re-derives every number from the PPM frames (never
trusting the C side), cross-checks them against stats.json the harness
emitted, runs the documented verification battery (files exist and are
200x120; room frames non-blank: >= 8 distinct colors, 5..98% non-black;
consecutive frames neither identical nor noise; night_standby 100%
black; active_return == frame_0026 byte-identical; every pixel an exact
RGB565 decode), and runs the SEMANTIC ANCHOR: an independent Python
mirror of the bake math (per-face normals + flat lambert from the GLB's
own data, numpy float32 to match the C float math bit-for-bit) — every
color in every frame must be one of the colors the mirror predicts from
the GLB's own data. TEXTURED prims (baseColorTexture) are mirrored too:
the mirror decodes each PNG itself (PIL), converts to the same RGB565
cache, and predicts {texel x (lambert shade x baseColorFactor)} — a
pixel color the mirror cannot predict (e.g. a fallback gray leaking
through where a texture exists) is counted per frame as a LEAK and
fails verification (transitively this also proves the vendored stb
decoder and PIL agree byte-for-byte on every texel the frames sampled).

Then writes PNGs + README.md into the download directory.

Usage (normally via the Makefile):
  python3 verify_render.py --asset room --glb main/assets/room.glb \
      --frames build/frames --stats build/frames/stats.json \
      --log build/harness_room.log --out /home/z/my-project/download/gltf_wallpaper
  python3 verify_render.py --asset su0303 --glb main/assets/su0303.glb \
      --frames build/frames_su0303 --stats build/frames_su0303/stats.json \
      --log build/harness_su0303.log --textures build/su0303_textures.json \
      --out /home/z/my-project/download/gltf_wallpaper_su0303
  python3 verify_render.py --asset scfeff --glb main/assets/scfeff.glb \
      --frames build/frames_scfeff --stats build/frames_scfeff/stats.json \
      --log build/harness_scfeff.log --textures build/scfeff_textures.json \
      --out /home/z/my-project/download/gltf_wallpaper_scfeff
"""
import argparse
import io
import json
import math
import os
import struct
import sys

import numpy as np
from PIL import Image

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from analyze_glb import read_glb  # noqa: E402  (same directory)

W, H = 200, 120
WP_AMBIENT, WP_DIFFUSE = 0.45, 0.55
WP_LIGHT = (0.30, 0.85, 0.42)

check_noleak = None   # set in main: (frame_name -> leak count) for su0303

checks = []


def check(ok, what):
    checks.append((ok, what))
    print(f"{'PASS' if ok else 'FAIL'}: {what}")
    return ok


# ---- PPM ----------------------------------------------------------------

def read_ppm(path):
    raw = open(path, "rb").read()
    ok_hdr = raw.startswith(b"P6\n200 120\n255\n")
    body = raw[15:]
    if len(body) != W * H * 3:
        ok_hdr = False
    img = np.frombuffer(body, dtype=np.uint8).reshape(H, W, 3)
    return ok_hdr, img


def to565(img):
    """(H,W,3) RGB888 -> packed RGB565 uint16 (the frame's true values)."""
    r = (img[:, :, 0].astype(np.uint32) & 0xF8) << 8
    g = (img[:, :, 1].astype(np.uint32) & 0xFC) << 3
    b = img[:, :, 2].astype(np.uint32) >> 3
    return (r | g | b).astype(np.uint16)


def from565(px):
    r5 = (px >> 11) & 0x1F
    g6 = (px >> 5) & 0x3F
    b5 = px & 0x1F
    r8 = (r5 << 3) | (r5 >> 2)
    g8 = (g6 << 2) | (g6 >> 4)
    b8 = (b5 << 3) | (b5 >> 2)
    return r8, g8, b8


# ---- independent bake mirror (numpy float32 == the C float math) --------

def local_matrix_np(node, f32):
    """cgltf_node_transform_local, float32: the node's `matrix` key
    (glTF stores it COLUMN-MAJOR; cgltf memcpy's it — matrix overrides
    TRS per the spec) or the TRS product T*R*S with cgltf's exact
    quaternion layout (scale multiplies each rotation column)."""
    if "matrix" in node:
        return np.array(node["matrix"], dtype=f32)
    tx, ty, tz = (f32(v) for v in node.get("translation", (0, 0, 0)))
    qx, qy, qz, qw = (f32(v) for v in node.get("rotation", (0, 0, 0, 1)))
    sx, sy, sz = (f32(v) for v in node.get("scale", (1, 1, 1)))
    two, one, zero, one_f = f32(2), f32(1), f32(0), f32(1)
    lm = np.empty(16, dtype=f32)
    lm[0] = (one - two * qy * qy - two * qz * qz) * sx
    lm[1] = (two * qx * qy + two * qz * qw) * sx
    lm[2] = (two * qx * qz - two * qy * qw) * sx
    lm[3] = zero
    lm[4] = (two * qx * qy - two * qz * qw) * sy
    lm[5] = (one - two * qx * qx - two * qz * qz) * sy
    lm[6] = (two * qy * qz + two * qx * qw) * sy
    lm[7] = zero
    lm[8] = (two * qx * qz + two * qy * qw) * sz
    lm[9] = (two * qy * qz - two * qx * qw) * sz
    lm[10] = (one - two * qx * qx - two * qy * qy) * sz
    lm[11] = zero
    lm[12], lm[13], lm[14] = tx, ty, tz
    lm[15] = one_f
    return lm


def parent_mul_np(p, l):
    """ONE cgltf_node_transform_world ancestor step (lm = P * L for the
    affine column-major pair): the C loop composes the 3x3 column-by-
    column for i in 0..3 — column 3 IS the translation, so L's
    translation gets P's rotation applied first — then adds P's
    translation. Faithful to the vendored cgltf line by line."""
    out = l.copy()
    for i in range(4):
        l0, l1, l2 = l[i * 4 + 0], l[i * 4 + 1], l[i * 4 + 2]
        out[i * 4 + 0] = l0 * p[0] + l1 * p[4] + l2 * p[8]
        out[i * 4 + 1] = l0 * p[1] + l1 * p[5] + l2 * p[9]
        out[i * 4 + 2] = l0 * p[2] + l1 * p[6] + l2 * p[10]
    out[12] += p[12]
    out[13] += p[13]
    out[14] += p[14]
    return out


def wp_rgb565_np(r, g, b):
    ri = (r.astype(np.float32) * np.float32(255.0) + np.float32(0.5)).astype(np.int32)
    gi = (g.astype(np.float32) * np.float32(255.0) + np.float32(0.5)).astype(np.int32)
    bi = (b.astype(np.float32) * np.float32(255.0) + np.float32(0.5)).astype(np.int32)
    ri = np.clip(ri, 0, 255) & 0xF8
    gi = np.clip(gi, 0, 255) & 0xFC
    bi = np.clip(bi, 0, 255) >> 3
    return ((ri << 8) | (gi << 3) | bi).astype(np.uint16)


def decode_texture_texels(gltf, bin_blob, image_idx):
    """Decode image[image_idx] (embedded PNG bufferView) with PIL and
    return (w, h, texel565 uint16 array) — the same RGB565 cache the C
    bake builds via stb_image (wp_tex_decode)."""
    im = gltf["images"][image_idx]
    if "bufferView" not in im:
        raise SystemExit(f"image {image_idx} is not embedded (no bufferView)")
    assert im.get("mimeType", "image/png") == "image/png", im.get("mimeType")
    bv = gltf["bufferViews"][im["bufferView"]]
    blob = bin_blob[bv.get("byteOffset", 0): bv.get("byteOffset", 0)
                    + bv["byteLength"]]
    rgba = np.array(Image.open(io.BytesIO(blob)).convert("RGBA"))
    r = rgba[:, :, 0].astype(np.uint32)
    g = rgba[:, :, 1].astype(np.uint32)
    b = rgba[:, :, 2].astype(np.uint32)
    t16 = ((r & 0xF8) << 8) | ((g & 0xFC) << 3) | (b >> 3)
    return rgba.shape[1], rgba.shape[0], t16.astype(np.uint16)


def texel_shade_colors(texels, shades, factors):
    """Predict the RGB565 colors of {texel x (shade x factor)} — the C
    fill loop's exact math: expand the RGB565 texel to 8 bits (bit
    replication), multiply per channel by the float32 bake shade,
    round-half-up (+0.5 truncation), quantize back to RGB565."""
    r5 = (texels >> 11) & 0x1F
    g6 = (texels >> 5) & 0x3F
    b5 = texels & 0x1F
    r8 = np.asarray((r5 << 3) | (r5 >> 2), dtype=np.int64).ravel()
    g8 = np.asarray((g6 << 2) | (g6 >> 4), dtype=np.int64).ravel()
    b8 = np.asarray((b5 << 3) | (b5 >> 2), dtype=np.int64).ravel()
    out = set()
    f32 = np.float32
    for sh in shades:                      # float32 lambert shades
        sh = f32(sh)
        shc = [f32(sh * f32(factors[0])),
               f32(sh * f32(factors[1])),
               f32(sh * f32(factors[2]))]
        rr = (r8.astype(f32) * shc[0] + f32(0.5)).astype(np.int32)
        gg = (g8.astype(f32) * shc[1] + f32(0.5)).astype(np.int32)
        bb = (b8.astype(f32) * shc[2] + f32(0.5)).astype(np.int32)
        rr = np.clip(rr, 0, 255)
        gg = np.clip(gg, 0, 255)
        bb = np.clip(bb, 0, 255)
        px = ((rr & 0xF8) << 8) | ((gg & 0xFC) << 3) | (bb >> 3)
        out.update(int(v) for v in np.unique(px))
    return out


def bake_mirror(glb_path):
    """Predict every baked triangle color straight from the GLB, with
    the renderer's own math (flat lambert, float32) but none of its
    code. NODE WORLD TRANSFORMS are applied first — the mirror of the
    C bake's cgltf_node_transform_world + column-major M*v (identity for
    all 3 shipped assets; transform-bearing fuzz case q1 pins the math
    through run_fuzz.py). Textured prims predict {texel x shade x
    baseColorFactor} (texture REPLACES the COLOR_0/factor chain,
    exactly like the C bake); untextured prims keep the COLOR_0 ->
    baseColorFactor -> white chain. Returns (expected color set, face
    count, texture table)."""
    gltf, bin_blob = read_glb(glb_path)
    f32 = np.float32
    L = np.array(WP_LIGHT, dtype=f32)
    L = L / f32(math.sqrt(float(L[0] * L[0] + L[1] * L[1] + L[2] * L[2])))
    expected = set()
    n_faces = 0
    tex_cache = {}          # image index -> (w, h, texels)
    tex_table = {}          # image index -> {w,h,texels,distinct,users}

    def elems(acc, dtype=None):
        bv = gltf["bufferViews"][acc["bufferView"]]
        base = bv.get("byteOffset", 0) + acc.get("byteOffset", 0)
        n = {"SCALAR": 1, "VEC2": 2, "VEC3": 3, "VEC4": 4}[acc["type"]]
        dt = dtype or {5120: "<i1", 5121: "<u1", 5122: "<i2", 5123: "<u2",
                       5124: "<i4", 5125: "<u4", 5126: "<f4"}[acc["componentType"]]
        data = bin_blob[base: base + acc["count"] * n * np.dtype(dt).itemsize]
        return np.frombuffer(data, dtype=dt).reshape(-1, n)

    def walk(ni, ancestors):
        nonlocal n_faces
        node = gltf["nodes"][ni]
        # world matrix == cgltf_node_transform_world(node): local(node)
        # composed with each ANCESTOR's local on the left, node ->
        # parent -> ... -> root (the C bake calls it per mesh node).
        m = local_matrix_np(node, f32)
        for anc in reversed(ancestors):
            m = parent_mul_np(
                local_matrix_np(gltf["nodes"][anc], f32), m)
        if "mesh" in node:
            for pr in gltf["meshes"][node["mesh"]]["primitives"]:
                attrs = pr["attributes"]
                if "POSITION" not in attrs:
                    continue
                pos = elems(gltf["accessors"][attrs["POSITION"]])
                # the C bake's column-major M*v (gltf_wallpaper.c pass 2;
                # identity matrix == bit-exact passthrough, so the 3
                # shipped identity-transform assets are unaffected)
                px, py, pz = pos[:, 0], pos[:, 1], pos[:, 2]
                pos = np.stack((
                    m[0] * px + m[4] * py + m[8] * pz + m[12],
                    m[1] * px + m[5] * py + m[9] * pz + m[13],
                    m[2] * px + m[6] * py + m[10] * pz + m[14],
                ), axis=1).astype(f32)
                idx_acc = gltf["accessors"][pr["indices"]] if "indices" in pr else None
                if idx_acc is None:
                    idx = np.arange(len(pos) * 3, dtype=np.int64).reshape(-1, 3)
                else:
                    idx = elems(idx_acc).astype(np.int64).reshape(-1, 3)
                mat = gltf.get("materials", [None] * 99)[pr["material"]] \
                    if pr.get("material") is not None else None
                em = bool(mat and mat.get("emissiveFactor") and
                          max(mat["emissiveFactor"][:3]) > 0.01)

                a = pos[idx[:, 0]]
                b = pos[idx[:, 1]]
                c = pos[idx[:, 2]]
                e1, e2 = b - a, c - a
                n = np.cross(e1, e2)
                ln = np.sqrt((n * n).sum(axis=1)).astype(f32)
                ln[ln < 1e-12] = np.float32(1e12)
                n = n / ln[:, None]
                lam = (n * L).sum(axis=1)
                lam = np.where(lam < 0, np.float32(0), lam).astype(f32)
                sh = np.float32(WP_AMBIENT) + np.float32(WP_DIFFUSE) * lam
                if em:
                    sh = np.ones(len(idx), dtype=f32)

                # Textured binding (mirrors wp_bind_texture): the
                # material's baseColorTexture with TEXCOORD_0 present.
                tv = None
                if mat and mat.get("pbrMetallicRoughness", {}).get(
                        "baseColorTexture"):
                    tv = mat["pbrMetallicRoughness"]["baseColorTexture"]
                bound = tv is not None and tv.get("index") is not None and \
                    "TEXCOORD_0" in attrs and tv.get("texcoord", 0) == 0
                if bound:
                    tex_i = gltf["textures"][tv["index"]]["source"]
                    im = gltf["images"][tex_i]
                    bound = "bufferView" in im and \
                        im.get("mimeType", "image/png") == "image/png"
                if bound:
                    if tex_i not in tex_cache:
                        tex_cache[tex_i] = decode_texture_texels(
                            gltf, bin_blob, tex_i)
                        w, h, t = tex_cache[tex_i]
                        tex_table[tex_i] = {
                            "w": int(w), "h": int(h),
                            "distinct_texel_colors":
                                int(len(np.unique(t)))}
                    factors = mat.get("pbrMetallicRoughness", {}).get(
                        "baseColorFactor", [1, 1, 1])[:3]
                    factors = [min(max(float(f), 0.0), 1.0) for f in factors]
                    for sh_val in np.unique(sh):
                        expected.update(texel_shade_colors(
                            tex_cache[tex_i][2], [float(sh_val)], factors))
                    tex_table[tex_i]["users"] = \
                        tex_table[tex_i].get("users", 0) + 1
                else:
                    # Untextured chain: COLOR_0, else baseColorFactor,
                    # else white (the existing mirror math).
                    ca = attrs.get("COLOR_0")
                    if ca is not None:
                        col = elems(gltf["accessors"][ca])
                        if col.shape[1] >= 3:
                            col = col[:, :3]
                        else:
                            col = None
                    else:
                        col = None
                    if col is None:
                        if mat and mat.get("pbrMetallicRoughness", {}).get(
                                "baseColorFactor"):
                            base = np.array(
                                mat["pbrMetallicRoughness"]
                                ["baseColorFactor"][:3], dtype=f32)
                        else:
                            base = np.ones(3, dtype=f32)
                        col = np.tile(base, (len(pos), 1))
                    cols = col[idx[:, 0]].astype(f32) * sh[:, None]
                    for cc in wp_rgb565_np(cols[:, 0], cols[:, 1], cols[:, 2]):
                        expected.add(int(cc))
                n_faces += len(idx)
        for ch in node.get("children", []):
                walk(ch, ancestors + (ni,))

    for ni in gltf["scenes"][gltf.get("scene", 0)]["nodes"]:
        walk(ni, ())
    return expected, n_faces, tex_table


# ---- main ----------------------------------------------------------------

def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--asset", required=True,
                    choices=["room", "su0303", "scfeff"])
    ap.add_argument("--glb", required=True)
    ap.add_argument("--frames", required=True)
    ap.add_argument("--stats", required=True)
    ap.add_argument("--log", default=None)
    ap.add_argument("--textures", default=None,
                    help="extract_textures.py JSON inventory (su0303; "
                         "merged into analysis.json + README texture "
                         "table)")
    ap.add_argument("--out", required=True)
    args = ap.parse_args()

    st = json.load(open(args.stats))

    # psram_peak (audit A2.2): the harness's peak live heap_caps_malloc
    # (bake's transient stb decode buffers + parse arrays + texture
    # cache + framebuffer) must stay under the 8 MB octal-PSRAM budget
    # of the smallest target (s3hw N16R8); the p4 N32R32 target has 4x
    # headroom by construction.
    PEAK_LIMIT = 8 * 1024 * 1024
    peak = st.get("psram_peak_bytes", 0)
    check(0 < peak < PEAK_LIMIT,
          f"psram peak {peak:,} bytes < {PEAK_LIMIT:,} (8 MB s3hw budget; "
          f"p4 32 MB PSRAM has 4x headroom by construction)")

    names = [f"frame_{i:04d}" for i in range(40)] + \
            ["night_standby", "active_return"]
    frames = {}
    for n in names:
        path = os.path.join(args.frames, n + ".ppm")
        if not check(os.path.isfile(path) and os.path.getsize(path) > 0,
                     f"{n}.ppm exists, > 0 bytes"):
            return 1
        ok_hdr, img = read_ppm(path)
        if not check(ok_hdr, f"{n}.ppm is exactly 200x120 P6"):
            return 1
        frames[n] = to565(img)

    # every pixel an exact RGB565 decode
    exact = True
    for n in names:
        px = frames[n]
        r8, g8, b8 = from565(px)
        img = np.stack([r8, g8, b8], axis=2)
        exact &= bool((to565(img) == px).all())
    check(exact, "every pixel of every frame is an exact RGB565 decode")

    # cross-check C-side stats vs independent recount
    mism = 0
    prev = None
    for row in st["frames"]:
        n = row["name"].replace(".ppm", "")
        px = frames[n].ravel()
        nb = 100.0 * (px != 0).mean()
        dc = len(np.unique(px))
        if abs(nb - row["non_black_pct"]) > 0.01 or dc != row["distinct"]:
            mism += 1
        if row["rendered"] and prev is not None:
            d = np.abs(frames[n].astype(int) - frames[prev].astype(int))
            # recompute on the 8-bit decode (same as C)
            a8 = np.stack(from565(frames[prev]), axis=2)
            b8 = np.stack(from565(frames[n]), axis=2)
            dd = np.abs(a8.astype(int) - b8.astype(int))
            md = dd.mean()
            cp = 100.0 * (dd.sum(axis=2) > 0).mean()
            if abs(md - row["mean_d"]) > 0.01 or abs(cp - row["changed_pct"]) > 0.01:
                mism += 1
        prev = n
    check(mism == 0, "C harness stats match Python recount for all frames")

    # room-frame quality band. SU0303's and SCFEFF's materials are
    # texture-bound: every rendered face samples per-pixel texels x flat
    # lambert shade, so a working texture path must show real palette
    # variance — the old textureless render had 3-5 flat grays; >= 16
    # distinct colors now separates "sampling works" from "fallback
    # grays leaked".
    MIN_COLORS = 16 if args.asset in ("su0303", "scfeff") else 8
    ok = True
    nbs = []
    for i in range(40):
        px = frames[f"frame_{i:04d}"].ravel()
        nb = 100.0 * (px != 0).mean()
        dc = len(np.unique(px))
        nbs.append(nb)
        ok &= dc >= MIN_COLORS and 5.0 <= nb <= 98.0
    check(ok, f"{args.asset} frames: >= {MIN_COLORS} distinct colors, "
          f"non-black 5..98% "
          f"(measured {min(nbs):.1f}%..{max(nbs):.1f}%, avg "
          f"{sum(nbs)/40:.1f}%, {min(len(np.unique(frames[f'frame_{i:04d}'])) for i in range(40))}"
          f"..{max(len(np.unique(frames[f'frame_{i:04d}'])) for i in range(40))} distinct)")

    # consecutive frames: neither identical nor noise
    ok = True
    prof = []
    for i in range(1, 40):
        a8 = np.stack(from565(frames[f"frame_{i-1:04d}"]), axis=2).astype(int)
        b8 = np.stack(from565(frames[f"frame_{i:04d}"]), axis=2).astype(int)
        dd = np.abs(a8 - b8)
        md = dd.sum(axis=2).mean() / 3.0
        cp = 100.0 * (dd.sum(axis=2) > 0).mean()
        prof.append((md, cp))
        ok &= md > 0.0 and 0.0 < cp < 100.0
    mds = [p[0] for p in prof]
    cps = [p[1] for p in prof]
    check(ok, f"consecutive-frame motion sane: mean|d| {min(mds):.2f}..{max(mds):.2f}, "
          f"changed {min(cps):.1f}%..{max(cps):.1f}%")

    # night: 100% black
    npx = frames["night_standby"].ravel()
    check(bool((npx == 0).all()),
          "night_standby frame is 100% black (gated render task, "
          "build_face attaches no image)")

    # active_return == frame_0026
    check(bool((frames["active_return"] == frames["frame_0026"]).all()),
          "active_return(t=13.0s) == frame_0026 byte-identical "
          "(orbit phase continued, not restarted)")

    # semantic anchor: bake mirror (texture-aware)
    expected, n_faces, tex_table = bake_mirror(args.glb)
    expected_arr = np.array(sorted(expected), dtype=np.uint16)
    observed = set()
    for i in range(40):
        colors = set(int(v) for v in np.unique(frames[f"frame_{i:04d}"]))
        observed |= colors
    # black is the background fill, not a baked triangle color
    BLACK = {0}
    observed_nb = observed - BLACK
    check(observed_nb <= expected,
          f"bake-mirror: every frame color is a predicted bake color "
          f"({len(observed_nb)}/{len(expected)} expected colors observed "
          f"across the cycle; mirror ran over {n_faces} faces)")
    per_frame_mirror = []
    leaks = {}
    for i in range(40):
        px = frames[f"frame_{i:04d}"].ravel()
        fcolors = set(int(v) for v in np.unique(px))
        per_frame_mirror.append(len(fcolors & expected))
        # textured-pixel coverage: every NON-BLACK pixel must be a
        # texel x shade (or untextured bake) color the mirror predicts —
        # a fallback flat gray leaking through a texture-bound prim
        # lands outside the predicted set and is counted as a leak.
        leak_n = int(np.count_nonzero((px != 0) &
                                      ~np.isin(px, expected_arr)))
        leaks[f"frame_{i:04d}"] = leak_n
    check(all(v == 0 for v in leaks.values()),
          "textured-pixel coverage: 0 leaked fallback pixels in all 40 "
          f"frames (max {max(leaks.values())}; every non-black pixel is "
          "a mirror-predicted texel x shade color)")
    if args.asset == "room":
        check(len(observed) >= 20,
              "room profile: >= 20/30 expected triangle colors observed "
              f"(got {len(observed)}/{len(expected)})")

    # ---- export PNGs -----------------------------------------------------
    os.makedirs(args.out, exist_ok=True)
    for n in names:
        r8, g8, b8 = from565(frames[n])
        rgb = np.stack([r8, g8, b8], axis=2).astype(np.uint8)
        img = Image.fromarray(rgb, "RGB")
        img.save(os.path.join(args.out, n + ".png"))
        # self-check: the saved file must decode to the exact PPM pixels
        # (guards against a silent writer bug — e.g. PIL < 13 misreads a
        # uint16 buffer passed to fromarray('RGB'))
        reloaded = np.array(Image.open(
            os.path.join(args.out, n + ".png")).convert("RGB"))
        check(np.array_equal(reloaded, rgb),
              f"{n}.png round-trips to the exact PPM pixels")

    # ---- README ----------------------------------------------------------
    def grid(n):
        px = frames[n]
        xs = list(range(12, 200, 25))
        ys = list(range(12, 120, 24))
        lines = []
        for y in ys:
            row = []
            for x in xs:
                r8, g8, b8 = from565(px[y, x])
                row.append(f"{r8:02X}{g8:02X}{b8:02X}")
            lines.append("  ".join(row))
        return lines

    # live-double per-frame stats recomputed here (the json carries the
    # same values at %.3f; the table uses the live doubles)
    def frame_stats_py(n, prev):
        px = frames[n].ravel()
        nb = 100.0 * (px != 0).mean()
        dc = len(np.unique(px))
        if prev is None:
            return nb, dc, None, None
        a8 = np.stack(from565(frames[prev]), axis=2).astype(int)
        b8 = np.stack(from565(frames[n]), axis=2).astype(int)
        dd = np.abs(a8 - b8)
        md = dd.sum(axis=2).mean() / 3.0
        cp = 100.0 * (dd.sum(axis=2) > 0).mean()
        return nb, dc, md, cp

    prev = None
    stats_py = {}
    for row in st["frames"]:
        n = row["name"].replace(".ppm", "")
        stats_py[n] = frame_stats_py(n, prev)
        prev = n

    is_su = args.asset == "su0303"
    is_tex = args.asset in ("su0303", "scfeff")   # texture-bound asset
    table = ["| frame | t (s) | cam angle | cam (x,z) | non-black | "
             "distinct colors | mean|d| vs prev | changed px | "
             "bake-mirror colors |" + (" leaked |" if is_tex else ""),
             "|---|---|---|---|---|---|---|---|---|" + ("---|" if is_tex else "")]
    for row in st["frames"]:
        n = row["name"].replace(".ppm", "")
        i = int(row["name"][6:10]) if n.startswith("frame_") else None
        nb, dc, md, cp = stats_py[n]
        bm = per_frame_mirror[i] if i is not None else 0
        if i is not None:
            t = i * 0.5
            ang = math.degrees(t * 2 * math.pi / 20.0)
            cx = 1.25 * math.cos(math.radians(ang))
            cz = 1.25 * math.sin(math.radians(ang))
            cells = [f"frame_{i:04d}.png", f"{t:.1f}", f"{ang:.0f} deg",
                     f"({cx:+.2f},{cz:+.2f})"]
        elif n == "night_standby":
            cells = ["night_standby.png", "NIGHT_STANDBY (pure black layer)",
                     "", ""]
            bm = 0
        else:
            cells = ["active_return.png", "ACTIVE return, t=13.0 s", "", ""]
            bm = len(set(int(v) for v in np.unique(frames[n])) & expected)
        cells += [f"{nb:.1f}%", f"{dc}",
                  "n/a" if md is None else f"{md:.2f}",
                  "n/a" if cp is None else f"{cp:.1f}%", f"{bm}"]
        if is_tex:
            # night_standby is all black, active_return == frame_0026:
            # neither can leak (0; night has no non-black pixels at all)
            cells += [str(leaks.get(n, 0))]
        table.append("|" + "|".join(f" {c} " if c else " " for c in cells)
                     + "|")

    nbs_min, nbs_max, nbs_avg = min(nbs), max(nbs), sum(nbs) / 40.0
    md_lo, md_hi = min(mds), max(mds)
    cp_lo, cp_hi = min(cps), max(cps)

    # ---- su0303/scfeff texture sections (room README unchanged) ------
    tex_section = ""
    if is_tex:
        inv = {}
        if args.textures and os.path.isfile(args.textures):
            inv = {row["source_image"]: row for row in
                   json.load(open(args.textures))["textures"]}
        tex_rows = ["| tex | image | size | PNG bytes | decoded RGBA | "
                    "RGB565 cache | distinct texels | sampler | prims |",
                    "|---|---|---|---|---|---|---|---|---|"]
        cache_total = 0
        for img_i in sorted(tex_table):
            t = tex_table[img_i]
            iv = inv.get(img_i, {})
            png_b = iv.get("png_bytes", "?")
            sampler = iv.get("sampler") or {}
            ws = {10497: "REPEAT", 33071: "CLAMP", 33648: "MIRROR"}.get(
                sampler.get("wrapS", 10497), "?")
            wt = {10497: "REPEAT", 33071: "CLAMP", 33648: "MIRROR"}.get(
                sampler.get("wrapT", 10497), "?")
            flt = {9728: "NEAREST", 9729: "LINEAR"}.get(
                sampler.get("magFilter", 9729), "?")
            cache_b = t["w"] * t["h"] * 2
            cache_total += cache_b
            tex_rows.append(
                f"| {img_i} | {img_i} | {t['w']}x{t['h']} | {png_b} | "
                f"{t['w'] * t['h'] * 4} | {cache_b} | "
                f"{t['distinct_texel_colors']} | {flt}, {ws}/{wt} | "
                f"{t['users']} |")
        live_kb = (cache_total + 40960 + 49152 + 48000) / 1024.0
        dlo = min(len(np.unique(frames[f'frame_{i:04d}']))
                  for i in range(40))
        dhi = max(len(np.unique(frames[f'frame_{i:04d}']))
                  for i in range(40))
        if is_su:
            tex_section = f"""
## Texture cache (decoded ONCE at bake by stb_image, PSRAM RGB565)

The four material PNGs are decoded once in `gltf_wallpaper_init()`
(main/gltf_tex.c: vendored stb_image v2.34, `STBI_ONLY_PNG`,
PSRAM-first allocations) into an RGB565 texture cache; the rasterizer
samples them per pixel (barycentric UV from the exact int64 edge
accumulators, REPEAT wrap, nearest texel, texel x flat lambert shade).

{chr(10).join(tex_rows)}

- **RAM budget (live, PSRAM-first):** texture cache **{cache_total:,}
  bytes** + baked tris (512 x 80 B) 40,960 + draw scratch (512 x 96 B)
  49,152 + framebuffer 48,000 = **{live_kb:.1f} KB of the 8 MB octal
  PSRAM ({100.0 * live_kb / 8192.0:.1f}%)**, alongside the existing
  bake arrays (all transient parse arrays are freed after the bake;
  stb's decode buffers too). No texture exceeded the 2 MB RGBA cap —
  none was downsampled (the cap keeps a max 256x256 integer
  box-average if one ever does, logged at boot).
- **CPU cost:** the untextured S15 measurement was ~2.5-6 ms/frame on
  the S3 @ 240 MHz; the textured fill adds per covered pixel one
  PSRAM texel read (cache-line friendly, 32 B = 16 RGB565 texels) plus
  ~6 int64->float conversions, 3 multiplies and a RGB565 repack
  (~15-25 cycles on the LX7). SU0303 covers ~10-13% of the 24000-pixel
  frame (~2.4-3.1k px), so the textured overhead is roughly 2.4-3.1k
  x (20 cycles + PSRAM miss ~50-100 ns on a miss) ≈ **2-5 ms/frame**;
  at the wallpaper's fixed 2 fps (500 ms/frame budget) that is well
  within budget (room.glb is untextured: 0 extra).
- **Accuracy notes:** affine (screen-space) UV interpolation — no
  perspective correction (PSX-style mapping, like the geometry itself);
  nearest-neighbor sampling only (the SU0303 samplers declare NEAREST
  anyway; no bilinear on this CPU); alpha ignored (opaque wallpaper
  pass — materials 0/2 are glTF alphaMode BLEND and render their RGB;
  tex_2 is 87.7% pure-transparent black texels, hence the drop in the
  non-black ratio vs the old flat-gray render while distinct colors
  jump 3-5 -> {dlo}-{dhi}).
"""
        else:   # scfeff
            live8 = 100.0 * live_kb / 8192.0
            live32 = 100.0 * live_kb / 32768.0
            cov_lo = nbs_min / 100.0 * 24000
            cov_hi = nbs_max / 100.0 * 24000
            cov_avg = nbs_avg / 100.0 * 24000
            tex_section = f"""
## Texture cache (decoded ONCE at bake by stb_image, PSRAM RGB565)

All nine material PNGs are decoded once in `gltf_wallpaper_init()`
(main/gltf_tex.c: vendored stb_image v2.34, `STBI_ONLY_PNG`,
PSRAM-first allocations) into an RGB565 texture cache; the rasterizer
samples them per pixel (barycentric UV from the exact int64 edge
accumulators, REPEAT wrap, nearest texel, texel x flat lambert shade).

{chr(10).join(tex_rows)}

- **RAM budget (live, PSRAM-first):** texture cache **{cache_total:,}
  bytes** ({live_kb:.0f} KB — 9 textures, 2.29x SU0303's 458,752 B
  cache) + baked tris (512 x 80 B) 40,960 + draw scratch (512 x 96 B)
  49,152 + framebuffer 48,000 = **{live_kb:.1f} KB**:
  **{live8:.1f}% of the 8 MB octal PSRAM (s3hw N16R8)** and
  **{live32:.1f}% of the 32 MB PSRAM (p4 N32R32)**, alongside the
  existing bake arrays (all transient parse arrays are freed after the
  bake; stb's decode buffers too). No texture exceeded the 2 MB RGBA
  cap — none was downsampled (the cap keeps a max 256x256 integer
  box-average if one ever does, logged at boot).
- **CPU cost:** the untextured S15 measurement was ~2.5-6 ms/frame on
  the S3 @ 240 MHz; the textured fill adds per covered pixel one
  PSRAM texel read (cache-line friendly, 32 B = 16 RGB565 texels) plus
  ~6 int64->float conversions, 3 multiplies and a RGB565 repack
  (~15-25 cycles on the LX7). SCFEFF covers {nbs_min:.1f}-{nbs_max:.1f}%
  of the 24000-pixel frame ({cov_lo / 1000:.1f}k-{cov_hi / 1000:.1f}k
  px, avg {cov_avg / 1000:.1f}k — nearly all texture texels are opaque
  here, unlike SU0303's 87.7%-transparent tex_2), so the textured
  overhead at the same per-pixel cost model as SU0303's 2-5 ms at
  2.4-3.1k px (0.8-1.6 us/px incl. worst-case PSRAM misses) is
  roughly **{cov_lo * 0.0008:.0f}-{cov_hi * 0.0016:.0f} ms/frame**;
  at the wallpaper's fixed 2 fps (500 ms/frame budget) that is well
  within budget (room.glb is untextured: 0 extra).
- **Accuracy notes:** affine (screen-space) UV interpolation — no
  perspective correction (PSX-style mapping, like the geometry itself);
  nearest-neighbor sampling only — the SCFEFF samplers declare LINEAR
  (9729) magFilter, this rasterizer samples NEAREST regardless (no
  bilinear on this CPU; documented limit); alpha ignored (opaque
  wallpaper pass — material 2 is glTF alphaMode BLEND and renders its
  RGB; its texture is 90.4% opaque so the non-black ratio tracks the
  geometry coverage closely). Distinct colors run {dlo}-{dhi} per
  frame (the old textureless render had 3-5 flat grays).
"""

    if is_su:
        band = (
            f"- SU0303 frames: distinct colors >= {MIN_COLORS} (measured "
            f"**{min(len(np.unique(frames[f'frame_{i:04d}'])) for i in range(40))}"
            f"..{max(len(np.unique(frames[f'frame_{i:04d}'])) for i in range(40))}"
            f"**, was 3-5 flat grays textureless) and non-black 5..98% "
            f"(measured range: **{nbs_min:.1f}%..{nbs_max:.1f}% non-black, "
            f"avg {nbs_avg:.1f}%**; covered pixels include genuinely BLACK "
            f"texels — tex_2 is 87.7% transparent-black, tex_0 16.9%).")
    elif args.asset == "scfeff":
        band = (
            f"- SCFEFF frames: distinct colors >= {MIN_COLORS} (measured "
            f"**{min(len(np.unique(frames[f'frame_{i:04d}'])) for i in range(40))}"
            f"..{max(len(np.unique(frames[f'frame_{i:04d}'])) for i in range(40))}"
            f"**, was 3-5 flat grays textureless) and non-black 5..98% "
            f"(measured range: **{nbs_min:.1f}%..{nbs_max:.1f}% non-black, "
            f"avg {nbs_avg:.1f}%** — the textures are 90-100% opaque, so "
            f"non-black tracks the geometry coverage; only tex_2 has "
            f"9.6% black texels).")
    else:
        band = (
            f"- Room frames: distinct colors >= 8 and non-black 5..98% "
            f"(measured\n  range: **{nbs_min:.1f}%..{nbs_max:.1f}% non-black, "
            f"avg {nbs_avg:.1f}%**).")
    band_line = band
    # semantic-anchor bullet: the room wording is byte-stable (room
    # README regression); su0303/scfeff document the texture-aware mirror.
    if is_tex:
        anchor_bullet = f"""- Semantic anchor (bake mirror): an independent Python re-computation of
  the bake math (per-face normals + flat lambert from the GLB's own
  data, float32 like the C code; textured prims predict texel x shade
  x baseColorFactor colors, decoding each PNG independently with PIL —
  so every sampled pixel also proves the vendored stb decoder and PIL
  agree on the texel bytes) predicts {len(expected)} texel x shade /
  triangle colors; every color in every frame is one of them, and
  {len(observed)}/{len(expected)} of the expected colors are observed
  somewhere in the cycle. The unobserved ones are faces never VISIBLE
  from the orbiting camera (backface culling + painter's occlusion).
- **Textured-pixel coverage**: every non-black pixel of every frame is
  a MIRROR-PREDICTED texel x shade color — the "leaked" column of the
  table counts pixels that would be fallback flat grays (0 in all 40
  frames, machine-asserted)."""
    else:
        anchor_bullet = f"""- Semantic anchor (bake mirror): an independent Python re-computation of
  the bake math (per-face normals + flat lambert from the GLB's own
  data, float32 like the C code) predicts {len(expected)} triangle
  colors; every color in every frame is one of them, and
  {len(observed)}/{len(expected)} of the expected colors are observed
  somewhere in the cycle. The unobserved ones are faces never VISIBLE
  from the orbiting camera (backface culling + painter's occlusion)."""

    readme = f"""# glTF wallpaper — {args.asset} render proof (host harness)

The software rasterizer in `main/gltf_wallpaper.c` (200x120 RGB565,
fixed-point edge-stepping fill, Sutherland-Hodgman near-plane clip,
painter's sort) renders `{os.path.basename(args.glb)}` — compiled
UNMODIFIED on the host (`scripts/wp_render/`), linked against the real
asset bytes. This directory contains the actual frames plus the machine
verification numbers below.
{tex_section}
## Animation behavior (from the render task, gltf_wp_task)

- **fps:** 2 — the task loops `vTaskDelay(pdMS_TO_TICKS(500))` then
  renders; one frame every 500 ms.
- **Period:** one full camera revolution per **20 s** (angle =
  `esp_timer_get_time() % 20 s`), so **40 frames per revolution**.
- **Camera path:** circular orbit, radius 1.25 m at eye height 1.60 m,
  always looking at the table height (0, 0.62, 0); 68 deg vertical FOV.
- **Mode gating:** renders only while `power_modes_get() ==
  CLOCK_MODE_ACTIVE` AND an lv_image is attached; every other power
  mode keeps the pure black background (ui_clock_face.c `build_face()`
  attaches the image only in ACTIVE).
- **On-target framebuffer flow:** `gltf_wallpaper_step()` fills the
  PSRAM 200x120 RGB565 buffer, the task calls `display_lock();
  lv_obj_invalidate(img); display_unlock()`; the UI's lv_image scales
  it 200x120 -> full panel (nearest-neighbor).

## Timeline (frame -> t, camera angle, stats)

Frames at the task's own cadence: t = 0.0, 0.5, ..., 19.5 s
(frame_0000..frame_0039 = one full revolution), plus the two
mode-change captures. Camera (x, z) at eye height 1.6 m:

{chr(10).join(table)}

## Verification numbers (all checks machine-asserted)

- Every frame file: exists, > 0 bytes, exactly 200x120.
{band_line}
- Consecutive-frame motion: mean|d| {md_lo:.2f}..{md_hi:.2f}, changed
  {cp_lo:.1f}%..{cp_hi:.1f}% — frames are neither identical nor noise.
- night_standby.png: 100% black (render task gated off, no image
  attached).
- active_return.png: byte-identical to frame_0026 (t = 13.0 s) — the
  orbit phase CONTINUES through a mode change, it never restarts.
- Every pixel of every frame is an EXACT RGB565 decode
  (expand(pack(px)) == px), and the C harness's independent stats match
  Python's recount for all 40 frames.
{anchor_bullet}
- The C harness renders into a canary-guarded buffer; the guards around
  the 48000-byte framebuffer were intact after every frame (no
  out-of-range writes). Frame 0 was also rendered through
  `gltf_wallpaper_image_dsc.data` (the exact buffer the UI attaches)
  and byte-compared identical.
- Linked asset byte-identity: the `ld -r -b binary` blob the harness
  links is byte-compared against `{args.glb}` before rendering.
- Host render time: worst {st['timing']['worst_ms']:.2f} ms, avg
  {st['timing']['avg_ms']:.2f} ms per frame (x86-64 gcc -O2; shape
  check only — the on-target cost is dominated by the int64 edge
  stepping{" + the per-pixel texel reads (see the CPU estimate in the "
  "texture section)" if is_su else ", see the CPU estimate in the "
  "repo's prior documentation"}).

## How to regenerate

```bash
cd /home/z/my-project/repos/clock
make -C scripts/wp_render{" ASSET=" + args.asset if args.asset != "room" else ""}   # build + render + verify + publish
# or step by step:
make -C scripts/wp_render wp_render_harness   # compile only
make -C scripts/wp_render{" ASSET=" + args.asset + " " if args.asset != "room" else " "}render     # frames -> build/frames/*.ppm
make -C scripts/wp_render{" ASSET=" + args.asset if args.asset != "room" else ""} verify     # PNGs + README -> this directory
```

The harness compiles the REAL `main/gltf_wallpaper.c` unmodified
(fake-IDF headers: controllable `esp_timer`, `heap_caps_malloc` ->
`malloc` + PSRAM accounting, FreeRTOS task-creation recording, LVGL
stub with the exact LVGL 9.6.0 `lv_image_dsc_t` layout) and links the
REAL GLB via `ld -r -b binary` — the same `_binary_*_glb_*` symbols the
on-target CMake EMBED_FILES step produces (byte-identity of the linked
asset is asserted).

## Appendix: 8x5 sample grid + top-5 colors per frame

"""
    for i in [f"frame_{k:04d}" for k in range(40)] + \
             ["night_standby", "active_return"]:
        readme += f"### {i}\n\n```\nsample grid (x = 12,37,...,187; y = 12,36,...,108), RGB hex:\n"
        for line in grid(i):
            readme += line + "\n"
        readme += "```\n\n"

    with open(os.path.join(args.out, "README.md"), "w") as f:
        if is_tex:
            notes = open(os.path.join(os.path.dirname(
                os.path.abspath(__file__)),
                f"{args.asset}_notes.md")).read()
            readme = readme.replace(
                f"# glTF wallpaper — {args.asset} render proof "
                f"(host harness)\n", notes)
        f.write(readme)

    # su0303/scfeff: keep analysis.json (the analyze_glb.py structure
    # dump, regenerated by the Makefile) fresh with the texture
    # inventory the wallpaper now binds at bake time.
    if is_tex:
        inv = {}
        if args.textures and os.path.isfile(args.textures):
            inv = {row["source_image"]: row for row in
                   json.load(open(args.textures))["textures"]}
        tex_json = []
        cache_total = 0
        for img_i in sorted(tex_table):
            t = tex_table[img_i]
            iv = inv.get(img_i, {})
            cache_b = t["w"] * t["h"] * 2
            cache_total += cache_b
            tex_json.append({
                "image": img_i,
                "wxh": [t["w"], t["h"]],
                "png_bytes": iv.get("png_bytes"),
                "decoded_rgba_bytes": t["w"] * t["h"] * 4,
                "rgb565_cache_bytes": cache_b,
                "distinct_texel_colors": t["distinct_texel_colors"],
                "sampler": iv.get("sampler"),
                "used_by_prims": t["users"],
                "reduced": False,
            })
        apath = os.path.join(args.out, "analysis.json")
        analysis = json.load(open(apath)) if os.path.isfile(apath) else {}
        analysis["textures"] = tex_json
        analysis["texture_cache_rgb565_bytes"] = cache_total
        json.dump(analysis, open(apath, "w"), indent=1)

    n_pass = sum(1 for ok, _ in checks if ok)
    print(f"\n{len(names)} PNGs + README -> {args.out}")
    print(f"{n_pass}/{len(checks)} verification checks passed")
    return 0 if n_pass == len(checks) else 1


if __name__ == "__main__":
    sys.exit(main())
