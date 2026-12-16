#!/usr/bin/env python3
"""visual_audit_s16 step 3d: exact statusbar decode using the REAL font
table extracted from main/status_font.c (bit0 = top pixel)."""
import re
import numpy as np
from PIL import Image

FONT_SRC = ("/home/z/my-project/repos/clock/scripts/visual_audit_s16/"
            "status_font_rows.txt")
tbl = {}
for line in open(FONT_SRC):
    m = re.match(r"/\* 0x[0-9A-F]+ '(.|\s)' \*/ \{([0-9xXa-fA-F,]+)\}", line)
    if not m:
        m = re.match(r"/\* 0x[0-9A-F]+ '(.)' \*/ \{([0-9xXa-fA-F,]+)\}", line)
    if m:
        ch, cols = m.group(1), [int(v, 0) for v in m.group(2).split(",")]
        tbl[ch] = cols
print(f"loaded {len(tbl)} glyphs from status_font.c")

sb = np.asarray(Image.open(
    "/home/z/my-project/download/snap_statusbar.png").convert("RGB"), dtype=np.int16)
small = sb[::4, ::4]
dark = small.sum(axis=2) < 128

def decode(band):
    out, x = [], 0
    W = band.shape[1]
    while x < W:
        while x < W and not band[:, x].any():
            x += 1
        if x >= W:
            break
        best = ('?', 999)
        for ch, cols in tbl.items():
            fit = 0
            for k in range(5):
                for r in range(8):
                    on = bool((cols[k] >> r) & 1)
                    px = bool(band[r, x + k]) if x + k < W else False
                    if on != px:
                        fit += 1
            if x + 5 < W and band[:, x + 5].any():
                fit += 3
            if fit < best[1]:
                best = (ch, fit)
        out.append((best[0], best[1]))
        x += 6
    return "".join(c for c, _ in out), max(e for _, e in out)

for p in range(4):
    band = dark[p*8:p*8+8, :]
    if not band.any():
        continue
    s, err = decode(band)
    print(f"page {p} (line {p+1}): '{s}'  (worst glyph mismatch {err}/40 px)")
