#!/usr/bin/env python3
"""verify_snapshots.py — golden-snapshot gate for the host UI visual
harness (closes B5.2: "the UI harness renders PPMs but compares
nothing").

Gate semantics (default mode):
  1. Load the manifest (scripts/host_harness/golden_manifest.txt): the
     pinned sha256 of every golden PPM committed under
     scripts/host_harness/golden/. '#' comment lines are ignored.
  2. Verify the GOLDEN tree itself: exactly the manifest's files exist
     and each hashes to its pinned value (a hand-edited golden, or a
     golden updated without the manifest, fails).
  3. Verify the RENDERED set: every manifest page must have been
     re-rendered by the current code (make renders build/render/*.ppm
     via `make render`) and hash byte-identically. An extra rendered
     page not in the manifest, or a missing one, fails — so a new
     harness mode or a deleted page forces a deliberate golden-init.
  4. The harness log must end with VISUAL HARNESS COMPLETE (a crashed
     or truncated render run fails even if its PPMs are intact).

Goldens were generated from the 16-bit (RGB565, sdkconfig-mirrored
LV_COLOR_DEPTH=16 / builtin-TLSF-64KB) harness — the same quantization
the s3hw target panel renders at — so the gate catches FUTURE pixel
drift (font/layout/color changes, LVGL upgrades, allocator behavior)
against the target-faithful reference.

Determinism (verified in-session): run-to-run renders are
byte-identical, and a build from the pinned upstream LVGL v9.6.0
tarball renders byte-identical to the managed_components copy (the
trees differ only in an IDF-guarded espressif PPA file, dead code on
host) — the gate is stable across both source paths. An INTENDED UI
change updates the reference via `make golden-init` + commit.

Usage (normally via the Makefile):
  make -C scripts/host_harness verify-snapshots   # the CI gate target
  make -C scripts/host_harness golden-init        # re-pin the goldens
Direct:
  python3 verify_snapshots.py --render-dir build/render --golden-dir \
      golden --manifest golden_manifest.txt
  python3 verify_snapshots.py --init ...           # regenerate goldens
"""
import argparse
import hashlib
import os
import shutil
import sys

REQUIRED_LOG_LINE = "VISUAL HARNESS COMPLETE"


def sha256(path):
    h = hashlib.sha256()
    with open(path, "rb") as f:
        for chunk in iter(lambda: f.read(1 << 20), b""):
            h.update(chunk)
    return h.hexdigest()


def load_manifest(path):
    entries = {}
    with open(path) as f:
        for ln in f:
            ln = ln.strip()
            if not ln or ln.startswith("#"):
                continue
            digest, name = ln.split(None, 1)
            name = name.strip()
            if name in entries:
                raise SystemExit(f"manifest lists {name} twice")
            entries[name] = digest
    if not entries:
        raise SystemExit(f"manifest {path} has no entries")
    return entries


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--render-dir", default="build/render")
    ap.add_argument("--golden-dir", default="golden")
    ap.add_argument("--manifest", default="golden_manifest.txt")
    ap.add_argument("--render-log", default="build/render.log")
    ap.add_argument("--init", action="store_true",
                    help="regenerate golden/ + manifest FROM the render "
                         "dir (intended changes only)")
    args = ap.parse_args()

    here = os.path.dirname(os.path.abspath(__file__))
    rdir = os.path.join(here, args.render_dir)
    gdir = os.path.join(here, args.golden_dir)
    man = os.path.join(here, args.manifest)
    log = os.path.join(here, args.render_log)

    rendered = sorted(n for n in os.listdir(rdir) if n.endswith(".ppm")) \
        if os.path.isdir(rdir) else []

    if args.init:
        os.makedirs(gdir, exist_ok=True)
        for old in os.listdir(gdir):
            if old.endswith(".ppm"):
                os.remove(os.path.join(gdir, old))
        if not rendered:
            raise SystemExit(f"no PPMs in {rdir} — run `make render` first")
        lines = [
            "# golden_manifest.txt — sha256 pins of the host UI harness",
            "# golden snapshots (see verify_snapshots.py). Regenerate ONLY",
            "# for intended changes:  make -C scripts/host_harness golden-init",
            f"# generated from {len(rendered)} PPMs: "
            + ", ".join(rendered),
        ]
        for n in rendered:
            shutil.copy2(os.path.join(rdir, n), os.path.join(gdir, n))
            lines.append(f"{sha256(os.path.join(gdir, n))}  {n}")
        with open(man, "w") as f:
            f.write("\n".join(lines) + "\n")
        print(f"golden-init: {len(rendered)} goldens -> "
              f"{os.path.relpath(gdir, here)} + {args.manifest}")
        return 0

    # ---- gate ----
    entries = load_manifest(man)
    failures = []

    # (2) golden integrity
    golden_files = sorted(n for n in os.listdir(gdir) if n.endswith(".ppm")) \
        if os.path.isdir(gdir) else []
    for n in golden_files:
        if n not in entries:
            failures.append(f"golden/{n} exists but is NOT in the manifest "
                            "(run golden-init)")
    for n, digest in sorted(entries.items()):
        gp = os.path.join(gdir, n)
        if not os.path.isfile(gp):
            failures.append(f"golden/{n} MISSING (manifest pins it)")
            continue
        if sha256(gp) != digest:
            failures.append(f"golden/{n} hash mismatch vs manifest "
                            "(edited golden?)")

    # (3) rendered set vs manifest
    n_ok = 0
    for n, digest in sorted(entries.items()):
        rp = os.path.join(rdir, n)
        if not os.path.isfile(rp):
            failures.append(f"rendered {n} MISSING — harness did not "
                            "produce it")
            continue
        if sha256(rp) == digest:
            n_ok += 1
            print(f"PASS: {n}")
        else:
            failures.append(f"rendered {n} DIFFERS from golden "
                            "(pixel drift — intentional? regenerate with "
                            "`make golden-init` and commit)")
            print(f"FAIL: {n}")
    for n in rendered:
        if n not in entries:
            failures.append(f"rendered {n} is NOT in the manifest (new "
                            "harness mode? golden-init)")
            print(f"FAIL: {n} (not pinned)")

    # (4) run completeness
    if not os.path.isfile(log):
        failures.append(f"render log {args.render_log} missing")
    elif REQUIRED_LOG_LINE not in open(log, errors="replace").read():
        failures.append(f"render log lacks '{REQUIRED_LOG_LINE}' — "
                        "truncated/crashed run")

    print("-" * 60)
    if failures:
        print(f"GOLDEN GATE: {len(failures)} FAILURE(S)")
        for f_ in failures:
            print(f"  - {f_}")
        return 1
    print(f"GOLDEN GATE: PASS — {n_ok}/{len(entries)} pages byte-identical "
          f"to the pinned goldens")
    return 0


if __name__ == "__main__":
    sys.exit(main())
