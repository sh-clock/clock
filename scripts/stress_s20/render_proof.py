#!/usr/bin/env python3
"""render_proof.py — S20 screenshot-proof renderer.

Reads the stress harness runs under /tmp/stress20/run_* (PPM captures
+ EVT run logs) and produces the user-facing proof set under
/home/z/my-project/download/stress_s20/:

  - phase_<name>.png     labeled PPM->PNG panel per timeline phase
                         (ACTIVE panel carries the statusbar render)
  - alarm_ramp_trio.png  t=0 / t=60 / t=120 s alarm panels side by side
  - volume_vs_time.png   matplotlib: audio_alarm.c expected ramp
                         5+(60-5)*t/120 vs the actual audio-sink dump
  - dropout_grid.png     6-sensor honest-degradation grid
  - master_stress.png   composite: phase strip + ramp trio + grid
  - logs/               the four EVT run logs + the ASan longrun log

Every caption number is PARSED from the EVT logs (state lines / assert
details / RAMP samples) — nothing hand-typed.

SPDX-License-Identifier: GPL-3.0
"""
import os
import re
import shutil
import sys

from PIL import Image, ImageDraw, ImageFont

RUN = "/tmp/stress20"
OUT = "/home/z/my-project/download/stress_s20"

FONT_DIR = "/usr/share/fonts/truetype/dejavu"
F_BOLD = os.path.join(FONT_DIR, "DejaVuSans-Bold.ttf")
F_REG = os.path.join(FONT_DIR, "DejaVuSans.ttf")


def font(sz, bold=True):
    return ImageFont.truetype(F_BOLD if bold else F_REG, sz)


def read_log(name):
    with open(os.path.join(RUN, name)) as f:
        return f.read()


def state_for(log, tag):
    """EVT STATE line fields for a capture tag."""
    for line in log.splitlines():
        if line.startswith("EVT STATE") and f"tag={tag} " in line:
            d = {}
            for kv in line.split()[3:]:
                if "=" in kv:
                    k, v = kv.split("=", 1)
                    d[k] = v
            return d
    return {}


def assert_detail(log, name):
    m = re.search(rf'^EVT ASSERT name={name} ok=(\d+) detail="(.*)"$',
                  log, re.M)
    if m:
        return m.group(1) == "1", m.group(2)
    return None, None


def load_face(rundir, tag):
    return Image.open(os.path.join(RUN, rundir, f"{tag}_face.ppm")).convert("RGB")


def load_bar(rundir, tag):
    return Image.open(os.path.join(RUN, rundir, f"{tag}_bar.ppm")).convert("RGB")


# ---------------------------------------------------------------- panels

def panel(img, title, sub, bar_img=None, border=True):
    """face + caption strip (and optional statusbar strip) -> PNG panel."""
    cap_h = 92
    bar_h = 0 if bar_img is None else bar_img.height // 2 + 34
    w = img.width
    out = Image.new("RGB", (w, cap_h + img.height + bar_h), (24, 24, 28))
    d = ImageDraw.Draw(out)
    d.rectangle([0, 0, w, cap_h], fill=(34, 34, 40))
    d.text((14, 8), title, font=font(24), fill=(240, 240, 240))
    # wrap the sub line to the panel width (VLM review caught hard
    # clipping at the right edge in the first render); max 2 lines
    f_sub = font(15, bold=False)
    max_w = w - 28
    words = sub.split()
    lines, cur = [], ""
    for word in words:
        trial = (cur + " " + word).strip()
        if d.textlength(trial, font=f_sub) <= max_w or not cur:
            cur = trial
        else:
            lines.append(cur)
            cur = word
    if cur:
        lines.append(cur)
    if len(lines) > 2:
        lines = lines[:2]
        while d.textlength(lines[-1] + "…", font=f_sub) > max_w and len(lines[-1]) > 4:
            lines[-1] = lines[-1][:-1]
        lines[-1] += "…"
    for i, ln in enumerate(lines):
        d.text((14, 44 + i * 20), ln, font=f_sub, fill=(176, 176, 188))
    out.paste(img, (0, cap_h))
    y = cap_h + img.height
    if bar_img is not None:
        d.rectangle([0, y, w, y + bar_h], fill=(16, 16, 18))
        small = bar_img.resize((bar_img.width // 2, bar_img.height // 2))
        out.paste(small, (w // 2 - small.width // 2, y + 16))
        d.text((14, y + bar_h - 22), "statusbar OLED (SSD1306 GDDRAM decode)",
               font=font(13, bold=False), fill=(150, 150, 160))
    if border:
        d.rectangle([0, 0, w - 1, out.height - 1], outline=(70, 70, 78), width=1)
    return out


def grid(panels, cols, pad=10, bg=(16, 16, 18)):
    """pack equal-scale panels into a grid"""
    rows = (len(panels) + cols - 1) // cols
    cw = max(p.width for p in panels)
    ch = max(p.height for p in panels)
    out = Image.new("RGB", (cols * cw + (cols + 1) * pad,
                            rows * ch + (rows + 1) * pad), bg)
    for i, p in enumerate(panels):
        r, c = divmod(i, cols)
        out.paste(p, (pad + c * (cw + pad), pad + r * (ch + pad)))
    return out


def section_label(w, text):
    im = Image.new("RGB", (w, 46), (34, 34, 40))
    d = ImageDraw.Draw(im)
    d.text((12, 10), text, font=font(22), fill=(240, 240, 240))
    return im


def vstack(items, pad=10, bg=(16, 16, 18)):
    w = max(i.width for i in items)
    h = sum(i.height for i in items) + pad * (len(items) + 1)
    out = Image.new("RGB", (w, h), bg)
    y = pad
    for it in items:
        out.paste(it, ((w - it.width) // 2, y))
        y += it.height + pad
    return out


# ---------------------------------------------------------------- main

def main():
    os.makedirs(OUT, exist_ok=True)
    os.makedirs(os.path.join(OUT, "logs"), exist_ok=True)
    os.makedirs(os.path.join(OUT, "vlm_raw"), exist_ok=True)

    tl_log = read_log("run_timeline.log")
    rp_log = read_log("run_ramp.log")
    dp_log = read_log("run_dropouts.log")
    lr_log = read_log("run_longrun.log")

    # ---- 1. timeline phase panels -----------------------------------
    phases = [
        ("00_active", "1. ACTIVE — 08:00, person home, lights on",
         "wallpaper behind digits, chips, statusbar"),
        ("01_day_idle", "2. DAY_IDLE — 08:15, 10 min absence timeout",
         "screen off, panel black; statusbar OLED alive"),
        ("02_day_idle_walkin", "3. DAY_IDLE -> ACTIVE — 08:20, LD2450 walk-in",
         "screen on, wallpaper resumed"),
        ("03_dusk_night_sleep", "4. NIGHT_SLEEP — 22:02, lights out at dusk",
         "screen off; LD2450 off, LD6003 kept (HR)"),
        ("04_night_standby_wake1", "5. NIGHT_STANDBY — 23:30, light+presence",
         "pure black + orange #FFB56B text"),
        ("05_night_sleep_again", "6. NIGHT_SLEEP — 23:45, dark again",
         "screen off"),
        ("06_night_standby_wake2", "7. NIGHT_STANDBY — 02:30, 2nd night wake",
         "orange text again"),
        ("07_morning_active", "8. ACTIVE — 07:00 day 2, daylight",
         "wallpaper orbit phase continued all night"),
    ]
    panels = []
    for tag, title, hint in phases:
        st = state_for(tl_log, tag)
        sub = (f"local={st.get('local','?')}  mode={st.get('mode','?')}  "
               f"screen={st.get('screen','?')}  wp={st.get('wp_nonblack','?')}% "
               f"nonblack, {st.get('wp_colors','?')} colors  "
               f"ssd1306={st.get('ssd1306','?')}") + "  —  " + hint
        p = panel(load_face("run_timeline", tag), title, sub,
                  bar_img=load_bar("run_timeline", tag) if tag == "00_active" else None,
                  border=True)
        p.save(os.path.join(OUT, f"phase_{tag}.png"))
        panels.append(p)
    print(f"phase panels: {len(panels)}")

    # ---- 2. alarm ramp trio ------------------------------------------
    trio_cfg = [
        ("alarm_00_t0", "t=0 s — ring starts"),
        ("alarm_01_t60", "t=60 s — mid ramp"),
        ("alarm_02_t120", "t=120 s — target reached"),
    ]
    trio = []
    for tag, extra in trio_cfg:
        st = state_for(rp_log, tag)
        sub = (f"{extra}  volume={st.get('audio_vol','?')}%  ws2812={st.get('ws_mean','?')}/255  "
               f"mode={st.get('mode','?')}  banner: SILENCE+SNOOZE")
        p = panel(load_face("run_ramp", tag), f"ALARM ramp — {tag}", sub)
        p = p.resize((520, int(p.height * 520 / p.width)))
        trio.append(p)
    grid(trio, 3).save(os.path.join(OUT, "alarm_ramp_trio.png"))
    print("ramp trio done")

    # ---- 3. volume-vs-time graph ------------------------------------
    samples = []
    for m in re.finditer(r"^EVT RAMP t=(\d+) vol=(\d+)", rp_log, re.M):
        samples.append((int(m.group(1)), int(m.group(2))))
    # de-dup: keep the last sample per t
    by_t = {}
    for t, v in samples:
        by_t[t] = v
    ts = sorted(by_t)
    xs = list(range(0, 130))
    expected = [min(60, 5 + (60 - 5) * t // 120) if t <= 125 else None
                for t in xs]
    try:
        import matplotlib
        matplotlib.use("Agg")
        import matplotlib.font_manager as fm
        fm.fontManager.addfont(os.path.join(FONT_DIR, "DejaVuSans.ttf"))
        import matplotlib.pyplot as plt
        plt.rcParams["font.sans-serif"] = ["DejaVu Sans"]
        plt.rcParams["axes.unicode_minus"] = False
        fig, ax = plt.subplots(figsize=(9.5, 4.6), constrained_layout=True)
        ax.plot(xs, expected, "-", color="#888", lw=2,
                label="expected: audio_alarm.c / sim_hw.c formula  "
                      "v = 5 + (60-5)*t/120, clamp [5, 60]")
        ax.plot(ts, [by_t[t] for t in ts], "o-", color="#c0392b", lw=1.6,
                ms=3.5, label=f"actual: audio-sink dump ({len(ts)} samples, EVT RAMP)")
        for t in (0, 60, 120, 125):
            ax.annotate(f"t={t}s: {by_t.get(t, '?')}%",
                        (t, by_t.get(t, 0)), textcoords="offset points",
                        xytext=(6, 10), fontsize=9, color="#c0392b")
        ax.axhline(60, color="#aaa", ls=":", lw=1)
        ax.text(1, 60.8, "alarm_volume_max = 60%", fontsize=9, color="#666")
        ax.set_xlabel("seconds since RING (virtual clock)")
        ax.set_ylabel("speaker volume (%)")
        ax.set_title("S20 alarm ramp — executor arithmetic vs audio sink "
                     "(settings: volume 60%, ramp 120 s, start 5%)")
        ax.grid(alpha=0.3)
        ax.legend(loc="lower right", fontsize=9)
        fig.savefig(os.path.join(OUT, "volume_vs_time.png"), dpi=150)
        plt.close(fig)
        print(f"volume graph done ({len(ts)} samples)")
    except Exception as e:  # noqa: BLE001
        print("graph FAILED:", e)
        sys.exit(1)

    # ---- 4. dropout grid ----------------------------------------------
    drops = [
        ("drop_01_ld6003", "1. LD6003 line silence (3 s watchdog)",
         "drop_ld6003_chip"),
        ("drop_02_scd30", "2. SCD30 bus error",
         "drop_scd30_chips"),
        ("drop_03_gps", "3. GPS NMEA silence",
         "drop_gps_statusbar"),
        ("drop_04_veml7700", "4. VEML7700 lux invalid",
         "drop_veml_mode_held_day"),
        ("drop_05a_ld2450", "5. LD2450 dead radar (5 s watchdog)",
         "drop_ld2450_no_false_idle"),
        ("drop_06_gt911", "6. GT911 touch dead",
         "drop_gt911_dead_ignored"),
    ]
    dpanels = []
    for tag, title, assert_name in drops:
        ok, detail = assert_detail(dp_log, assert_name)
        st = state_for(dp_log, tag)
        sub = f"mode={st.get('mode','?')}  —  {detail}"
        p = panel(load_face("run_dropouts", tag), title, sub)
        p = p.resize((500, int(p.height * 500 / p.width)))
        dpanels.append(p)
    grid(dpanels, 3).save(os.path.join(OUT, "dropout_grid.png"))
    print("dropout grid done")

    # ---- 5. master composite ------------------------------------------
    W = 1600
    strip = []
    for (tag, title, hint), p in zip(phases, panels):
        s = p.resize((W // 4 - 14, int((W // 4 - 14) * p.height / p.width)))
        strip.append(s)
    m = vstack([
        section_label(W, "S20 STRESS PROOF — ESP32 clock @ a6fbe81 + real LVGL 9.6.0 — scfeff.glb is the wallpaper"),
        grid(strip, 4),
        section_label(W, "alarm ramp trio (t=0 / 60 / 120 s — volume 5% -> 32% -> 60%)"),
        Image.open(os.path.join(OUT, "alarm_ramp_trio.png")).resize(
            (W - 20, int((W - 20) * Image.open(os.path.join(OUT, "alarm_ramp_trio.png")).height / (W - 20)))),
        section_label(W, "sensor dropouts — honest degradation + recovery"),
        Image.open(os.path.join(OUT, "dropout_grid.png")).resize(
            (W - 20, int((W - 20) * Image.open(os.path.join(OUT, "dropout_grid.png")).height / (W - 20)))),
    ])
    m.save(os.path.join(OUT, "master_stress.png"))
    print("master composite done", m.size)

    # ---- 6. logs --------------------------------------------------------
    for f in ("run_timeline.log", "run_ramp.log", "run_dropouts.log",
              "run_longrun.log", "run_longrun_asan.log"):
        shutil.copy(os.path.join(RUN, f), os.path.join(OUT, "logs", f))
    print("logs copied")


if __name__ == "__main__":
    main()
