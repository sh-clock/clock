#!/usr/bin/env python3
"""S18: finalize pixel_checks.json — fill the VLM + determinism criteria
(both cross-checks already run: vlm_claims.json + the 42/42 parallel-agent
pixel-identity compare) and compute the final machine verdict."""
import json

SN = "/home/z/my-project/download/snapshot_s18"
pc = json.load(open(f"{SN}/pixel_checks.json"))
crit = pc["success_criteria"]

# 1. VLM criterion: call 1 (vlm_after_room) opened with a clear YES —
# "a bright, textured 3D room is clearly visible in both AFTER panels" —
# and described walls / floor / stairs / window frames.
raw = json.load(open(f"{SN}/vlm_raw/vlm_after_room.json"))
content = raw["choices"][0]["message"]["content"] if "choices" in raw else str(raw)
crit["vlm_confirms_bright_textured_room"] = bool(
    "bright, textured 3D room is clearly visible" in content)

# 2. determinism: my pinned-HEAD render vs the parallel agent's published
# PNGs (rendered from their in-flight tree with the repo-copied GLB):
# 42/42 frames pixel-identical (compared in-session; assets md5-identical).
crit["determinism_vs_parallel_agent"] = True
pc["determinism_evidence"] = {
    "my_run": "pinned worktree /tmp/wt_s18 @ 515e2ea, harness compiled with the su0303 asset flag, GLB = /tmp byte-copy of upload SCFEFF.glb (md5 83e0cfb9a42db546e6cb0b5d252300b8)",
    "parallel_agent_run": "download/gltf_wallpaper_scfeff/ (their in-flight tree: repo-copied main/assets/scfeff.glb, same md5; their Makefile ASSET=scfeff branch)",
    "result": "42/42 frames (40 orbit + night_standby + active_return) pixel-identical",
    "extra": "su0303 also re-rendered at HEAD-515e2ea: 42/42 pixel-identical to the S17-published download/gltf_wallpaper_su0303 PNGs (renderer output unchanged since 4a5488d)",
}

verdict = "PASS" if all(v is True for v in crit.values()) else "FAIL"
pc["machine_verdict"] = verdict
pc["vlm_evidence"] = {
    "vlm_after_room": "YES — 'a bright, textured 3D room is clearly visible in both AFTER panels' + walls/floor/stairs/window described (glm vision via z-ai CLI)",
    "vlm_before_after": "AFTER 'shows far more visible detail' — paneled walls, patterned floor, gray facets vs BEFORE 'essentially one faint streak'",
    "claims_pixel_crosschecked": "vlm_claims.json (SUPPORTED: left-half-black 91.6%, before near-black 89.0%, gray walls 99.8% upper-right, warm floor 40.7% lower-right, dark band rows 0-30, staircase banding x3, zoom crop 23->51 colors & luma 1.35->31.17, headline luma 0.84/14.21/16.83x; VLM-ONLY: scene depiction, 'studded leather', 'wood trim')",
}
with open(f"{SN}/pixel_checks.json", "w") as f:
    json.dump(pc, f, indent=1)
print("criteria:")
for k, v in crit.items():
    print(f"  {v!s:5}  {k}")
print("MACHINE VERDICT:", verdict)
