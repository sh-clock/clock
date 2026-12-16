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

ifeq ($(ASSET),su0303)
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

.PHONY: all wp_render_harness render verify clean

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
	    $(if $(filter su0303,$(ASSET)),--textures $(BUILD)/su0303_textures.json)

# su0303: keep the download analysis.json (structure dump from
# analyze_glb.py) and the texture inventory (extract_textures.py) that
# verify_render.py merges into it + the README texture table.
ifeq ($(ASSET),su0303)
verify: tex-inventory
.PHONY: tex-inventory
tex-inventory:
	python3 extract_textures.py $(GLB) --json $(BUILD)/su0303_textures.json \
	    > /dev/null
# keep the raw harness evidence next to the published frames (the
# previous session's copies would otherwise go stale)
	cp $(LOG) $(DOWNLOAD)/harness_su0303.log
	cp $(FRAMES)/stats.json $(DOWNLOAD)/render_stats.json
endif

clean:
	rm -rf $(BUILD)
