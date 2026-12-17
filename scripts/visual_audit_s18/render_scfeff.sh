#!/bin/bash
# render_scfeff.sh — S18: render the NEW SCFEFF.glb wallpaper through the
# REAL wp_render host harness, WITHOUT touching the repo tree.
#
# This mirrors exactly how the harness Makefile's `ASSET=su0303` mechanism
# resolves and links an asset (scripts/wp_render/Makefile, lines 39-99):
#   * the GLB is byte-copied into the build dir and linked with
#     `ld -r -b binary <name>.glb` so the harness's embedded-blob symbols
#     resolve (we link it under the harness's su0303 asset name — the
#     only two branches wp_render_harness.c knows are room/su0303 — and
#     the harness ASSERTS the linked blob is byte-identical to the GLB we
#     pass as argv[1] before anything renders, so the render provably uses
#     the SCFEFF bytes);
#   * compiled with -DCONFIG_CLOCK_GLT_ASSET_SU0303 (the texture-bound
#     asset flag: WP_MIN_COLORS=16, the >=16-distinct-colors gate this
#     session's criteria demand);
#   * the timeline is the harness's own documented profile: 40 frames
#     t=0..19.5 s @ 2 fps, night_standby, active_return — all rendered by
#     main/gltf_wallpaper.c compiled UNMODIFIED from the PINNED READ-ONLY
#     worktree /tmp/wt_s18 @ 515e2ea (never the main tree, so parallel
#     in-flight edits cannot leak into this render).
#
# Deterministic: same sources + same GLB bytes + same fake clock = same
# PPMs, so a byte-compare against any other agent's scfeff run is a valid
# cross-check (see determinism_check.sh).
set -euo pipefail

WT=/tmp/wt_s18                                   # pinned worktree @ 515e2ea
GLB_SRC=/home/z/my-project/upload/SCFEFF.glb     # pristine upload (read-only)
WORK=/tmp/snap18_work
B=$WORK/build
FR=$WORK/frames_scfeff

mkdir -p "$B" "$FR"

# 0. pinned worktree must be at the session HEAD
cd "$WT"
test "$(git rev-parse HEAD)" = "515e2ea6627f32eb823d1f3a1e3375066d279d4e" || {
    echo "worktree not at 515e2ea"; exit 1; }
git -C "$WT" diff --quiet || { echo "worktree dirty"; exit 1; }

# 1. byte-copy of the upload GLB (the asset this render uses)
cp -f "$GLB_SRC" "$WORK/scfeff.glb"
SIZE=$(stat -c %s "$WORK/scfeff.glb")
test "$SIZE" = "1175648" || { echo "unexpected GLB size $SIZE"; exit 1; }

# 2. link the GLB exactly like the Makefile's ASSET=su0303 branch does
#    (ld -r -b binary names the symbols from the FILE NAME — the su0303
#    name is what the harness's CONFIG_CLOCK_GLT_ASSET_SU0303 branch
#    references; the bytes are SCFEFF's, asserted in-harness below)
cp -f "$WORK/scfeff.glb" "$B/su0303.glb"
cd "$B" && ld -r -b binary su0303.glb -o su0303_glb.o

# 3. compile the REAL harness + REAL renderer from the pinned worktree
#    (same gcc line as the Makefile's $(BIN) rule, only paths redirected)
cd "$WT/scripts/wp_render"
gcc -std=gnu11 -O2 -Wall -Wextra -o "$B/wp_render_harness_scfeff" \
    -include fake/sdkconfig.h -DCONFIG_CLOCK_GLT_ASSET_SU0303 \
    -I fake -I "$WT/main/include" -I "$WT/main/private" \
    -I "$WT/main/third_party/cgltf" -I "$WT/main/third_party/stb" \
    wp_render_harness.c "$WT/main/gltf_wallpaper.c" \
    "$WT/main/gltf_tex.c" "$B/su0303_glb.o" -lm

# 4. render the timeline (harness asserts: linked GLB == the argv[1] file,
#    canary guards, stats-vs-recount, night black, active_return == f26)
"$B/wp_render_harness_scfeff" "$WORK/scfeff.glb" "$FR" \
    > "$WORK/harness_scfeff.log" 2>&1
rc=$?
cat "$WORK/harness_scfeff.log"
exit $rc
