#!/usr/bin/env python3
"""gen_fuzz_glbs.py — hostile-asset GLB generator for the wp_render fuzz
matrix (see scripts/wp_render/run_fuzz.py and wp_fuzz_harness.c).

Emits one directory per case into --out, each containing a `room.glb`
that the fuzz harness loads into its ASan-guarded blob buffer (the same
bytes the on-target CMake EMBED_FILES / `ld -r -b binary` step would
link in). Every case is a deliberately malformed glTF 2.0 GLB:

  a1/a2  cyclic node hierarchy A->B->A / self-loop A->A
  b1     NaN POSITION floats (>512 faces -> qsort cap path too)
  b2     +Inf POSITION floats
  b3     NaN COLOR_0 values
  b4     baseColorFactor 1e30 (huge float -> rgb565 cast)
  b5     huge-but-finite UVs (1e30) on a textured prim
  b6     vertices at +-1e20 with the look-at INSIDE the bounds
         (scene fit must not engage -> fixed-point overflow risk)
  c1     1200-node chain (over the WP_SEEN_MAX=1024 seen-guard cap)
  c2     cycle placed BEYOND the 1024-node seen cap (cap bypass)
  c3     multi-parent DAG past the seen cap (cgltf rejects at parse)
  d1     0-vertex POSITION accessor
  d2     scene with only empty group nodes
  d3     primitive with TEXCOORD_0 but no POSITION
  d4     empty scene array
  e1     texture but no TEXCOORD_0 (defined fallback expected)
  e2     texture bound to texcoord set 1 (unsupported -> fallback)
  f1     truncated PNG (IDAT cut)
  f2     corrupt IHDR (bit depth 99)
  f3     zero-dimension PNG (IHDR 0 x 0)
  f4     PNG with IHDR only (no IDAT, no IEND)
  g1     image bufferView byteOffset near the end of BIN, size beyond
  g2     image bufferView byteLength beyond the BIN chunk
  g3     POSITION accessor byteOffset beyond the BIN chunk
  h1     indices with a value out of range of POSITION count
  h2     indices accessor count vs truncated bufferView (view at the
         very end of the BIN chunk so the read overruns the blob)
  i1     all-degenerate (zero-area) triangles
  i2     degenerate + normal triangles mixed
  j_rep/j_cla/j_mir  wrap-boundary quads (REPEAT / CLAMP_TO_EDGE /
         MIRRORED_REPEAT) with a 4x1 texture and u sweeping 0.9..2.1
  k512   exactly 512 triangles (cap boundary, no selection)
  k513   513 triangles (over-cap selection path)
  l1     TEXCOORD_0 count < POSITION count (short UV view at the end
         of the BIN chunk so the over-read runs off the blob)
  l2     TEXCOORD_0 componentType UNSIGNED_BYTE
  l3     TEXCOORD_0 type SCALAR
  l4     COLOR_0 type VEC2
  l5     POSITION type VEC2
  m1     random garbage bytes
  m2     truncated real room.glb
  m3     valid GLB header with corrupt JSON chunk
  n1     one vertex exactly at the t=0 eye position (view z == 0,
         behind the near plane: clip path)
  n2     one triangle edge exactly ON the near plane (view z ==
         WP_NEAR: the t == 0 clip-lerp boundary)
  n3     textured quad straddling the near plane at t=0 (verts V1/V2 at
         view depth 0.936, V3/V4 at -0.0085 < WP_NEAR): the clip must
         keep the in-front part as a screen band (run_fuzz.py predicts
         its width) — the m5 mutation class ("drop the whole triangle
         at the near plane", the historical black-holes bug) empties it
  p1     valid 524289x1 PNG texture (>2MB decoded RGBA, extreme
         aspect — the D1 crash probe): the downsample factor must clamp
         to the short side so no output side is 0; texture served as a
         1-pixel-tall cache, textured fill in the predicted color
  p2     the transposed D1 variant: valid 1x524289 PNG
  p3     valid 1024x1024 PNG (normal aspect): f=4 box downsample to
         256x256 — locks the cap's intended path (the clamp must not
         over-reduce ordinary aspects)
  j_wrap_t_repeat/j_wrap_t_clamp/j_wrap_t_mirror
         v-axis wrap-boundary quads (REPEAT / CLAMP_TO_EDGE /
         MIRRORED_REPEAT) with a 1x4 texture and v sweeping 0.9..2.1
         along y — the v-axis twin of the j_wrap u-axis cases (band
         edges predicted column-wise by run_fuzz.py)
  j_wrap_st_mix
         wrapS=MIRRORED_REPEAT + wrapT=CLAMP_TO_EDGE on a 4x4 texture
         with BOTH u and v swept 0.9..2.1 — mixed wrapS/wrapT bit
         packing, row+column predictions (a swapped ws/wt bit flips
         both)

Hand-computed wrap expectations (used by run_fuzz.py):
  quad x=0.4, y 0.42..0.86, z -0.25..0.25, u linear in z from 0.9
  (z=-0.25) to 2.1 (z=+0.25), v = 0.5, texture 4x1 (texels
  T0=(255,0,0), T1=(0,255,0), T2=(0,0,255), T3=(255,255,0)).
  REPEAT  : texel(u) = floor(frac(u)*4) -> bands 3,0,1,2,3,0 with
            boundaries at u = 1.0, 1.25, 1.5, 1.75, 2.0
  MIRROR  : texel(u) = mirrored map      -> bands 3,2,1,0 with
            boundaries at u = 1.25, 1.5, 1.75
  CLAMP   : texel(u) = clamped map        -> single band 3
  (u grows towards +z; screen x for each boundary is predicted by the
  independent pinhole projection in run_fuzz.py.)

The v-axis twins (j_wrap_t_*, 1x4 texture, v swept 0.9..2.1 along
world y 0.34..0.96, u = 0.5) predict the same band arithmetic down the
screen COLUMN: REPEAT 3,0,1,2,3,0 / MIRROR 3,2,1,0 / CLAMP single band 3
(v grows towards screen-UP). j_wrap_st_mix predicts both axes at once
through the 4x4 texel table.

SPDX-License-Identifier: GPL-3.0
"""

import argparse
import json
import math
import os
import random
import struct
import zlib


# ---- minimal PNG writer (RGB8, no external deps) ------------------------

def png_bytes(w, h, pix):
    """pix: list of (r,g,b), row-major, len == w*h."""
    raw = b"".join(b"\x00" + b"".join(bytes(p) for p in pix[y * w:(y + 1) * w])
                   for y in range(h))

    def chunk(tag, data):
        c = struct.pack(">I", len(data)) + tag + data
        return c + struct.pack(">I", zlib.crc32(tag + data) & 0xFFFFFFFF)

    ihdr = struct.pack(">IIBBBBB", w, h, 8, 2, 0, 0, 0)  # 8-bit RGB
    return (b"\x89PNG\r\n\x1a\n" + chunk(b"IHDR", ihdr) +
            chunk(b"IDAT", zlib.compress(raw, 9)) + chunk(b"IEND", b""))


def png_corrupt_ihdr(png):
    """Flip the IHDR bit-depth byte to 99 (invalid)."""
    off = 8 + 4 + 4 + 8  # sig + len + tag + w,h
    b = bytearray(png)
    b[off] = 99
    return bytes(b)


def png_zero_dim(png, w, h):
    """Rewrite the IHDR dimensions (CRC not checked by stb)."""
    b = bytearray(png)
    struct.pack_into(">II", b, 8 + 8, w, h)
    return bytes(b)


def png_ihdr_only(png):
    """Keep signature + IHDR chunk, drop everything else."""
    return png[:8 + 8 + 13 + 4]


def png_bytes_const(w, h, rgb):
    """Constant-color RGB PNG of ARBITRARY size — w*h*4 may exceed the
    renderer's 2 MB decoded-RGBA cap (the D1 probes). zlib handles the
    constant rows, so even a 524289-texel side stays a few KB."""
    raw = (b"\x00" + bytes(rgb) * w) * h

    def chunk(tag, data):
        c = struct.pack(">I", len(data)) + tag + data
        return c + struct.pack(">I", zlib.crc32(tag + data) & 0xFFFFFFFF)

    ihdr = struct.pack(">IIBBBBB", w, h, 8, 2, 0, 0, 0)  # 8-bit RGB
    return (b"\x89PNG\r\n\x1a\n" + chunk(b"IHDR", ihdr) +
            chunk(b"IDAT", zlib.compress(raw, 9)) + chunk(b"IEND", b""))


# ---- GLB writer ----------------------------------------------------------

def glb(json_obj, bin_data):
    j = json.dumps(json_obj, separators=(",", ":")).encode()
    while len(j) % 4:
        j += b" "
    b = bin_data
    while len(b) % 4:
        b += b"\x00"
    total = 12 + 8 + len(j) + 8 + len(b)
    return (struct.pack("<III", 0x46546C67, 2, total) +
            struct.pack("<II", len(j), 0x4E4F534A) + j +
            struct.pack("<II", len(b), 0x004E4942) + b)


def f32(seq):
    return b"".join(struct.pack("<f", v) for v in seq)


def u16(seq):
    return b"".join(struct.pack("<H", v) for v in seq)


# 4 distinct texels for the wrap tests: red, green, blue, yellow
WRAP_TEXELS = [(255, 0, 0), (0, 255, 0), (0, 0, 255), (255, 255, 0)]
WRAP_PNG = png_bytes(4, 1, WRAP_TEXELS)
# v-axis twin: 1x4 strip (texel row i = WRAP_TEXELS[i], sampled by v)
WRAP_PNG_V = png_bytes(1, 4, WRAP_TEXELS)
# mixed-mode 4x4: MIX_TEXELS[x][y] — the row reveals wrapS (x), the
# column wrapT (y); 16 distinct RGB565 colors after the shade multiply
MIX_TEXELS = [[(255 * x // 3, 255 * y // 3, 0) for y in range(4)]
             for x in range(4)]
MIX_PNG = png_bytes(4, 4, [MIX_TEXELS[x][y] for y in range(4)
                           for x in range(4)])
# D1 probes: constant-color textures whose DECODED RGBA exceeds the
# renderer's 2 MB cap (2097152 bytes). 524289*1*4 = 2097156 > cap; the
# transposed twin shares the arithmetic. 1024x1024 (4 MB) is the
# normal-aspect cap hit: f=4 -> 256x256.
BIG_TEXEL = (255, 136, 0)
P1_PNG = png_bytes_const(524289, 1, BIG_TEXEL)
P2_PNG = png_bytes_const(1, 524289, BIG_TEXEL)
P3_PNG = png_bytes_const(1024, 1024, BIG_TEXEL)
# near-straddle case: constant-color square (the fill samples texels
# but the color stays uniform, so the prediction stays exact)
N3_PNG = png_bytes_const(4, 4, BIG_TEXEL)

# glTF sampler wrap modes
REPEAT = 10497
CLAMP_TO_EDGE = 33071
MIRRORED_REPEAT = 33648


class B:  # tiny BIN-chunk builder
    def __init__(self):
        self.buf = b""
        self.views = []  # (offset, length), in append order

    def add(self, data):
        off = len(self.buf)
        self.buf += data
        while len(self.buf) % 4:
            self.buf += b"\x00"
        return off, len(data)


def acc(b, data, comp, count, typ, offset=0):
    """Append data to the BIN and return an accessor dict for it."""
    off, ln = b.add(data)
    return {"bufferView": None, "byteOffset": offset,
            "componentType": comp, "count": count, "type": typ,
            "_data": (off, ln)}


def assemble(b, doc, mutate=None):
    """Materialize bufferViews (accessor views first, then any views the
    case appended manually via b.views), run an optional last-second
    JSON mutation, and emit the GLB."""
    views = []
    for a in doc.get("accessors", []):
        if "_data" in a:
            off, ln = a.pop("_data")
            views.append((off, ln))
            a["bufferView"] = len(views) - 1
    views += b.views
    doc["bufferViews"] = [{"buffer": 0, "byteOffset": o, "byteLength": l}
                           for o, l in views]
    doc["buffers"] = [{"byteLength": len(b.buf)}]
    if mutate:
        mutate(doc, b)
    return glb(doc, b.buf)


def _json_of(g):
    jlen = struct.unpack("<I", g[12:16])[0]
    off = 12 + 8 + jlen + 8
    blen = struct.unpack("<I", g[off - 8:off - 4])[0]
    return json.loads(g[20:20 + jlen]), g[off:off + blen]


def mutate_view(g, view_idx, **kw):
    """Rebuild an already-assembled GLB with a bufferView field changed."""
    doc, bin_data = _json_of(g)
    doc["bufferViews"][view_idx].update(kw)
    return glb(doc, bin_data)


def mutate_accessor(g, idx, **kw):
    """Rebuild an already-assembled GLB with an accessor field changed."""
    doc, bin_data = _json_of(g)
    doc["accessors"][idx].update(kw)
    return glb(doc, bin_data)


# ---- geometry helpers ----------------------------------------------------

QUAD_TRI = [  # x=0.4 plane facing +X (towards the t=0 camera), CCW from +X
    (0.40, 0.42, -0.25), (0.40, 0.86, -0.25), (0.40, 0.86, 0.25),
    (0.40, 0.42, -0.25), (0.40, 0.86, 0.25), (0.40, 0.42, 0.25),
]
QUAD_POS = f32([c for v in QUAD_TRI for c in v])


def wrap_quad(u0, u1):
    """6 verts (non-indexed), u swept u0..u1 along z -0.25..+0.25."""
    verts, uvs = [], []
    zs = [-0.25, -0.25, 0.25, -0.25, 0.25, 0.25]
    ys = [0.42, 0.86, 0.86, 0.42, 0.86, 0.42]
    for z, y in zip(zs, ys):
        verts += [0.40, y, z]
        uvs += [u0 + (u1 - u0) * ((z + 0.25) / 0.5), 0.5]
    return f32(verts), f32(uvs)


# v-swept quad frame: taller on screen (~33 rows) than the u-quad's y
# range so every v band is >= 2 px (the 1-px sliver trim in run_fuzz.py
# must not eat a real band at either end of the sweep).
VQ_Y0, VQ_Y1 = 0.34, 0.96


def wrap_quad_v(v0, v1):
    """6 verts (non-indexed), v swept v0..v1 along y VQ_Y0..VQ_Y1,
    u = 0.5 — the wrap_quad geometry with the sweep axis swapped (the
    two triangles keep the u-quad's CCW-from-+X winding)."""
    verts, uvs = [], []
    zs = [-0.25, -0.25, 0.25, -0.25, 0.25, 0.25]
    ys = [VQ_Y0, VQ_Y1, VQ_Y1, VQ_Y0, VQ_Y1, VQ_Y0]
    for z, y in zip(zs, ys):
        verts += [0.40, y, z]
        uvs += [0.5, v0 + (v1 - v0) * ((y - VQ_Y0) / (VQ_Y1 - VQ_Y0))]
    return f32(verts), f32(uvs)


def wrap_quad_uv(u0, u1, v0, v1):
    """6 verts (non-indexed), u swept along z AND v swept along y (the
    mixed wrapS/wrapT quad: both wrap modes visible in one render)."""
    verts, uvs = [], []
    zs = [-0.25, -0.25, 0.25, -0.25, 0.25, 0.25]
    ys = [VQ_Y0, VQ_Y1, VQ_Y1, VQ_Y0, VQ_Y1, VQ_Y0]
    for z, y in zip(zs, ys):
        verts += [0.40, y, z]
        uvs += [u0 + (u1 - u0) * ((z + 0.25) / 0.5),
                v0 + (v1 - v0) * ((y - VQ_Y0) / (VQ_Y1 - VQ_Y0))]
    return f32(verts), f32(uvs)


def tri_soup(n):
    """n small triangles scattered on the x=0.4 wall (all near-frame)."""
    pos = []
    for i in range(n):
        cy = 0.32 + 0.56 * ((i * 37) % 97) / 97.0
        cz = -0.38 + 0.76 * ((i * 53) % 91) / 91.0
        s = 0.04 + 0.03 * ((i * 29) % 13) / 13.0
        pos += [0.40, cy, cz, 0.40, cy + s, cz, 0.40, cy, cz + s]
    return f32(pos)


def base_doc():
    return {"asset": {"version": "2.0"}, "scene": 0,
            "scenes": [{"nodes": [0]}]}


def textured_quad_glb(u0=0.1, u1=0.9, wrap_s=REPEAT, wrap_t=REPEAT,
                      tex=WRAP_PNG, mutate=None, geom=None):
    """One textured quad (POSITION + TEXCOORD_0 + material/texture).
    geom=(pos_bytes, uv_bytes) overrides the default u-swept quad
    geometry (the v-swept / both-swept / near-straddle variants)."""
    b = B()
    doc = base_doc()
    pos, uvd = geom if geom is not None else wrap_quad(u0, u1)
    pa = acc(b, pos, 5126, 6, "VEC3")
    ua = acc(b, uvd, 5126, 6, "VEC2")
    off, ln = b.add(tex if isinstance(tex, bytes) else WRAP_PNG)
    b.views.append((off, ln))       # image view = after the accessor views
    doc.update({
        "meshes": [{"primitives": [{"attributes": {"POSITION": 0,
                                                   "TEXCOORD_0": 1},
                                     "material": 0}]}],
        "materials": [{"pbrMetallicRoughness": {"baseColorTexture":
                                                {"index": 0}}}],
        "textures": [{"source": 0, "sampler": 0}],
        "samplers": [{"wrapS": wrap_s, "wrapT": wrap_t,
                      "magFilter": 9728, "minFilter": 9728}],
        "images": [{"bufferView": 2, "mimeType": "image/png"}],
        "accessors": [pa, ua],
        "nodes": [{"mesh": 0}],
    })
    return assemble(b, doc, mutate)


def plain_pos_glb(pos_bytes, nverts, extra_attrs=None):
    """One untextured mesh, POSITION only (+ optional extra attrs)."""
    b = B()
    doc = base_doc()
    pa = acc(b, pos_bytes, 5126, nverts, "VEC3")
    attrs = {"POSITION": 0}
    accs = [pa]
    if extra_attrs:
        for typ, comp, cnt, data in extra_attrs:
            a = acc(b, data, comp, cnt, typ)
            attrs["COLOR_0" if typ == "VEC3" or typ == "VEC2" else typ] = \
                len(accs)
            accs.append(a)
    doc.update({
        "meshes": [{"primitives": [{"attributes": attrs}]}],
        "accessors": accs,
        "nodes": [{"mesh": 0}],
    })
    return assemble(b, doc)


# ---- case builders -------------------------------------------------------

def build_a1():  # A -> B -> A, mesh on A
    b = B()
    doc = base_doc()
    pa = acc(b, QUAD_POS, 5126, 6, "VEC3")
    doc.update({
        "meshes": [{"primitives": [{"attributes": {"POSITION": 0}}]}],
        "accessors": [pa],
        "nodes": [{"mesh": 0, "children": [1]},
                  {"children": [0]}],
    })
    return assemble(b, doc)


def build_a2():  # self-loop A -> A, mesh on A
    b = B()
    doc = base_doc()
    pa = acc(b, QUAD_POS, 5126, 6, "VEC3")
    doc.update({
        "meshes": [{"primitives": [{"attributes": {"POSITION": 0}}]}],
        "accessors": [pa],
        "nodes": [{"mesh": 0, "children": [0]}],
    })
    return assemble(b, doc)


def _poison_soup(nfaces, poison):
    pos = []
    for i in range(nfaces):
        cy = 0.32 + 0.56 * ((i * 37) % 97) / 97.0
        cz = -0.38 + 0.76 * ((i * 53) % 91) / 91.0
        tri = [(0.40, cy, cz), (0.40, cy + 0.05, cz), (0.40, cy, cz + 0.05)]
        for v in range(3):
            p = poison(i, v)
            pos += list(p) if p is not None else list(tri[v])
    return f32(pos)


NAN = float("nan")
INF = float("inf")


def build_b1():  # NaN positions, > 512 faces (qsort cap path)
    return plain_pos_glb(
        _poison_soup(600, lambda i, v: (NAN, NAN, NAN)
                     if (i % 17 == 0 and v == 1) else None), 600 * 3)


def build_b2():  # +Inf positions, > 512 faces
    return plain_pos_glb(
        _poison_soup(600, lambda i, v: (INF, -INF, INF)
                     if (i % 23 == 0 and v == 2) else None), 600 * 3)


def build_b3():  # NaN COLOR_0 on a quad
    return plain_pos_glb(QUAD_POS, 6,
                         extra_attrs=[("VEC3", 5126, 6,
                                       f32([NAN, 0.5, 0.5] * 6))])


def build_b4():  # baseColorFactor 1e30 with a bound texture
    def m(doc, b):
        doc["materials"][0]["pbrMetallicRoughness"]["baseColorFactor"] = \
            [1e30, -1e30, 1e30, 1.0]
    return textured_quad_glb(0.1, 0.9, mutate=m)


def build_b5():  # huge-but-finite UVs (1e30) on a textured quad
    return textured_quad_glb(1e30, -1e30)


def build_b6():  # +-1e20 verts, look-at INSIDE the bounds (no fit)
    pos = f32([
        0.40, 0.42, -0.25, 0.40, 0.86, -0.25, 1e20, 0.6, 0.0,
        0.40, 0.42, -0.25, 1e20, 0.6, 0.0, 0.40, 0.86, 0.25,
        -1e20, -1e20, -1e20, 1e20, -1e20, -1e20, 1e20, 1e20, -1e20,
    ])
    return plain_pos_glb(pos, 9)


def build_c1():  # 1200-node chain, meshes on node 0 and node 1199
    b = B()
    doc = base_doc()
    pa = acc(b, QUAD_POS, 5126, 6, "VEC3")
    nodes = [{"mesh": 0, "children": [1]}]
    for i in range(1, 1200):
        nodes.append({"mesh": 0} if i == 1199 else {"children": [i + 1]})
    doc.update({
        "meshes": [{"primitives": [{"attributes": {"POSITION": 0}}]}],
        "accessors": [pa],
        "nodes": nodes,
    })
    return assemble(b, doc)


def build_c2():  # cycle BEYOND the 1024-node seen cap (cap bypass)
    b = B()
    doc = base_doc()
    pa = acc(b, QUAD_POS, 5126, 6, "VEC3")
    # 1030-node chain 0..1029, then X(1030)->Y(1031)->Z(1032)->X cycle.
    # Mesh on node 0 AND on X: a safe stop still bakes something.
    nodes = [{"mesh": 0, "children": [1]}]
    for i in range(1, 1030):
        nodes.append({"children": [i + 1]})
    nodes[1029]["children"] = [1030]
    nodes.append({"mesh": 0, "children": [1031]})   # X = 1030
    nodes.append({"children": [1032]})              # Y = 1031
    nodes.append({"children": [1030]})              # Z = 1032 -> X (cycle)
    doc.update({
        "meshes": [{"primitives": [{"attributes": {"POSITION": 0}}]}],
        "accessors": [pa],
        "nodes": nodes,
    })
    return assemble(b, doc)


def build_c3():  # multi-parent DAG past the seen cap (parse rejects)
    b = B()
    doc = base_doc()
    pa = acc(b, QUAD_POS, 5126, 6, "VEC3")
    # chain 0..1023 (fills the 1024-slot seen set), then shared-children
    # layers: every node of layer L-1 lists BOTH nodes of layer L.
    nodes = [{"mesh": 0, "children": [1]}]
    for i in range(1, 1023):
        nodes.append({"children": [i + 1]})
    nodes.append({"children": []})                  # node 1023
    prev = [1023]
    for _ in range(26):
        cur = [len(nodes), len(nodes) + 1]
        nodes.append({"children": []})
        nodes.append({"children": []})
        for p in prev:
            nodes[p]["children"] += cur
        prev = cur
    doc.update({
        "meshes": [{"primitives": [{"attributes": {"POSITION": 0}}]}],
        "accessors": [pa],
        "nodes": nodes,
    })
    return assemble(b, doc)


def build_d1():  # POSITION accessor with count 0
    return plain_pos_glb(b"", 0)


def build_d2():  # only empty group nodes
    doc = base_doc()
    doc["nodes"] = [{"children": [1, 2]}, {}, {}]
    return assemble(B(), doc)


def build_d3():  # TEXCOORD_0 but no POSITION
    b = B()
    doc = base_doc()
    ua = acc(b, f32([0.0, 0.0] * 6), 5126, 6, "VEC2")
    off, ln = b.add(WRAP_PNG)
    b.views.append((off, ln))
    doc.update({
        "meshes": [{"primitives": [{"attributes": {"TEXCOORD_0": 0},
                                     "material": 0}]}],
        "materials": [{"pbrMetallicRoughness": {"baseColorTexture":
                                                {"index": 0}}}],
        "textures": [{"source": 0, "sampler": 0}],
        "samplers": [{"wrapS": REPEAT, "wrapT": REPEAT}],
        "images": [{"bufferView": 1, "mimeType": "image/png"}],
        "accessors": [ua],
        "nodes": [{"mesh": 0}],
    })
    return assemble(b, doc)


def build_d4():  # empty scene array
    doc = base_doc()
    doc["scenes"] = [{"nodes": []}]
    doc["nodes"] = []
    doc["meshes"] = []
    doc["accessors"] = []
    return assemble(B(), doc)


def build_e1():  # texture but no TEXCOORD_0 -> flat color fallback
    b = B()
    doc = base_doc()
    pa = acc(b, QUAD_POS, 5126, 6, "VEC3")
    off, ln = b.add(WRAP_PNG)
    b.views.append((off, ln))
    doc.update({
        "meshes": [{"primitives": [{"attributes": {"POSITION": 0},
                                     "material": 0}]}],
        "materials": [{"pbrMetallicRoughness": {
            "baseColorFactor": [0.9, 0.1, 0.4, 1.0],
            "baseColorTexture": {"index": 0}}}],
        "textures": [{"source": 0, "sampler": 0}],
        "samplers": [{"wrapS": REPEAT, "wrapT": REPEAT}],
        "images": [{"bufferView": 1, "mimeType": "image/png"}],
        "accessors": [pa],
        "nodes": [{"mesh": 0}],
    })
    return assemble(b, doc)


def build_e2():  # texture bound to texcoord set 1
    def m(doc, b):
        doc["materials"][0]["pbrMetallicRoughness"]["baseColorTexture"] = \
            {"index": 0, "texCoord": 1}
    return textured_quad_glb(0.1, 0.9, mutate=m)


def build_f1():  # truncated PNG (last 12 bytes cut)
    return textured_quad_glb(tex=WRAP_PNG[:-12])


def build_f2():  # corrupt IHDR (bit depth 99)
    return textured_quad_glb(tex=png_corrupt_ihdr(WRAP_PNG))


def build_f3():  # zero-dimension PNG
    return textured_quad_glb(tex=png_zero_dim(WRAP_PNG, 0, 0))


def build_f4():  # IHDR only, no IDAT/IEND
    return textured_quad_glb(tex=png_ihdr_only(WRAP_PNG))


def build_g1():  # image bufferView offset near the BIN end, size beyond
    g = textured_quad_glb()
    doc, bin_data = _json_of(g)
    v = doc["bufferViews"][2]         # the image view
    v["byteOffset"] = len(bin_data) - 8
    v["byteLength"] = 512
    return glb(doc, bin_data)


def build_g2():  # image bufferView length beyond the BIN chunk
    g = textured_quad_glb()
    doc, bin_data = _json_of(g)
    v = doc["bufferViews"][2]
    v["byteOffset"] = 0
    v["byteLength"] = len(bin_data) * 4
    return glb(doc, bin_data)


def build_g3():  # POSITION accessor byteOffset beyond the BIN chunk
    g = plain_pos_glb(QUAD_POS, 6)
    doc, bin_data = _json_of(g)
    doc["accessors"][0]["byteOffset"] = len(bin_data) - 4
    return glb(doc, bin_data)


def build_h1():  # index value out of range of POSITION count
    b = B()
    doc = base_doc()
    pa = acc(b, QUAD_POS, 5126, 6, "VEC3")
    ia = acc(b, u16([0, 1, 2, 3, 4, 9999]), 5123, 6, "SCALAR")
    doc.update({
        "meshes": [{"primitives": [{"attributes": {"POSITION": 0},
                                     "indices": 1}]}],
        "accessors": [pa, ia],
        "nodes": [{"mesh": 0}],
    })
    return assemble(b, doc)


def build_h2():  # indices count 600, view holds 60 bytes (at BIN end)
    b = B()
    doc = base_doc()
    pa = acc(b, QUAD_POS, 5126, 6, "VEC3")
    # indices view LAST in the BIN: the over-read runs off the blob
    off = len(b.buf)
    data = u16([0, 1, 2, 3, 4, 5] * 10)
    b.buf += data
    b.views.append((off, len(data)))
    doc.update({
        "meshes": [{"primitives": [{"attributes": {"POSITION": 0},
                                     "indices": 1}]}],
        "accessors": [pa, {"bufferView": 1, "byteOffset": 0,
                           "componentType": 5123, "count": 600,
                           "type": "SCALAR"}],
        "nodes": [{"mesh": 0}],
    })
    return assemble(b, doc)


def build_i1():  # all degenerate (zero-area) triangles
    pos = []
    for i in range(4):
        y = 0.4 + 0.1 * i
        z = -0.2 + 0.05 * i
        pos += [0.4, y, z, 0.4, y + 0.1, z + 0.1, 0.4, y + 0.2, z + 0.2]
    return plain_pos_glb(f32(pos), 12)


def build_i2():  # degenerate + normal mix
    pos = list(QUAD_POS[0:9])                          # 1 normal tri
    pos += [0.4, 0.5, 0.0, 0.4, 0.6, 0.1, 0.4, 0.7, 0.2]  # collinear
    pos += list(QUAD_POS[9:18])                        # 1 normal tri
    return plain_pos_glb(f32(pos), 9)


def build_k512():  # exactly 512 triangles (cap boundary)
    return plain_pos_glb(tri_soup(512), 512 * 3)


def build_k513():  # 513 triangles (over-cap selection path)
    return plain_pos_glb(tri_soup(513), 513 * 3)


def build_l1():  # TEXCOORD_0 count < POSITION count (UV view at BIN end)
    b = B()
    doc = base_doc()
    pos, uvd_full = wrap_quad(0.1, 0.9)
    pa = acc(b, pos, 5126, 6, "VEC3")
    # PNG first (view 1), then the SHORT UV view (view 2, 4 elements =
    # 32 bytes) at the very end of the BIN: the bake reads indices 0..5;
    # 4 and 5 run off the blob.
    off_png, ln_png = b.add(WRAP_PNG)
    b.views.append((off_png, ln_png))
    off = len(b.buf)
    b.buf += uvd_full[:32]
    b.views.append((off, 32))
    ua = {"bufferView": 2, "byteOffset": 0, "componentType": 5126,
          "count": 4, "type": "VEC2"}
    doc.update({
        "meshes": [{"primitives": [{"attributes": {"POSITION": 0,
                                                   "TEXCOORD_0": 1},
                                     "material": 0}]}],
        "materials": [{"pbrMetallicRoughness": {"baseColorTexture":
                                                {"index": 0}}}],
        "textures": [{"source": 0, "sampler": 0}],
        "samplers": [{"wrapS": REPEAT, "wrapT": REPEAT}],
        "images": [{"bufferView": 1, "mimeType": "image/png"}],
        "accessors": [pa, ua],
        "nodes": [{"mesh": 0}],
    })
    return assemble(b, doc)


def build_l2():  # TEXCOORD_0 componentType UNSIGNED_BYTE
    b = B()
    doc = base_doc()
    pos, _ = wrap_quad(0.1, 0.9)
    pa = acc(b, pos, 5126, 6, "VEC3")
    ua = acc(b, bytes([10, 200, 60, 40, 120, 0, 255, 255, 90, 90, 170, 170]),
             5121, 6, "VEC2")
    off, ln = b.add(WRAP_PNG)
    b.views.append((off, ln))
    doc.update({
        "meshes": [{"primitives": [{"attributes": {"POSITION": 0,
                                                   "TEXCOORD_0": 1},
                                     "material": 0}]}],
        "materials": [{"pbrMetallicRoughness": {"baseColorTexture":
                                                {"index": 0}}}],
        "textures": [{"source": 0, "sampler": 0}],
        "samplers": [{"wrapS": REPEAT, "wrapT": REPEAT}],
        "images": [{"bufferView": 2, "mimeType": "image/png"}],
        "accessors": [pa, ua],
        "nodes": [{"mesh": 0}],
    })
    return assemble(b, doc)


def build_l3():  # TEXCOORD_0 type SCALAR
    return mutate_accessor(textured_quad_glb(), 1, type="SCALAR")


def build_l4():  # COLOR_0 type VEC2
    return plain_pos_glb(QUAD_POS, 6,
                         extra_attrs=[("VEC2", 5126, 6,
                                       f32([0.9, 0.1] * 6))])


def build_v1():  # COLOR_0 type VEC4 (glTF default encoding, Blender)
    # Per-vertex VEC4 colors (alpha varies and must be IGNORED by the
    # wallpaper path). The rasterizer is FLAT-SHADED: each triangle
    # takes its FIRST vertex's color (gltf_wallpaper.c "flat-shaded
    # triangles", col[i0*3..]), so both triangles of QUAD_TRI paint
    # v0/v3's color. glTF 2.0 §3.7.2.1: the base color is
    # baseColorFactor x COLOR_0 (S57 spec fix — multiply, not replace).
    # v0/v3 = [0, 1, 0.5], factor = [1, 0.5, 1] (pink) ->
    # product [0, 0.5, 0.5] (dark teal, g == b, r == 0 — the relation
    # survives any lambert shade since sh scales all channels). Three
    # distinct failure paints: VEC4 dropped -> factor pink (r == b > g);
    # replace-semantics -> [0, 1, 0.5] (g > b); alpha applied -> darker.
    # run_fuzz.py asserts teal presence + pink/replace-green absence.
    cols = f32([
        0.0, 1.0, 0.5, 0.5,   # v0 teal-green, alpha 0.5 (must be ignored)
        1.0, 0.0, 0.0, 1.0,   # v1 red
        0.0, 0.0, 1.0, 0.25,  # v2 blue, alpha 0.25
        0.0, 1.0, 0.5, 0.5,   # v3 = v0
        0.0, 0.0, 1.0, 0.25,  # v4 = v2
        1.0, 1.0, 1.0, 0.9,   # v5 white
    ])
    b = B()
    doc = base_doc()
    pa = acc(b, QUAD_POS, 5126, 6, "VEC3")
    ca = acc(b, cols, 5126, 6, "VEC4")
    doc.update({
        "meshes": [{"primitives": [{
            "attributes": {"POSITION": 0, "COLOR_0": 1},
            "material": 0,
        }]}],
        "accessors": [pa, ca],
        "materials": [{"pbrMetallicRoughness": {
            "baseColorFactor": [1.0, 0.5, 1.0, 1.0]}}],
        "nodes": [{"mesh": 0}],
    })
    return assemble(b, doc)


def build_l5():  # POSITION type VEC2
    b = B()
    doc = base_doc()
    pa = acc(b, f32([0.4, 0.42] * 6), 5126, 6, "VEC2")
    doc.update({
        "meshes": [{"primitives": [{"attributes": {"POSITION": 0}}]}],
        "accessors": [pa],
        "nodes": [{"mesh": 0}],
    })
    return assemble(b, doc)


def build_m1():  # random garbage
    random.seed(16)
    return bytes(random.getrandbits(8) for _ in range(512))


def build_m2():  # truncated real room.glb
    with open(os.path.join(os.path.dirname(os.path.abspath(__file__)),
                           "../../main/assets/room.glb"), "rb") as f:
        data = f.read()
    return data[:int(len(data) * 0.6)]


def build_m3():  # valid GLB header, corrupt JSON
    j = b"{{{{not json"
    while len(j) % 4:
        j += b" "
    total = 12 + 8 + len(j)
    return (struct.pack("<III", 0x46546C67, 2, total) +
            struct.pack("<II", len(j), 0x4E4F534A) + j)


def build_wrap_case(u0, u1, wrap_s, wrap_t):
    return textured_quad_glb(u0, u1, wrap_s, wrap_t)


def build_wrap_t_case(v0, v1, wrap_s, wrap_t):
    """v-axis wrap quad (u = 0.5 const, v swept along y)."""
    return textured_quad_glb(wrap_s=wrap_s, wrap_t=wrap_t, tex=WRAP_PNG_V,
                             geom=wrap_quad_v(v0, v1))


def build_st_mix():
    """Mixed wrapS=MIRROR / wrapT=CLAMP on the 4x4 texture, both u and
    v swept 0.9..2.1 — exercises the wrap-bit packing with DIFFERENT
    modes per axis (a swapped ws/wt bit flips both predictions)."""
    return textured_quad_glb(wrap_s=MIRRORED_REPEAT, wrap_t=CLAMP_TO_EDGE,
                            tex=MIX_PNG,
                            geom=wrap_quad_uv(0.9, 2.1, 0.9, 2.1))


def build_p1():  # D1 probe: 524289x1 valid PNG, >2MB decoded RGBA
    return textured_quad_glb(tex=P1_PNG)


def build_p2():  # D1 probe, transposed: 1x524289
    return textured_quad_glb(tex=P2_PNG)


def build_p3():  # normal-aspect cap hit: 1024x1024 -> 256x256 (f=4)
    return textured_quad_glb(tex=P3_PNG)


def build_n3():  # near-plane straddle: part of the quad MUST stay visible
    # V1/V2 sit ~0.936 m in front of the t=0 eye, V3/V4 at view depth
    # -0.0085 (behind WP_NEAR=0.05). The near clip must keep the
    # in-front part; the m5 mutation class (drop the whole triangle at
    # the near plane — the historical black-holes bug) empties the
    # frame. run_fuzz.py predicts the visible band width at rows 30/80
    # from an independent Sutherland-Hodgman clip of the same quad.
    v = [(0.10, 1.55, -0.05), (0.10, 1.55, 0.05),
         (1.30, 1.55, 0.05), (1.30, 1.55, -0.05)]
    uv = [(0.0, 0.0), (1.0, 0.0), (1.0, 1.0), (0.0, 1.0)]
    pos, uvs = [], []
    for tri in ((0, 1, 2), (0, 2, 3)):
        for k in tri:
            pos += list(v[k])
            uvs += list(uv[k])
    return textured_quad_glb(tex=N3_PNG, geom=(f32(pos), f32(uvs)))


def build_n1():  # one vertex exactly at the t=0 eye position
    # Tri 1: A=(eye) B,C on the far wall; tri 2: A=(eye) C,D. The eye
    # vertex has view-space z == 0 (behind the near plane) at frame 0 —
    # the clip must handle it; later frames see a normal quad.
    eye = (1.25, 1.60, 0.0)
    pos = list(eye) + [0.4, 0.90, -0.30, 0.4, 0.90, 0.30]
    pos += list(eye) + [0.4, 0.90, 0.30, 0.4, 0.42, 0.00]
    return plain_pos_glb(f32(pos), 6)


def build_n2():  # one edge EXACTLY on the near plane (t = 0 clip lerp)
    # Eye/near/fwd/rgt/up replicate the renderer's t=0 camera constants:
    # every point eye + near*fwd + a*rgt + b*up has view depth exactly
    # WP_NEAR, so the E1-E2 edge sits precisely on the clip plane.
    import math as _m
    ex, ey, ez = 1.25, 1.60, 0.0
    fwd = [-ex, 0.62 - ey, -ez]
    fl = _m.sqrt(sum(v * v for v in fwd))
    fwd = [v / fl for v in fwd]
    rgt = [-fwd[2], 0.0, fwd[0]]
    rl = _m.sqrt(sum(v * v for v in rgt))
    rgt = [v / rl for v in rgt]
    up = [rgt[1] * fwd[2] - rgt[2] * fwd[1],
          rgt[2] * fwd[0] - rgt[0] * fwd[2],
          rgt[0] * fwd[1] - rgt[1] * fwd[0]]
    near = 0.05
    e1 = [ex + near * fwd[0], ey + near * fwd[1], ez + near * fwd[2]]
    e2 = [e1[i] + 0.30 * up[i] for i in range(3)]
    f = [ex + 1.0 * fwd[0] + 0.10 * rgt[0],
         ey + 1.0 * fwd[1] + 0.10 * rgt[1],
         ez + 1.0 * fwd[2] + 0.10 * rgt[2]]
    return plain_pos_glb(f32(list(e1) + list(e2) + list(f)), 3)


# ---- case 52: transform-bearing quad (S22 register A3.1) ------------------
# The u-swept wrap quad (u 0.9..2.1 along z, REPEAT, 4x1 texture) under a
# 3-node chain; the C bake applies cgltf_node_transform_world per mesh
# node, and run_fuzz.py MIRRORS that exact math to predict the rendered
# band row (a transform-blind mirror, a transposed rotation or a
# mis-composed parent chain fails the 1.25 px band-edge check):
#   G (scene root):  translation Q1_GT + rotation Q1_GQ (yaw about Y)
#   P (child of G):  translation Q1_PT            (non-identity parent)
#   C (child of P, mesh): rotation Q1_CQ (pitch about X) + scale Q1_CS
Q1_GT = (0.12, 0.28, -0.05)
Q1_GQ = (math.sin(math.radians(18.0) / 2), 0.0, 0.0,
         math.cos(math.radians(18.0) / 2))
Q1_PT = (0.06, -0.04, 0.03)
Q1_CQ = (0.0, math.sin(math.radians(-9.0) / 2), 0.0,
         math.cos(math.radians(-9.0) / 2))
Q1_CS = (0.90, 0.75, 1.40)


def build_q1():
    """Textured u-swept wrap quad under the Q1 transform chain (G/P/C).
    Geometry + texture identical to j_wrap_repeat; ONLY the node chain
    differs, so the case isolates the transform path."""
    b = B()
    doc = base_doc()
    pos, uvd = wrap_quad(0.9, 2.1)
    pa = acc(b, pos, 5126, 6, "VEC3")
    ua = acc(b, uvd, 5126, 6, "VEC2")
    off, ln = b.add(WRAP_PNG)
    b.views.append((off, ln))       # image view = after the accessor views
    doc.update({
        "meshes": [{"primitives": [{"attributes": {"POSITION": 0,
                                                   "TEXCOORD_0": 1},
                                     "material": 0}]}],
        "materials": [{"pbrMetallicRoughness": {"baseColorTexture":
                                                {"index": 0}}}],
        "textures": [{"source": 0, "sampler": 0}],
        "samplers": [{"wrapS": REPEAT, "wrapT": REPEAT,
                      "magFilter": 9728, "minFilter": 9728}],
        "images": [{"bufferView": 2, "mimeType": "image/png"}],
        "accessors": [pa, ua],
        "nodes": [
            {"translation": list(Q1_GT), "rotation": list(Q1_GQ),
             "children": [1]},
            {"translation": list(Q1_PT), "children": [2]},
            {"rotation": list(Q1_CQ), "scale": list(Q1_CS), "mesh": 0},
        ],
    })
    return assemble(b, doc)


CASES = {
    "a1_cyclic_ab": build_a1,
    "a2_self_loop": build_a2,
    "b1_nan_pos": build_b1,
    "b2_inf_pos": build_b2,
    "b3_nan_color": build_b3,
    "b4_huge_factor": build_b4,
    "b5_huge_uv": build_b5,
    "b6_far_vertex": build_b6,
    "c1_nodes_1200": build_c1,
    "c2_cycle_past_cap": build_c2,
    "c3_dag_blowup": build_c3,
    "d1_zero_verts": build_d1,
    "d2_no_mesh_nodes": build_d2,
    "d3_no_position": build_d3,
    "d4_empty_scene": build_d4,
    "e1_no_texcoord": build_e1,
    "e2_texcoord_set1": build_e2,
    "f1_trunc_png": build_f1,
    "f2_corrupt_ihdr": build_f2,
    "f3_zero_dim_png": build_f3,
    "f4_ihdr_only": build_f4,
    "g1_bv_offset_oor": build_g1,
    "g2_bv_len_oor": build_g2,
    "g3_pos_offset_oor": build_g3,
    "h1_index_oor": build_h1,
    "h2_index_view_short": build_h2,
    "i1_all_degenerate": build_i1,
    "i2_degen_mix": build_i2,
    "j_wrap_repeat": lambda: build_wrap_case(0.9, 2.1, REPEAT, REPEAT),
    "j_wrap_clamp": lambda: build_wrap_case(0.9, 2.1,
                                            CLAMP_TO_EDGE, CLAMP_TO_EDGE),
    "j_wrap_mirror": lambda: build_wrap_case(0.9, 2.1,
                                              MIRRORED_REPEAT,
                                              MIRRORED_REPEAT),
    "k512_exact_cap": build_k512,
    "k513_over_cap": build_k513,
    "l1_uv_count_short": build_l1,
    "l2_uv_ubyte": build_l2,
    "l3_uv_scalar": build_l3,
    "l4_color_vec2": build_l4,
    "v1_vec4_color": build_v1,
    "l5_pos_vec2": build_l5,
    "m1_garbage": build_m1,
    "m2_trunc_glb": build_m2,
    "m3_corrupt_json": build_m3,
    "n1_eye_vertex": build_n1,
    "n2_on_near_plane": build_n2,
    # case 51 (near-plane regression detector, see build_n3)
    "n3_near_straddle": build_n3,
    # cases 44/45/50: the D1 >2MB-RGBA cap probes (extreme aspect wide
    # / extreme aspect tall / normal-aspect f=4 downsample)
    "p1_d1_wide": build_p1,
    "p2_d1_tall": build_p2,
    "p3_norm_downsample": build_p3,
    # cases 46-48: the v-axis wrap twins (1x4 texture, v 0.9..2.1)
    "j_wrap_t_repeat": lambda: build_wrap_t_case(0.9, 2.1, REPEAT, REPEAT),
    "j_wrap_t_clamp": lambda: build_wrap_t_case(0.9, 2.1, REPEAT,
                                                CLAMP_TO_EDGE),
    "j_wrap_t_mirror": lambda: build_wrap_t_case(0.9, 2.1, REPEAT,
                                                 MIRRORED_REPEAT),
    # case 49: mixed wrapS/wrapT combo (4x4 texture, both axes swept)
    "j_wrap_st_mix": build_st_mix,
    # case 52: transform-bearing quad (see the Q1_* block above)
    "q1_node_transform": build_q1,
}


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--out", required=True)
    args = ap.parse_args()
    for name, fn in CASES.items():
        d = os.path.join(args.out, name)
        os.makedirs(d, exist_ok=True)
        data = fn()
        with open(os.path.join(d, "room.glb"), "wb") as f:
            f.write(data)
        print(f"{name}: {len(data)} bytes")


if __name__ == "__main__":
    main()
