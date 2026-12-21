# scripts/host_harness/Makefile — build / render / GATE for the host
# UI visual harness (real main/ui_*.c + real LVGL 9.6.0, 800x480 PPMs).
#
# Targets:
#   build            compile ui_visual_harness (build_host_harness.sh;
#                    LVGL source: cache -> managed_components -> pinned
#                    upstream v9.6.0 tarball, sha256-verified)
#   render           build + render the full page set to build/render/
#                    (log: build/render.log, includes the per-page LVGL
#                    64 KB TLSF pool memmon table)
#   verify-snapshots THE GOLDEN GATE (closes B5.2): render + compare
#                    every PPM byte-exactly against the committed goldens
#                    (golden/*.ppm) pinned by sha256 in
#                    golden_manifest.txt. .github/workflows/ci.yml
#                    (host-test job, "Host UI-harness golden-snapshot
#                    gate" step) runs EXACTLY:
#                        make -C scripts/host_harness verify-snapshots
#                    — do not rename this target without updating it.
#   golden-init      render + REGENERATE the goldens + manifest. Only
#                    for INTENDED UI changes; the new goldens + manifest
#                    are then committed as the new reference.
#   render-s3hw      build + render the full page set at the S3
#                    tester's 480x320 logical canvas (audit 2b: the
#                    layout was previously verified at 800x480 only) +
#                    pixel checks (digits inside the canvas, statusbar
#                    visible, every page layout-gated). Output dir
#                    build/render_480x320/ — separate from build/render/
#                    so the golden gate's extra-page check stays clean.
#   render-faults    build + run the sensor-fault scenario (audit 2c:
#                    REAL sensors_sim.c poll path, SCD30 DISCONNECTED +
#                    LD6003 TIMEOUT + GPS DISCONNECTED injected, honest
#                    snapshot/chip/statusbar asserts) + pixel checks.
#                    Output dir build/render_faults/ — MUST stay a
#                    separate dir (the golden gate fails on extra
#                    pages in build/render/).
#   pixel-checks     S18 spec position/tolerance checks re-run at the
#                    16-bit fidelity (s18_pixel_checks_s20.py)
#   memmon           print the per-page LVGL pool monitor table from the
#                    last render (builtin TLSF, 64 KB — target mirror)
#   color-delta      BEFORE=snap24_dir: 24-bit vs 16-bit delta table +
#                    side-by-side pairs -> download/harness_fidelity_s20
#   qr-roundtrip     decode the rendered pairing QR back to the exact
#                    106-char payload (cv2; qr_roundtrip.py)
#
# Host deps: gcc, GNU grep (negative lookahead), python3; curl + tar
# only when no LVGL source is present (see build_host_harness.sh).

HARNESS := ui_visual_harness
GOLDEN_DIR := golden
MANIFEST := golden_manifest.txt
WORK := build/render
LOG := build/render.log
S3HW_WORK := build/render_480x320
S3HW_LOG := build/render_480x320.log
FAULT_WORK := build/render_faults
FAULT_LOG := build/render_faults.log

.PHONY: all build render verify-snapshots golden-init pixel-checks \
        render-s3hw render-faults memmon color-delta qr-roundtrip

all: verify-snapshots

build:
	./build_host_harness.sh

render: build
	@mkdir -p $(WORK)
	./$(HARNESS) $(WORK)/snap > $(LOG) 2>&1 || { cat $(LOG); exit 1; }
	@tail -2 $(LOG)

verify-snapshots: render
	python3 verify_snapshots.py --render-dir $(WORK) \
	    --golden-dir $(GOLDEN_DIR) --manifest $(MANIFEST) \
	    --render-log $(LOG)

golden-init: render
	python3 verify_snapshots.py --init --render-dir $(WORK) \
	    --golden-dir $(GOLDEN_DIR) --manifest $(MANIFEST)

render-s3hw: build
	@mkdir -p $(S3HW_WORK)
	@rm -f $(S3HW_WORK)/*.ppm
	./$(HARNESS) $(S3HW_WORK)/snap 480x320 > $(S3HW_LOG) 2>&1 \
	  || { cat $(S3HW_LOG); exit 1; }
	@tail -3 $(S3HW_LOG)
	python3 pixel_checks_480x320.py $(S3HW_WORK) --log $(S3HW_LOG)

render-faults: build
	@mkdir -p $(FAULT_WORK)
	@rm -f $(FAULT_WORK)/*.ppm
	./$(HARNESS) $(FAULT_WORK)/snap 800x480 faults > $(FAULT_LOG) 2>&1 \
	  || { cat $(FAULT_LOG); exit 1; }
	@tail -3 $(FAULT_LOG)
	python3 pixel_checks_faults.py $(FAULT_WORK) --log $(FAULT_LOG)

pixel-checks: render
	python3 s18_pixel_checks_s20.py $(WORK)

memmon: render
	@grep -E "memmon\[|peak ever used" $(LOG)

color-delta:
	python3 color_delta_s20.py --before $(BEFORE) --after $(WORK) \
	    --out /home/z/my-project/download/harness_fidelity_s20

qr-roundtrip: render
	python3 qr_roundtrip.py $(WORK)/snap_settings_qr.ppm
