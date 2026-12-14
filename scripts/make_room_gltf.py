#!/usr/bin/env python3
"""make_room_gltf.py — build main/assets/room.glb (pure python3, no deps).

Generates a GLB 2.0 (JSON + BIN chunks) of a small low-poly game room for
the clock's ACTIVE-mode wallpaper: floor 3x3, back + left walls, table,
chair (seat + back), lamp (stand + emissive shade), rug. Flat vertex
colors (COLOR_0), no textures, CCW winding (glTF front face = CCW seen
from outside), node transforms baked into the vertices so every node in
the file is identity. 9 axis-aligned boxes => exactly 72 verts / 108
triangles, well under the 40 KB budget.

Self-verifies the written file (magic, chunk lengths, accessor counts,
min/max, winding/outward normals) and prints a summary.

Usage: python3 scripts/make_room_gltf.py
"""

import json
import math
import struct
import sys
from pathlib import Path

REPO = Path(__file__).resolve().parent.parent
OUT_PATH = REPO / "main" / "assets" / "room.glb"
MAX_BYTES = 40 * 1024

GLB_MAGIC = 0x46546C67          # 'glTF'
CHUNK_JSON = 0x4E4F534A          # 'JSON'
CHUNK_BIN = 0x004E4942           # 'BIN\0'
COMPONENT_FLOAT = 5126
COMPONENT_USHORT = 5123
TARGET_ARRAY_BUFFER = 34962
TARGET_ELEMENT_ARRAY_BUFFER = 34963

# Unit-cube corner order (must match IDX below):
#   v0..v3 = bottom (y-) ring, v4..v7 = top (y+) ring.
# IDX = 12 CCW triangles; every face's cross((v1-v0),(v2-v0)) points out
# of the box (verified below and again by the self-check on the file).
IDX = [
    4, 7, 6,  4, 6, 5,    # +Y top
    0, 1, 2,  0, 2, 3,    # -Y bottom
    1, 5, 6,  1, 6, 2,    # +X
    0, 3, 7,  0, 7, 4,    # -X
    3, 2, 6,  3, 6, 7,    # +Z
    1, 0, 4,  1, 4, 5,    # -Z
]

# (name, min corner, max corner, RGB color, emissive factor or None)
# Layout: room is 3x3 m centered on the origin, camera orbits inside it at
# r=1.25 m / y=1.6 looking at (0, 0.62, 0) — nothing larger than y=1.58 or
# reaching past |x|,|z| > 1.3 so the orbit circle stays clear.
PARTS = [
    ("floor",       (-1.50, -0.06, -1.50), (1.50,  0.000,  1.50), (0.34, 0.24, 0.15), None),
    ("wall_back",   (-1.50,  0.00, -1.56), (1.50,  2.200, -1.50), (0.22, 0.25, 0.35), None),
    ("wall_left",   (-1.56,  0.00, -1.50), (-1.50, 2.200,  1.50), (0.25, 0.28, 0.40), None),
    ("rug",         (-0.85,  0.004, -0.35), (0.75, 0.018, 0.85), (0.46, 0.11, 0.14), None),
    ("table",       (0.15,  0.00, -1.25), (0.95,  0.550, -0.75), (0.50, 0.34, 0.18), None),
    ("chair_seat",  (0.20,  0.32, -0.50), (0.90,  0.400, -0.15), (0.15, 0.15, 0.17), None),
    ("chair_back",  (0.20,  0.40, -0.23), (0.90,  0.920, -0.15), (0.48, 0.10, 0.12), None),
    ("lamp_stand",  (-1.14, 0.00, -1.14), (-1.05, 1.320, -1.05), (0.22, 0.22, 0.24), None),
    ("lamp_shade",  (-1.30, 1.32, -1.30), (-0.95, 1.580, -0.95), (1.00, 0.88, 0.60), (1.00, 0.84, 0.52)),
]


def box_corners(mn, mx):
    """8 corners in the v0..v7 order IDX expects."""
    x0, y0, z0 = mn
    x1, y1, z1 = mx
    return [
        (x0, y0, z0), (x1, y0, z0), (x1, y0, z1), (x0, y0, z1),
        (x0, y1, z0), (x1, y1, z0), (x1, y1, z1), (x0, y1, z1),
    ]


def sub(a, b):
    return (a[0] - b[0], a[1] - b[1], a[2] - b[2])


def cross(a, b):
    return (a[1] * b[2] - a[2] * b[1],
            a[2] * b[0] - a[0] * b[2],
            a[0] * b[1] - a[1] * b[0])


def dot(a, b):
    return a[0] * b[0] + a[1] * b[1] + a[2] * b[2]


def build_glb():
    """Assemble the glTF dict + binary blob, return (json_dict, bin_bytes)."""
    buffer_views = []
    accessors = []
    materials = []
    meshes = []
    nodes = []
    bin_parts = []

    def add_view(data, target):
        # Every chunk we emit (96/96/72 bytes) is already 4-byte aligned.
        offset = sum(len(p) for p in bin_parts)
        bin_parts.append(data)
        buffer_views.append({
            "buffer": 0,
            "byteOffset": offset,
            "byteLength": len(data),
            "target": target,
        })
        return len(buffer_views) - 1

    for name, mn, mx, color, emissive in PARTS:
        corners = box_corners(mn, mx)

        # --- POSITION accessor (with min/max, as the spec requires) ------
        pos_bytes = struct.pack("<24f", *(c for v in corners for c in v))
        pv = add_view(pos_bytes, TARGET_ARRAY_BUFFER)
        mins = [min(c[i] for c in corners) for i in range(3)]
        maxs = [max(c[i] for c in corners) for i in range(3)]
        accessors.append({
            "bufferView": pv, "componentType": COMPONENT_FLOAT,
            "count": 8, "type": "VEC3", "min": mins, "max": maxs,
        })
        pos_acc = len(accessors) - 1

        # --- COLOR_0 accessor (flat per-part vertex color) ---------------
        col_bytes = struct.pack("<24f", *(c for _ in corners for c in color))
        cv = add_view(col_bytes, TARGET_ARRAY_BUFFER)
        accessors.append({
            "bufferView": cv, "componentType": COMPONENT_FLOAT,
            "count": 8, "type": "VEC3",
        })
        col_acc = len(accessors) - 1

        # --- indices accessor (UNSIGNED_SHORT, 36 = 12 tris) -------------
        idx_bytes = struct.pack("<36H", *IDX)
        iv = add_view(idx_bytes, TARGET_ELEMENT_ARRAY_BUFFER)
        accessors.append({
            "bufferView": iv, "componentType": COMPONENT_USHORT,
            "count": 36, "type": "SCALAR",
        })
        idx_acc = len(accessors) - 1

        # --- material: neutral base (color lives in COLOR_0); the lamp
        #     shade carries emissiveFactor so it renders unlit ------------
        mat = {
            "pbrMetallicRoughness": {
                "baseColorFactor": [1.0, 1.0, 1.0, 1.0],
                "metallicFactor": 0.0,
                "roughnessFactor": 1.0,
            },
        }
        if emissive is not None:
            mat["emissiveFactor"] = list(emissive)
        materials.append(mat)

        meshes.append({
            "primitives": [{
                "attributes": {"POSITION": pos_acc, "COLOR_0": col_acc},
                "indices": idx_acc,
                "material": len(materials) - 1,
                "mode": 4,
            }],
        })
        nodes.append({"mesh": len(meshes) - 1})   # identity node
        del name  # names are documentation only here

    bin_bytes = b"".join(bin_parts)
    gltf = {
        "asset": {"version": "2.0", "generator": "make_room_gltf.py"},
        "scene": 0,
        "scenes": [{"nodes": list(range(len(nodes)))}],
        "nodes": nodes,
        "meshes": meshes,
        "materials": materials,
        "accessors": accessors,
        "bufferViews": buffer_views,
        "buffers": [{"byteLength": len(bin_bytes)}],
    }
    return gltf, bin_bytes


def write_glb(gltf, bin_bytes):
    """Serialize to GLB (JSON chunk padded with spaces, BIN with zeros)."""
    json_bytes = json.dumps(gltf, separators=(",", ":")).encode("utf-8")
    json_pad = json_bytes + b" " * (-len(json_bytes) % 4)
    bin_pad = bin_bytes + b"\x00" * (-len(bin_bytes) % 4)
    total = 12 + 8 + len(json_pad) + 8 + len(bin_pad)
    out = struct.pack("<III", GLB_MAGIC, 2, total)
    out += struct.pack("<II", len(json_pad), CHUNK_JSON) + json_pad
    out += struct.pack("<II", len(bin_pad), CHUNK_BIN) + bin_pad
    assert len(out) == total
    return out


def verify_glb(path):
    """Re-parse the written file from scratch and check every invariant."""
    raw = path.read_bytes()
    checks = []

    def check(ok, what):
        checks.append((ok, what))
        if not ok:
            raise AssertionError("FAILED: " + what)

    check(len(raw) % 4 == 0, "file size 4-byte aligned")
    check(len(raw) < MAX_BYTES, f"file size {len(raw)} < {MAX_BYTES}")
    magic, version, total = struct.unpack_from("<III", raw, 0)
    check(magic == GLB_MAGIC, "GLB magic is 'glTF'")
    check(version == 2, "GLB version 2")
    check(total == len(raw), "header length == file size")

    jlen, jtype = struct.unpack_from("<II", raw, 12)
    check(jtype == CHUNK_JSON, "first chunk is JSON")
    json_bytes = raw[20:20 + jlen]
    check(json_bytes.rstrip(b" ") == json_bytes.rstrip(b" "), "JSON chunk decodes")
    gltf = json.loads(json_bytes.rstrip(b" "))
    off = 20 + jlen
    check(off % 4 == 0, "JSON chunk 4-byte aligned")

    blen, btype = struct.unpack_from("<II", raw, off)
    check(btype == CHUNK_BIN, "second chunk is BIN")
    bin_blob = raw[off + 8: off + 8 + blen]
    check(blen % 4 == 0, "BIN chunk 4-byte aligned")
    check(blen == gltf["buffers"][0]["byteLength"],
          "BIN chunk length == buffers[0].byteLength")
    check(off + 8 + blen == len(raw), "chunks exactly fill the file")

    # ---- structural counts --------------------------------------------
    n_parts = len(PARTS)
    check(len(gltf["meshes"]) == n_parts, f"{n_parts} meshes")
    check(len(gltf["nodes"]) == n_parts, f"{n_parts} nodes")
    check(len(gltf["materials"]) == n_parts, f"{n_parts} materials")
    check(len(gltf["accessors"]) == 3 * n_parts, f"{3 * n_parts} accessors")
    check(len(gltf["bufferViews"]) == 3 * n_parts, f"{3 * n_parts} bufferViews")
    check(gltf["scene"] == 0 and gltf["scenes"][0]["nodes"] == list(range(n_parts)),
          "scene lists all nodes")
    for i, node in enumerate(gltf["nodes"]):
        check(set(node.keys()) == {"mesh"} and node["mesh"] == i,
              f"node {i} is identity (mesh only)")

    emissive_mats = [m for m in gltf["materials"] if "emissiveFactor" in m]
    check(len(emissive_mats) == 1 and emissive_mats[0]["emissiveFactor"] == [1.0, 0.84, 0.52],
          "exactly one emissive material (lamp shade)")

    # ---- decode every accessor and check the geometry ------------------
    total_verts = 0
    total_tris = 0

    def view_slice(view_index):
        v = gltf["bufferViews"][view_index]
        return bin_blob[v["byteOffset"]: v["byteOffset"] + v["byteLength"]]

    for mesh in gltf["meshes"]:
        prim = mesh["primitives"][0]
        check(prim["mode"] == 4, "primitive mode is TRIANGLES")
        check("indices" in prim and "material" in prim, "primitive has indices+material")

        pos_acc = gltf["accessors"][prim["attributes"]["POSITION"]]
        col_acc = gltf["accessors"][prim["attributes"]["COLOR_0"]]
        idx_acc = gltf["accessors"][prim["indices"]]

        check(pos_acc["count"] == 8 and pos_acc["type"] == "VEC3"
              and pos_acc["componentType"] == COMPONENT_FLOAT,
              "POSITION accessor is 8 x VEC3 float")
        check(col_acc["count"] == 8 and col_acc["type"] == "VEC3"
              and col_acc["componentType"] == COMPONENT_FLOAT,
              "COLOR_0 accessor is 8 x VEC3 float")
        check(idx_acc["count"] == 36 and idx_acc["type"] == "SCALAR"
              and idx_acc["componentType"] == COMPONENT_USHORT,
              "indices accessor is 36 x ushort SCALAR")

        verts = struct.unpack("<24f", view_slice(pos_acc["bufferView"]))
        colors = struct.unpack("<24f", view_slice(col_acc["bufferView"]))
        indices = struct.unpack("<36H", view_slice(idx_acc["bufferView"]))

        check(all(0 <= i < 8 for i in indices), "indices within [0,7]")

        # min/max must match the decoded data (spec requirement)
        for axis in range(3):
            col_vals = [verts[v * 3 + axis] for v in range(8)]
            check(abs(pos_acc["min"][axis] - min(col_vals)) < 1e-6
                 and abs(pos_acc["max"][axis] - max(col_vals)) < 1e-6,
                  f"POSITION min/max matches data (axis {axis})")

        # flat color: all 8 vertex colors identical
        check(len({tuple(round(c, 5) for c in colors[k:k + 3]) for k in range(0, 24, 3)}) == 1,
              "flat per-part vertex color")

        # winding: every triangle CCW seen from outside the box
        center = tuple((pos_acc["min"][a] + pos_acc["max"][a]) / 2 for a in range(3))
        for t in range(0, 36, 3):
            a = verts[indices[t] * 3: indices[t] * 3 + 3]
            b = verts[indices[t + 1] * 3: indices[t + 1] * 3 + 3]
            c = verts[indices[t + 2] * 3: indices[t + 2] * 3 + 3]
            n = cross(sub(b, a), sub(c, a))
            face_center = tuple((a[i] + b[i] + c[i]) / 3 for i in range(3))
            check(dot(n, sub(face_center, center)) > 1e-9,
                  "triangle CCW / outward normal")
            total_tris += 1
        total_verts += 8

    check(total_verts == 72, f"total vertex count == 72 (got {total_verts})")
    check(total_tris == 108, f"total triangle count == 108 (got {total_tris})")
    return checks, total_verts, total_tris


def main():
    gltf, bin_bytes = build_glb()
    OUT_PATH.parent.mkdir(parents=True, exist_ok=True)
    OUT_PATH.write_bytes(write_glb(gltf, bin_bytes))

    checks, verts, tris = verify_glb(OUT_PATH)
    passed = sum(1 for ok, _ in checks if ok)
    print(f"OK  {OUT_PATH}  ({OUT_PATH.stat().st_size} bytes, "
          f"budget {MAX_BYTES})")
    print(f"    verts={verts} tris={tris} "
          f"({len(gltf['meshes'])} meshes, {len(gltf['materials'])} materials, "
          f"{len(gltf['nodes'])} identity nodes)")
    print(f"    self-check: {passed}/{len(checks)} assertions passed "
          "(magic, version, chunk lengths/alignment, accessor counts, "
          "min/max, flat colors, CCW outward winding, 1 emissive material)")
    return 0


if __name__ == "__main__":
    sys.exit(main())
