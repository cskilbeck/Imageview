"""Make resources/imageview.ico from resources/icon_source.png.

The source is a rounded square on an off-white background with a soft drop shadow. The square is
cut out with an anti-aliased mask taken from the image itself (strongly coloured = inside; the
shape is convex so each row/column is filled between its first and last edge crossing), shaved
by a couple of pixels so none of the background-blended rim survives, then resampled premultiplied
to each icon size. Every size is stored as PNG (fine for Vista onwards).

usage: python tools/make_icon.py resources/icon_source.png resources/imageview.ico <preview_dir>
needs: numpy, Pillow"""
import io, struct, sys
import numpy as np
from PIL import Image

SRC, OUT, PREVIEW = sys.argv[1:4]
SIZES = [16, 20, 24, 32, 40, 48, 64, 96, 128, 256]
INSET = 2.5          # source pixels shaved off the edge (the anti-aliased rim is blended with the white background)
FILL = 0.94          # fraction of the icon the square occupies
THRESHOLD = 0.45     # saturation threshold for "inside the square"

with Image.open(SRC) as src_im:
    rgb = np.asarray(src_im.convert("RGB")).astype(np.float64)
H, W, _ = rgb.shape
mx = rgb.max(2)
sat = (mx - rgb.min(2)) / np.maximum(mx, 1)


def edges(lines):
    """sub-pixel first and last threshold crossing of each line (nan if none)"""
    n, length = lines.shape
    lo = np.full(n, np.nan)
    hi = np.full(n, np.nan)
    for i in range(n):
        line = lines[i]
        idx = np.nonzero(line >= THRESHOLD)[0]
        if len(idx) < 50:
            continue
        a = idx[0]
        if a > 0:
            lo[i] = a - 1 + (THRESHOLD - line[a - 1]) / max(line[a] - line[a - 1], 1e-6)
        else:
            lo[i] = 0
        b = idx[-1]
        if b < length - 1:
            hi[i] = b + (line[b] - THRESHOLD) / max(line[b] - line[b + 1], 1e-6)
        else:
            hi[i] = length - 1
    return lo, hi


def smooth(v, k=7):
    out = v.copy()
    good = ~np.isnan(v)
    for i in np.nonzero(good)[0]:
        a, b = max(0, i - k // 2), min(len(v), i + k // 2 + 1)
        w = v[a:b]
        w = w[~np.isnan(w)]
        out[i] = np.median(w)
    return out


left, right = (smooth(e) for e in edges(sat))          # per row
top, bottom = (smooth(e) for e in edges(sat.T))        # per column

xs = np.arange(W)[None, :]
ys = np.arange(H)[:, None]


def coverage(pos, lo, hi):
    # fraction of each pixel inside [lo + inset, hi - inset] (box filter of a hard edge)
    lo = (lo + INSET)[:, None] if lo.ndim == 1 else lo
    hi = (hi - INSET)[:, None] if hi.ndim == 1 else hi
    c = np.minimum(pos + 0.5, hi) - np.maximum(pos - 0.5, lo)
    return np.nan_to_num(np.clip(c, 0, 1))


alpha_h = coverage(xs, left, right)                    # rows x cols
# per column: coverage of each row index between top[x] and bottom[x]
c = np.minimum(ys + 0.5, (bottom - INSET)[None, :]) - np.maximum(ys - 0.5, (top + INSET)[None, :])
alpha_v = np.nan_to_num(np.clip(c, 0, 1))
alpha = np.minimum(alpha_h, alpha_v)

ys_in, xs_in = np.nonzero(alpha > 0)
x0, x1, y0, y1 = xs_in.min(), xs_in.max() + 1, ys_in.min(), ys_in.max() + 1
print(f"square {x0}..{x1} x {y0}..{y1} ({x1 - x0}x{y1 - y0})")

rgba = np.dstack([rgb, alpha * 255]).round().clip(0, 255).astype(np.uint8)
cut = Image.fromarray(rgba[y0:y1, x0:x1], "RGBA")
side = max(cut.size)
pad = int(round(side * (1 / FILL - 1) / 2))
canvas = Image.new("RGBA", (side + 2 * pad, side + 2 * pad), (0, 0, 0, 0))
canvas.paste(cut, (pad + (side - cut.size[0]) // 2, pad + (side - cut.size[1]) // 2))
canvas.save(f"{PREVIEW}/master.png")

# premultiplied resample so the transparent pixels' colour can't bleed in
pre = canvas.convert("RGBa")
images = {s: pre.resize((s, s), Image.LANCZOS, reducing_gap=3.0).convert("RGBA") for s in SIZES}

entries, blobs = [], []
for s in SIZES:
    buf = io.BytesIO()
    images[s].save(buf, "PNG", optimize=True)
    blobs.append(buf.getvalue())
offset = 6 + 16 * len(SIZES)
header = struct.pack("<HHH", 0, 1, len(SIZES))
for s, blob in zip(SIZES, blobs):
    header += struct.pack("<BBBBHHII", s % 256, s % 256, 0, 0, 1, 32, len(blob), offset)
    offset += len(blob)
with open(OUT, "wb") as f:
    f.write(header + b"".join(blobs))
print(f"wrote {OUT}: {', '.join(map(str, SIZES))} ({offset} bytes)")

# preview: every size on light and dark backgrounds, small ones also at 4x nearest
sheet = Image.new("RGB", (1100, 700), (255, 255, 255))
sheet.paste((32, 32, 32), (0, 350, 1100, 700))
x = 10
for s in SIZES:
    for y0_ in (10, 360):
        sheet.paste(images[s], (x, y0_), images[s])
    x += s + 10
x = 10
for s in (16, 24, 32, 48):
    big = images[s].resize((s * 4, s * 4), Image.NEAREST)
    sheet.paste(big, (x, 140), big)
    sheet.paste(big, (x, 490), big)
    x += s * 4 + 10
sheet.save(f"{PREVIEW}/preview.png")
