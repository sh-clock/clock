#!/usr/bin/env python3
"""analyze_glb.py — structural analyzer for GLB 2.0 files (no deps).

Dumps what the wallpaper baker (main/gltf_wallpaper.c wp_bake_scene) cares
about, per mesh/primitive/accessor: vertex attributes present (POSITION,
NORMAL, TEXCOORD_0, COLOR_0), COLOR_0 type/size, indices componentType,
materials (baseColorFactor / textures / images embedded), POSITION bounds,
scene node hierarchy (flat vs nested), and the total triangle count vs the
renderer's WP_MAX_TRIS=512 cap.

Usage: python3 analyze_glb.py FILE.glb [--json out.json]
"""
import json
import math
import struct
import sys

GLB_MAGIC = 0x46546C67
CHUNK_JSON = 0x4E4F534A
CHUNK_BIN = 0x004E4942

CT = {5120: ("BYTE", 1, "int8"), 5121: ("UNSIGNED_BYTE", 1, "uint8"),
      5122: ("SHORT", 2, "int16"), 5123: ("UNSIGNED_SHORT", 2, "uint16"),
      5124: ("INT", 4, "int32"), 5125: ("UNSIGNED_INT", 4, "uint32"),
      5126: ("FLOAT", 4, "float32")}
TYPES = {"SCALAR": 1, "VEC2": 2, "VEC3": 3, "VEC4": 4,
         "MAT2": 4, "MAT3": 9, "MAT4": 16}

STRUCT = {"int8": "b", "uint8": "B", "int16": "h", "uint16": "H",
          "int32": "i", "uint32": "I", "float32": "f"}


def read_glb(path):
    raw = open(path, "rb").read()
    if raw[:4] != b"glTF":
        raise SystemExit("not a GLB (bad magic)")
    version, total = struct.unpack_from("<II", raw, 4)
    assert version == 2, f"GLB version {version}"
    assert total == len(raw), f"length {total} != file {len(raw)}"
    off = 12
    js = None
    bin_blob = b""
    while off < len(raw):
        clen, ctype = struct.unpack_from("<II", raw, off)
        chunk = raw[off + 8: off + 8 + clen]
        if ctype == CHUNK_JSON:
            js = json.loads(chunk.rstrip(b" \n\r\t"))
        elif ctype == CHUNK_BIN:
            bin_blob = chunk
        else:
            print(f"  (skipping unknown chunk type 0x{ctype:x} len {clen})")
        off += 8 + clen
    return js, bin_blob


def accessor_read(acc, bin_blob, gltf, index=None):
    """Read one element (index) or None->min/max/count info of an accessor."""
    ncomp = TYPES[acc["type"]]
    _, csize, cname = CT[acc["componentType"]]
    if "bufferView" not in acc:
        return None, ncomp
    bv = gltf["bufferViews"][acc["bufferView"]]
    base = bv.get("byteOffset", 0) + acc.get("byteOffset", 0)
    stride = bv.get("byteStride") or csize * ncomp
    i = index if index is not None else 0
    off = base + stride * i
    fmt = "<" + STRUCT[cname] * ncomp
    vals = list(struct.unpack_from(fmt, bin_blob, off))
    if acc.get("normalized") and cname in ("uint8", "int8"):
        vals = [v / 255.0 if cname == "uint8" else max(v / 127.0, -1.0)
                for v in vals]
    if acc.get("normalized") and cname == "uint16":
        vals = [v / 65535.0 for v in vals]
    return vals, ncomp


def main():
    path = sys.argv[1]
    gltf, bin_blob = read_glb(path)
    out = {}
    print(f"== {path} ==")
    print(f"generator: {gltf.get('asset', {}).get('generator', '?')}"
          f"  version: {gltf.get('asset', {}).get('version')}")
    images = gltf.get("images", [])
    textures = gltf.get("textures", [])
    print(f"buffers: {len(gltf['buffers'])} (byteLength "
          f"{gltf['buffers'][0].get('byteLength', len(bin_blob))}; "
          f"embedded BIN chunk {len(bin_blob)} bytes)")
    print(f"images: {len(images)}  textures: {len(textures)}  "
          f"materials: {len(gltf.get('materials', []))}  "
          f"meshes: {len(gltf.get('meshes', []))}  "
          f"nodes: {len(gltf.get('nodes', []))}  "
          f"accessors: {len(gltf.get('accessors', []))}  "
          f"bufferViews: {len(gltf.get('bufferViews', []))}")
    for i, im in enumerate(images):
        print(f"  image[{i}]: mimeType={im.get('mimeType', '?')} "
              f"uri={'<embedded bufferView ' + str(im.get('bufferView')) + '>'
                   if 'bufferView' in im else im.get('uri', '?')}"
              f"{'  (EMBEDDED PIXELS)' if 'bufferView' in im else ''}")
    out["counts"] = {
        "images": len(images), "textures": len(textures),
        "materials": len(gltf.get("materials", [])),
        "meshes": len(gltf.get("meshes", [])),
        "nodes": len(gltf.get("nodes", [])),
        "accessors": len(gltf.get("accessors", [])),
        "bufferViews": len(gltf.get("bufferViews", [])),
        "bin_bytes": len(bin_blob),
    }

    # scene hierarchy: flat list of root mesh nodes, or nested?
    scene = gltf["scenes"][gltf.get("scene", 0)]
    def walk(ni, depth, roots):
        node = gltf["nodes"][ni]
        yield ni, depth, node
        for ch in node.get("children", []):
            yield from walk(ch, depth + 1, roots)
    n_roots = len(scene["nodes"])
    all_nodes = [ni for ni in range(len(gltf["nodes"]))
                 if not any(ni in gltf["nodes"][k].get("children", [])
                            for k in range(len(gltf["nodes"])))]
    nested = any(gltf["nodes"][ni].get("children") for ni in range(len(gltf["nodes"])))
    root_meshes = [ni for ni in scene["nodes"] if "mesh" in gltf["nodes"][ni]]
    # nodes reachable from the scene (incl. children)
    reach = set()
    for ni in scene["nodes"]:
        for x, _, _ in walk(ni, 0, None):
            reach.add(x)
    reach_mesh = [ni for ni in sorted(reach) if "mesh" in gltf["nodes"][ni]]
    print(f"scene: {n_roots} root nodes; hierarchy {'NESTED (children present)'
          if nested else 'flat'}; {len(reach_mesh)}/{len(gltf['nodes'])} nodes "
          f"reachable from scene carry a mesh ({len(root_meshes)} at root level)")
    out["hierarchy"] = {"nested": nested, "reachable_mesh_nodes": len(reach_mesh),
                        "total_nodes": len(gltf["nodes"])}

    total_tris = 0
    total_verts = 0
    prim_rows = []
    bounds_min = [math.inf] * 3
    bounds_max = [-math.inf] * 3
    for ni in reach_mesh:
        mesh = gltf["meshes"][gltf["nodes"][ni]["mesh"]]
        # node world transform (identity check)
        for pi, pr in enumerate(mesh["primitives"]):
            attrs = pr.get("attributes", {})
            pos = gltf["accessors"][attrs["POSITION"]]
            nverts = pos["count"]
            total_verts += nverts
            for a in range(3):
                bounds_min[a] = min(bounds_min[a], pos["min"][a])
                bounds_max[a] = max(bounds_max[a], pos["max"][a])
            if "indices" in pr:
                iacc = gltf["accessors"][pr["indices"]]
                nidx = iacc["count"]
                ict, _ = CT[iacc["componentType"]][0], CT[iacc["componentType"]][1]
                ict = CT[iacc["componentType"]][0]
            else:
                nidx = 3 * nverts
                ict = "(none — draw arrays)"
            ntris = nidx // 3
            total_tris += ntris
            mat = gltf.get("materials", [None] * 99)[pr["material"]] \
                if "material" in pr and pr.get("material") is not None else None
            row = {
                "node": ni, "mesh": gltf["nodes"][ni]["mesh"], "prim": pi,
                "verts": nverts, "tris": ntris,
                "attrs": list(attrs.keys()),
                "indices": ict, "indexed": "indices" in pr,
                "material": pr.get("material"),
            }
            if mat:
                pbr = mat.get("pbrMetallicRoughness", {})
                row["baseColorFactor"] = pbr.get("baseColorFactor")
                row["baseColorTexture"] = bool(pbr.get("baseColorTexture"))
                row["emissiveFactor"] = mat.get("emissiveFactor")
            ca = attrs.get("COLOR_0")
            if ca is not None:
                cacc = gltf["accessors"][ca]
                row["COLOR_0"] = f"{cacc['type']} {CT[cacc['componentType']][0]}" \
                                 f"{' normalized' if cacc.get('normalized') else ''}"
            prim_rows.append(row)
            print(f"  node {ni} mesh {gltf['nodes'][ni]['mesh']} prim {pi}: "
                  f"{nverts} v / {ntris} tris; attrs "
                  f"{','.join(sorted(attrs.keys()))}; indices {ict}; "
                  f"material {pr.get('material')}"
                  + (f" (COLOR_0 {row['COLOR_0']})" if ca is not None else " (NO COLOR_0)")
                  + (f" baseColor={row['baseColorFactor']}"
                     if row.get("baseColorFactor") else "")
                  + (" baseColorTexture!" if row.get("baseColorTexture") else ""))
    print(f"TOTAL: {total_verts} verts, {total_tris} triangles "
          f"(renderer cap WP_MAX_TRIS = 512 -> "
          f"{'OVER by ' + str(total_tris - 512) if total_tris > 512 else 'fits'})")
    print(f"POSITION bounds: min {[round(v, 4) for v in bounds_min]} "
          f"max {[round(v, 4) for v in bounds_max]} "
          f"extent {[round(bounds_max[i]-bounds_min[i], 4) for i in range(3)]}")
    out["primitives"] = prim_rows
    out["total_verts"] = total_verts
    out["total_tris"] = total_tris
    out["bounds_min"] = bounds_min
    out["bounds_max"] = bounds_max
    out["over_cap"] = total_tris - 512

    # materials summary
    mats = []
    for i, m in enumerate(gltf.get("materials", [])):
        pbr = m.get("pbrMetallicRoughness", {})
        mats.append({"i": i,
                     "baseColorFactor": pbr.get("baseColorFactor"),
                     "baseColorTexture": bool(pbr.get("baseColorTexture")),
                     "emissiveFactor": m.get("emissiveFactor")})
    out["materials"] = mats
    for m in mats:
        print(f"  material[{m['i']}]: baseColorFactor={m['baseColorFactor']} "
              f"baseColorTexture={m['baseColorTexture']} "
              f"emissiveFactor={m['emissiveFactor']}")

    if "--json" in sys.argv:
        jpath = sys.argv[sys.argv.index("--json") + 1]
        json.dump(out, open(jpath, "w"), indent=1)
        print(f"JSON -> {jpath}")


if __name__ == "__main__":
    main()
