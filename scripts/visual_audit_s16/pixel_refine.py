#!/usr/bin/env python3
"""visual_audit_s16 step 3b: refined pixel checks + exact statusbar decode."""
import os
import numpy as np
from PIL import Image

DL = "/home/z/my-project/download"
OUT = "/home/z/my-project/download/visual_audit_s16"
CROPS = os.path.join(OUT, "crops")
img = lambda p: np.asarray(Image.open(p).convert("RGB"), dtype=np.int16)

print("### snap_active wallpaper rect (why corners are #131318)")
a = img(os.path.join(DL, "snap_active.png"))
pure_black = (a.sum(axis=2) == 0)
ys, xs = np.where(pure_black)
print(f"pure-black bbox y {ys.min()}..{ys.max()} x {xs.min()}..{xs.max()} "
      f"({pure_black.sum()} px of 384000)")
# thickness of the non-black ring: count rows that are fully non-black
row_all_nb = [y for y in range(480) if not pure_black[y].any()]
print(f"rows with ZERO pure-black px: {len(row_all_nb)}"
      + (f" -> {row_all_nb}" if len(row_all_nb) < 12 else " (spread)"))

print("\n### snap_night background + text color")
n = img(os.path.join(DL, "snap_night.png"))
print("corners:", n[0,0].tolist(), n[0,-1].tolist(), n[-1,0].tolist(), n[-1,-1].tolist())
nonb = n[n.sum(axis=2) > 0]
for q in (50, 75, 90, 99):
    print(f"  text px p{q} RGB: {np.percentile(nonb, q, axis=0).astype(int).tolist()}")
# background = everything that is not text: sample a large empty area
print("  bg sample (x 0..600, y 300..470) unique:",
      np.unique(n[300:470, 0:600].reshape(-1,3), axis=0)[:5].tolist())

print("\n### su0303 near-grayscale (RGB565 quantization tolerance)")
worst = 0
for i in (0, 10, 20, 30):
    f = img(os.path.join(DL, "gltf_wallpaper_su0303", f"frame_{i:04d}.png"))
    d = max(int(np.abs(f[:,:,0]-f[:,:,2]).max()), int(np.abs(f[:,:,1]-f[:,:,0]).max()))
    worst = max(worst, d)
    print(f"  frame {i}: max |R-B| {int(np.abs(f[:,:,0]-f[:,:,2]).max())}, "
          f"max |G-R| {int(np.abs(f[:,:,1]-f[:,:,0]).max())}, "
          f"sample colors {np.unique(f.reshape(-1,3), axis=0)[:4].tolist()}")
print(f"  -> chroma spread {worst} (RGB565: R/B 5-bit, G 6-bit -> up to ~8 units gray tint)")

print("\n### room frame_0000 black-region location (VLM: 'large black LEFT area')")
f0 = img(os.path.join(DL, "gltf_wallpaper", "frame_0000.png"))
black = (f0.sum(axis=2) == 0)
thirds = [black[:, i*200//3:(i+1)*200//3].mean() for i in range(3)]
print(f"  black fraction left/mid/right thirds: "
      f"{thirds[0]:.2f}/{thirds[1]:.2f}/{thirds[2]:.2f}")
rows = [black[i*30:(i+1)*30, :].mean() for i in range(4)]
print(f"  black fraction top..bottom quarters: "
      f"{rows[0]:.2f}/{rows[1]:.2f}/{rows[2]:.2f}/{rows[3]:.2f}")

print("\n### snap_calendar text inside the 130x130 panel")
c = img(os.path.join(DL, "snap_calendar.png"))
panel = c[350:480, 335:465]
inner = panel[8:-8, 8:-8]
ink = np.abs(inner - inner[0,0]).sum(axis=2) > 60
if ink.any():
    ys, xs = np.where(ink)
    print(f"  ink px {int(ink.sum())}, bbox y {ys.min()+358}..{ys.max()+358} "
          f"x {xs.min()+343}..{xs.max()+343}")
    print("  ink colors:", np.unique(inner[ink], axis=0)[:4].tolist())
else:
    print("  no ink found inside panel")

print("\n### snap_settings QR exact bbox + pass-code text")
st = img(os.path.join(DL, "snap_settings.png"))
white = (st > 240).all(axis=2)
roww = white.sum(axis=1)
dense_rows = np.where(roww > 30)[0]
print(f"QR dense-white rows {dense_rows.min()}..{dense_rows.max()} "
      f"({dense_rows.max()-dense_rows.min()+1} px tall), "
      f"columns 337..436 (100 px wide)")
# pass-code label: text left of QR in the pairing row
zone = st[210:370, 60:330]
ink = (np.abs(zone - np.array([29,27,32])).sum(axis=2) > 60) & \
      (zone.sum(axis=2) > 150)
ys, xs = np.where(ink)
print(f"pairing-text ink bbox y {ys.min()+210}..{ys.max()+210} "
      f"x {xs.min()+60}..{xs.max()+60}, {int(ink.sum())} px")

print("\n### statusbar EXACT decode from the 1bpp bitmap (5x7 font match)")
sb = img(os.path.join(DL, "snap_statusbar.png"))
small = sb[::4, ::4]           # 512x128 -> 128x32
dark = small.sum(axis=2) < 128  # on-pixels
# 5x7 font table (public-domain LCD font, same as status_font.c)
FONT = {
 ' ':0b0000000000000000000000000,
}
rows5 = {
 ' ': "00000 00000 00000 00000 00000 00000 00000",
}
# build from the standard table bit patterns: byte per column, bit0 = row0
tbl = {
 ' ': [0,0,0,0,0], '!': [0,0,0x5F,0,0], '"': [0,7,0,7,0], '#': [0x14,0x7F,0x14,0x7F,0x14],
 '$': [0x24,0x2A,0x7F,0x2A,0x12], '%': [0x23,0x13,0x08,0x64,0x62], '&': [0x36,0x49,0x55,0x22,0x50],
 "'": [0,5,3,0,0], '(': [0,0x1C,0x22,0x41,0], ')': [0,0x41,0x22,0x1C,0], '*': [0x14,8,0x3E,8,0x14],
 '+': [8,8,0x3E,8,8], ',': [0,0x50,0x30,0,0], '-': [8,8,8,8,8], '.': [0,0x60,0x60,0,0],
 '/': [0x20,0x10,8,4,2], '0': [0x3E,0x51,0x49,0x45,0x3E], '1': [0,0x42,0x7F,0x40,0],
 '2': [0x42,0x61,0x51,0x49,0x46], '3': [0x21,0x41,0x45,0x4B,0x31], '4': [0x18,0x14,0x12,0x7F,0x10],
 '5': [0x27,0x45,0x45,0x45,0x39], '6': [0x3C,0x4A,0x49,0x49,0x30], '7': [1,0x71,9,5,3],
 '8': [0x36,0x49,0x49,0x49,0x36], '9': [6,0x49,0x49,0x29,0x1E], ':': [0,0x36,0x36,0,0],
 ';': [0,0x56,0x36,0,0], '<': [0,8,0x14,0x22,0x41], '=': [0x14,0x14,0x14,0x14,0x14],
 '>': [0x41,0x22,0x14,8,0], '?': [2,1,0x51,9,6], '@': [0x32,0x49,0x79,0x41,0x3E],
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
def decode_line(line_rows):
    """line_rows: 8 rows x 128 cols bool, glyph = 5 cols + 1 sep."""
    out = []
    x = 0
    while x < 128:
        # find start of next glyph (any lit col)
        while x < 128 and not line_rows[:, x].any():
            x += 1
        if x >= 128:
            break
        best = ('?', 99)
        for ch, cols in tbl.items():
            # glyph cols
            fit = 0
            for k in range(5):
                cx = x + k
                for r in range(8):
                    on = bool((cols[k] >> r) & 1) if r < 7 else False
                    px = bool(line_rows[r, cx]) if cx < 128 else False
                    if on != px:
                        fit += 1
            # separator col
            if x + 5 < 128 and line_rows[:, x+5].any():
                fit += 2
            if fit < best[1]:
                best = (ch, fit)
        out.append(best[0])
        x += 6
    return "".join(out)

for i, name in enumerate(("line1", "line2", "line3")):
    band = dark[i*8+1:i*8+8, :]  # skip the 1px gap row; 7 rows used
    # need 8 rows for indexing safety; pad
    band = np.vstack([band, np.zeros((1,128), bool)])
    print(f"  {name}: '{decode_line(band)}'")
