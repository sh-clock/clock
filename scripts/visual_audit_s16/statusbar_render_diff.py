#!/usr/bin/env python3
"""visual_audit_s16 step 3e: render expected statusbar lines with the real
font + harness equation, diff against the actual PNG bitmap."""
import re
import numpy as np
from PIL import Image

FONT_SRC = ("/home/z/my-project/repos/clock/scripts/visual_audit_s16/"
            "status_font_rows.txt")
tbl = {}
for line in open(FONT_SRC):
    m = re.match(r"/\* 0x[0-9A-F]+ '(.)' \*/ \{([0-9xXa-fA-F,]+)\}", line)
    if m:
        tbl[m.group(1)] = [int(v, 0) for v in m.group(2).split(",")]

def render(s):
    """128x32 bitmap exactly like the harness: gddram[page*128+col]=g[k],
    pixel(x,y) = bit (y%8) of gddram[(y/8)*128+x]."""
    bm = np.zeros((32, 128), bool)
    for i, ch in enumerate(s):
        col = i * 6
        for k, byte in enumerate(tbl.get(ch, [0]*5)):
            for r in range(8):
                if (byte >> r) & 1 and col + k < 128:
                    bm[r, col + k] = True   # page 0: rows 0..7
    return bm[:8, :]

sb = np.asarray(Image.open(
    "/home/z/my-project/download/snap_statusbar.png").convert("RGB"), dtype=np.int16)
actual = (sb[::4, ::4].sum(axis=2) < 128)

def diff(page, s):
    exp = render(s)
    act = actual[page*8:page*8+8, :]
    return int((exp != act).sum())

cands1 = ["GPS:100% +-8m", "GPS:100% +-9m", "GPS:100% +-18m",
          "GPS:75% +-8m", "GPS:50% +-8m", "GPS:100% +-4m",
          "GPS:100% +-12m", "GPS:100% +-16m"]
cands2 = ["C61:UP WIFI:84%", "C61:UP WIFI:80%", "C61:UP WIFI:88%"]
cands3 = ["ALARM:none", "ALARM:07:00", "ALARM:06:59", "ALARM:07:01",
          "ALARM:06:30", "ALARM:08:00", "ALARM:07:02"]

print("line1 candidates:")
for c in cands1:
    print(f"  '{c}' diff {diff(0, c)} px")
print("line2 candidates:")
for c in cands2:
    print(f"  '{c}' diff {diff(1, c)} px")
print("line3 candidates:")
for c in cands3:
    print(f"  '{c}' diff {diff(2, c)} px")

# exhaustive: search all ALARM:HH:MM
best = []
for h in range(24):
    for m in range(60):
        s = f"ALARM:{h:02d}:{m:02d}"
        d = diff(2, s)
        if d == 0:
            best.append(s)
print("exact-match ALARM strings:", best)
# exhaustive line1 GPS:%d%% +-%lum  (0-100%%, 1-99 m)
hits = []
for pct in range(0, 101, 5):
    for m in (1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 12, 14, 15, 16, 18, 20, 25, 30, 40, 50):
        s = f"GPS:{pct}% +-{m}m"
        if diff(0, s) == 0:
            hits.append(s)
print("exact-match GPS strings:", hits)
hits2 = []
for pct in range(0, 101):
    for s in (f"C61:UP WIFI:{pct}%", f"C61:DOWN WIFI:--"):
        if diff(1, s) == 0:
            hits2.append(s)
print("exact-match line2 strings:", hits2)
