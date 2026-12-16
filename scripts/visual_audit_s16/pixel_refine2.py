#!/usr/bin/env python3
"""visual_audit_s16 step 3c: fix statusbar decode, calendar faint text,
night-snap color census, active-snap #131318 ring."""
import os
import numpy as np
from PIL import Image

DL = "/home/z/my-project/download"
img = lambda p: np.asarray(Image.open(p).convert("RGB"), dtype=np.int16)

print("### statusbar decode: brute-force bit order + row offset")
sb = img(os.path.join(DL, "snap_statusbar.png"))
small = sb[::4, ::4]
dark = small.sum(axis=2) < 128
tbl = {
 ' ': [0,0,0,0,0], '!': [0,0,0x5F,0,0], '"': [0,7,0,7,0], '#': [0x14,0x7F,0x14,0x7F,0x14],
 '$': [0x24,0x2A,0x7F,0x2A,0x12], '%': [0x23,0x13,0x08,0x64,0x62], '&': [0x36,0x49,0x55,0x22,0x50],
 "'": [0,5,3,0,0], '(': [0,0x1C,0x22,0x41,0], ')': [0,0x41,0x22,0x1C,0], '*': [0x14,8,0x3E,8,0x14],
 '+': [8,8,0x3E,8,8], ',': [0,0x50,0x30,0,0], '-': [8,8,8,8,8], '.': [0,0x60,0x60,0,0],
 '/': [0x20,0x10,8,4,2], '0': [0x3E,0x51,0x49,0x45,0x3E], '1': [0,0x42,0x7F,0x40,0],
 '2': [0x42,0x61,0x51,0x49,0x46], '3': [0x21,0x41,0x45,0x4B,0x31], '4': [0x18,0x14,0x12,0x7F,0x10],
 '5': [0x27,0x45,0x45,0x45,0x39], '6': [0x3C,0x4A,0x49,0x49,0x30], '7': [1,0x71,9,5,3],
 '8': [0x36,0x49,0x49,0x49,0x36], '9': [6,0x49,0x49,0x29,0x1E], ':': [0,0x36,0x36,0,0],
 '<': [0,8,0x14,0x22,0x41], '=': [0x14,0x14,0x14,0x14,0x14], '>': [0x41,0x22,0x14,8,0],
 '?': [2,1,0x51,9,6], '@': [0x32,0x49,0x79,0x41,0x3E],
 'A': [0x7E,0x11,0x11,0x11,0x7E], 'B': [0x7F,0x49,0x49,0x49,0x36], 'C': [0x3E,0x41,0x41,0x41,0x22],
 'D': [0x7F,0x41,0x41,0x22,0x1C], 'E': [0x7F,0x49,0x49,0x49,0x41], 'F': [0x7F,0x09,0x09,0x09,0x01],
 'G': [0x3E,0x41,0x49,0x49,0x7A], 'H': [0x7F,0x08,0x08,0x08,0x7F], 'I': [0,0x41,0x7F,0x41,0],
 'J': [0x20,0x40,0x41,0x3F,0x01], 'K': [0x7F,0x08,0x14,0x22,0x41], 'L': [0x7F,0x40,0x40,0x40,0x40],
 'M': [0x7F,0x02,0x04,0x02,0x7F], 'N': [0x7F,0x04,0x08,0x10,0x7F], 'O': [0x3E,0x41,0x41,0x41,0x3E],
 'P': [0x7F,0x09,0x09,0x09,0x06], 'Q': [0x3E,0x41,0x51,0x21,0x5E], 'R': [0x7F,0x09,0x19,0x29,0x46],
 'S': [0x46,0x49,0x49,0x49,0x31], 'T': [0x01,0x01,0x7F,0x01,0x01], 'U': [0x3F,0x40,0x40,0x40,0x3F],
 'V': [0x1F,0x20,0x40,0x20,0x1F], 'W': [0x3F,0x40,0x38,0x40,0x3F], 'X': [0x63,0x14,0x08,0x14,0x63],
 'Y': [0x07,0x08,0x70,0x08,0x07], 'Z': [0x61,0x51,0x49,0x45,0x43],
}
def decode(band, flip):
    out, x = [], 0
    while x < band.shape[1]:
        while x < band.shape[1] and not band[:, x].any():
            x += 1
        if x >= band.shape[1]:
            break
        best = ('?', 999)
        for ch, cols in tbl.items():
            fit = 0
            for k in range(5):
                for r in range(7):
                    on = bool((cols[k] >> r) & 1)
                    if flip:
                        on = bool((cols[k] >> (6 - r)) & 1)
                    px = bool(band[r, x + k]) if x + k < band.shape[1] else False
                    if on != px:
                        fit += 1
            if x + 5 < band.shape[1] and band[:, x + 5].any():
                fit += 3
            if fit < best[1]:
                best = (ch, fit)
        out.append(best[0])
        x += 6
    return "".join(out), sum(1 for c in out if c.isalnum() or c in ":.%+-")

for off in (0, 1):
    for flip in (False, True):
        lines = []
        score = 0
        for i in range(4):  # 32 rows / 8 = 4 possible lines
            band = dark[i*8+off:i*8+off+7, :]
            if band.size == 0 or not band.any():
                lines.append("")
                continue
            s, sc = decode(band, flip)
            lines.append(s)
            score += sc
        print(f"off={off} flip={flip} score={score}: {lines}")

print("\n### snap_calendar: where are the (33,33,33) faint pixels?")
c = img(os.path.join(DL, "snap_calendar.png"))
m = (np.abs(c - np.array([33,33,33])).sum(axis=2) <= 3)
ys, xs = np.where(m)
if len(ys):
    print(f"  (33,33,33) bbox y {ys.min()}..{ys.max()} x {xs.min()}..{xs.max()} ({len(ys)} px)")
    # ASCII render of that region
    y0,y1,x0,x1 = ys.min(), ys.max()+1, xs.min(), xs.max()+1
    sub = m[y0:y1, x0:x1]
    for row in sub:
        print("   " + "".join("#" if v else "." for v in row))
# also colors slightly off (29,27,32) panel base vs any text
m2 = (np.abs(c - np.array([29,27,32])).sum(axis=2) <= 2) & (np.abs(c - np.array([33,33,33])).sum(axis=2) > 3)
ys2, xs2 = np.where(m2)
print(f"  panel-base px {int(m2.sum())}")

print("\n### snap_night color census (what is (255,224,224)?)")
n = img(os.path.join(DL, "snap_night.png"))
u = np.unique(n[n.sum(axis=2) > 0].reshape(-1,3), axis=0, return_counts=True)
census = sorted(zip(u[1], u[0].tolist()), reverse=True)[:8]
for cnt, col in census:
    m = (np.abs(n - np.array(col)).sum(axis=2) <= 6)
    ys, xs = np.where(m)
    print(f"  {col} x{int(cnt)}  bbox y {ys.min()}..{ys.max()} x {xs.min()}..{xs.max()}")

print("\n### snap_active #131318 ring geometry")
a = img(os.path.join(DL, "snap_active.png"))
m = (np.abs(a - np.array([19,19,24])).sum(axis=2) <= 3)
ys, xs = np.where(m)
print(f"  (19,19,24) px count {int(m.sum())}, bbox y {ys.min()}..{ys.max()} x {xs.min()}..{xs.max()}")
# row profile: which rows have the color and at what x ranges
for y in (0, 3, 5, 8, 200, 476, 479):
    xs = np.where(m[y])[0]
    if len(xs):
        print(f"  row {y}: x {xs.min()}..{xs.max()} ({len(xs)} px)")
    else:
        print(f"  row {y}: none")
