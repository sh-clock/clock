# scripts/wp_render/Makefile — host gcc render harness for the glTF
# wallpaper (main/gltf_wallpaper.c compiled unmodified against fake-IDF
# headers, real GLB linked via `ld -r -b binary`, byte-identity asserted).
#
#   make -C scripts/wp_render                  # room: compile + render + verify + publish
#   make -C scripts/wp_render wp_render_harness    # compile only
#   make -C scripts/wp_render render               # frames -> build/frames/*.ppm
#   make -C scripts/wp_render verify               # PNGs + README -> download/gltf_wallpaper/
#   make -C scripts/wp_render ASSET=su0303      # same pipeline for SU0303
#                                                 # -> download/gltf_wallpaper_su0303/
#   make -C scripts/wp_render ASSET=scfeff     # same pipeline for SCFEFF
#                                                 # (the brighter test asset)
#                                                 # -> download/gltf_wallpaper_scfeff/
#   make -C scripts/wp_render san [ASSET=...]   # ASan+UBSan variant of the SAME
#                                                 # pipeline: build with
#                                                 # -fsanitize=address,undefined
#                                                 # -fno-sanitize-recover=all,
#                                                 # render -> build/frames*_san/,
#                                                 # byte-compare vs the plain frames,
#                                                 # full Python verify on the san
#                                                 # frames. Default targets unchanged.
#   make -C scripts/wp_render fuzz              # hostile-asset matrix (see
#                                                 # gen_fuzz_glbs.py / wp_fuzz_harness.c
#                                                 # / run_fuzz.py): crafted GLBs
#                                                 # through the REAL bake+render
#                                                 # under ASan+UBSan, canary fb,
#                                                 # 10 s timeout per case.
#   make -C scripts/wp_render stress            # lifecycle stress on the real
#                                                 # assets: 1000x init/attach/
#                                                 # detach (ASan leak check),
#                                                 # 1000x mode flapping, 3 h @ 2 fps
#                                                 # determinism (21,600 frames).
#
# gcc host build only — no ESP-IDF needed.
#
# SPDX-License-Identifier: GPL-3.0

ROOT   := ../..
BUILD  := build
ASSET  ?= room

# The SU0303 test asset: prefer the repo copy once it is wired in
# (main/assets/su0303.glb); until then render the pristine upload.
SU0303_REPO  := $(ROOT)/main/assets/su0303.glb
SU0303_UPLOAD := /home/z/my-project/upload/SU0303.glb
SU0303_SRC := $(shell test -f $(SU0303_REPO) && echo $(SU0303_REPO) || echo $(SU0303_UPLOAD))

# The SCFEFF (brighter) test asset: same scheme — the repo copy once the
# scfeff wiring (main/assets/scfeff.glb + the CONFIG_CLOCK_GLT_ASSET_SCFEFF
# symbol branch in main/gltf_wallpaper.c) has landed; else the /tmp copy of
# the pristine upload.
SCFEFF_REPO  := $(ROOT)/main/assets/scfeff.glb
SCFEFF_UPLOAD := /tmp/scfeff_work/scfeff.glb
SCFEFF_SRC := $(shell test -f $(SCFEFF_REPO) && echo $(SCFEFF_REPO) || echo $(SCFEFF_UPLOAD))

ifeq ($(ASSET),scfeff)
GLB         := $(SCFEFF_SRC)
GLB_BASE    := scfeff.glb
EXTRA_CFLAGS := -DCONFIG_CLOCK_GLT_ASSET_SCFEFF
FRAMES      := $(BUILD)/frames_scfeff
DOWNLOAD    := /home/z/my-project/download/gltf_wallpaper_scfeff
else ifeq ($(ASSET),su0303)
GLB         := $(SU0303_SRC)
GLB_BASE    := su0303.glb
EXTRA_CFLAGS := -DCONFIG_CLOCK_GLT_ASSET_SU0303
FRAMES      := $(BUILD)/frames_su0303
DOWNLOAD    := /home/z/my-project/download/gltf_wallpaper_su0303
else
GLB         := $(ROOT)/main/assets/room.glb
GLB_BASE    := room.glb
EXTRA_CFLAGS :=
FRAMES      := $(BUILD)/frames
DOWNLOAD    := /home/z/my-project/download/gltf_wallpaper
endif

BIN    := $(BUILD)/wp_render_harness_$(ASSET)
GLB_O  := $(BUILD)/$(GLB_BASE:.glb=_glb.o)
LOG    := $(BUILD)/harness_$(ASSET).log

FAKE_H := fake/sdkconfig.h fake/esp_timer.h fake/esp_heap_caps.h \
          fake/esp_log.h fake/esp_err.h fake/lvgl.h \
          fake/freertos/FreeRTOS.h fake/freertos/task.h

.PHONY: all wp_render_harness render verify clean san san-render fuzz stress

all: render verify

wp_render_harness: $(BIN)

# `ld -r -b binary` names the symbols from the FILE NAME it is given
# (binary_room_glb_* for room.glb) — exactly the names CMake's
# EMBED_FILES step produces on target. The harness asserts byte
# identity of the linked blob vs the source file at run time.
$(GLB_O): $(GLB) | $(BUILD)
	cp $(GLB) $(BUILD)/$(GLB_BASE)
	cd $(BUILD) && ld -r -b binary $(GLB_BASE) -o $(notdir $(GLB_O))

$(BUILD) $(FRAMES):
	mkdir -p $@

# The REAL renderer (+ its texture decoder, the identical stb_image
# unit the target builds) + the harness driver + the linked GLB blob.
# gltf_tex.c defines STB_IMAGE_IMPLEMENTATION for the vendored
# third_party/stb/stb_image.h (provenance in main/third_party/stb/
# license.txt) — compiling it here is what makes the host harness
# exercise the SAME decoder the on-target bake uses.
$(BIN): wp_render_harness.c $(ROOT)/main/gltf_wallpaper.c \
        $(ROOT)/main/gltf_tex.c $(ROOT)/main/include/gltf_wallpaper.h \
        $(ROOT)/main/private/gltf_tex.h \
        $(ROOT)/main/third_party/stb/stb_image.h $(FAKE_H) $(GLB_O)
	gcc -std=gnu11 -O2 -Wall -Wextra -o $@ \
	    -include fake/sdkconfig.h $(EXTRA_CFLAGS) \
	    -I fake -I $(ROOT)/main/include -I $(ROOT)/main/private \
	    -I $(ROOT)/main/third_party/cgltf -I $(ROOT)/main/third_party/stb \
	    wp_render_harness.c $(ROOT)/main/gltf_wallpaper.c \
	    $(ROOT)/main/gltf_tex.c $(GLB_O) -lm

render: $(BIN) | $(FRAMES)
	@$(BIN) $(GLB) $(FRAMES) > $(LOG) 2>&1; rc=$$?; \
	 cat $(LOG); \
	 if [ $$rc -ne 0 ]; then echo "render FAILED (rc=$$rc)"; exit 1; fi

verify:
	python3 verify_render.py --asset $(ASSET) --glb $(GLB) \
	    --frames $(FRAMES) --stats $(FRAMES)/stats.json \
	    --log $(LOG) --out $(DOWNLOAD) \
	    $(if $(filter su0303 scfeff,$(ASSET)),--textures $(BUILD)/$(ASSET)_textures.json)

# su0303 / scfeff: keep the download analysis.json (structure dump from
# analyze_glb.py) and the texture inventory (extract_textures.py) that
# verify_render.py merges into it + the README texture table.
ifneq ($(filter su0303 scfeff,$(ASSET)),)
verify: tex-inventory
.PHONY: tex-inventory
tex-inventory:
	python3 extract_textures.py $(GLB) --json $(BUILD)/$(ASSET)_textures.json \
	    > /dev/null
# keep the raw harness evidence next to the published frames (the
# previous session's copies would otherwise go stale)
	mkdir -p $(dir $(DOWNLOAD)/harness_$(ASSET).log) && cp $(LOG) $(DOWNLOAD)/harness_$(ASSET).log
	mkdir -p $(dir $(DOWNLOAD)/render_stats.json) && cp $(FRAMES)/stats.json $(DOWNLOAD)/render_stats.json
# scfeff: fresh structure dump for verify_render.py's texture merge
# (su0303 keeps its session-15 analysis.json)
ifeq ($(ASSET),scfeff)
	mkdir -p $(DOWNLOAD)
	python3 analyze_glb.py $(GLB) --json $(DOWNLOAD)/analysis.json > /dev/null
endif
endif

clean:
	rm -rf $(BUILD)

# ---- ASan + UBSan variant of the SAME pipeline ---------------------------
# The default rules above are UNCHANGED. This variant compiles the exact
# same sources (real main/gltf_wallpaper.c + main/gltf_tex.c + the linked
# GLB blob) with -fsanitize=address,undefined -fno-sanitize-recover=all
# and runs the same regression timeline into a separate frames dir. Any
# ASan finding (heap overflow, UAF, leak at exit) or UBSan finding (float
# cast overflow, signed overflow, bad shift...) aborts the run
# non-recoverably -> non-zero rc -> `san-render` fails. The san frames
# must also be BYTE-IDENTICAL to the plain -O2 frames (sanitizers must
# not change results), and verify_render.py re-checks them end-to-end.
SAN_BIN     := $(BUILD)/wp_render_harness_$(ASSET)_san
FRAMES_SAN  := $(FRAMES)_san
LOG_SAN     := $(BUILD)/harness_$(ASSET)_san.log

$(SAN_BIN): wp_render_harness.c $(ROOT)/main/gltf_wallpaper.c \
        $(ROOT)/main/gltf_tex.c $(ROOT)/main/include/gltf_wallpaper.h \
        $(ROOT)/main/private/gltf_tex.h \
        $(ROOT)/main/third_party/stb/stb_image.h $(FAKE_H) $(GLB_O)
	gcc -std=gnu11 -O1 -g -Wall -Wextra \
	    -fsanitize=address,undefined -fno-sanitize-recover=all \
	    -fno-omit-frame-pointer -o $@ \
	    -include fake/sdkconfig.h $(EXTRA_CFLAGS) \
	    -I fake -I $(ROOT)/main/include -I $(ROOT)/main/private \
	    -I $(ROOT)/main/third_party/cgltf -I $(ROOT)/main/third_party/stb \
	    wp_render_harness.c $(ROOT)/main/gltf_wallpaper.c \
	    $(ROOT)/main/gltf_tex.c $(GLB_O) -lm

$(FRAMES_SAN):
	mkdir -p $@

# Renders the regression timeline under the sanitizers; LeakSanitizer
# (ASan at exit) must also come back clean or this fails.
san-render: $(SAN_BIN) | $(FRAMES_SAN)
	@$(SAN_BIN) $(GLB) $(FRAMES_SAN) > $(LOG_SAN) 2>&1; rc=$$?; \
	 cat $(LOG_SAN); \
	 if [ $$rc -ne 0 ]; then echo "san render FAILED (rc=$$rc)"; exit 1; fi

# Full sanitizer regression: plain render (reference frames) + sanitized
# render + byte-identity between the two + the independent Python
# verification on the sanitizer-produced frames.
san: render san-render
	@ok=1; for f in $(FRAMES)/*.ppm; do \
	   cmp -s "$$f" "$(FRAMES_SAN)/$$(basename $$f)" || \
	     { echo "SAN DIFFERS: $$f"; ok=0; }; \
	 done; \
	 if [ $$ok -eq 1 ]; then echo "san frames byte-identical to plain frames"; \
	 else echo "san frames DIFFER from plain frames"; exit 1; fi
	@texargs=""; test -f $(BUILD)/$(ASSET)_textures.json && \
	   texargs="--textures $(BUILD)/$(ASSET)_textures.json"; \
	 python3 verify_render.py --asset $(ASSET) --glb $(GLB) \
	    --frames $(FRAMES_SAN) --stats $(FRAMES_SAN)/stats.json \
	    --log $(LOG_SAN) --out $(BUILD)/verify_san_$(ASSET) $$texargs

# ---- hostile-asset + lifecycle stress (see run_fuzz.py) ------------------
# `fuzz`:  script-generated hostile GLBs (cyclic/self-loop hierarchies,
# NaN/Inf data, >1024 nodes, corrupt/truncated PNGs, OOR indices, wrap
# boundaries, cap boundaries, wrong accessor shapes...) built into the
# REAL renderer under ASan+UBSan and driven through bake + render with
# a canary-guarded framebuffer; 10 s timeout per case (any longer = hang).
fuzz:
	python3 gen_fuzz_glbs.py --out $(BUILD)/fuzz
	python3 run_fuzz.py --out $(BUILD)/fuzz

# `stress`: lifecycle stress of the REAL shipped assets (room + su0303
# + scfeff): 1000x init/attach/detach under ASan (leak check), 1000x
# mode flapping ACTIVE/NIGHT_SLEEP/DAY_IDLE (fb canary-clean, night =
# no render), and a 3 h @ 2 fps long-run (21,600 frames) with
# byte-exact 20 s orbit periodicity verified against the period
# prediction.
stress:
	python3 run_fuzz.py --stress --out $(BUILD)/fuzz
