#!/usr/bin/env python3
"""
Generate test images for driving ImageView with tools/ivctl.py.

    python tools/make_test_images.py [OUTDIR]      (default: build/test_images)

Creates:
    cache/      20 1500x1500 images (9MB decoded each) for cache limit tests
    nav_bad/    10 images with an undecodable one in the middle
    bigfolder/  20000 files (one real) to make folder scans slow
    basic/      a few small images with known pixel values (PNG, BMP, alpha)
    nav/        30 numbered solid-colour PNGs for next/prev/cache testing
    edge/       oversized (>16384px), truncated, zero-byte and not-an-image files
    exif/       JPEGs with EXIF orientation 1..8 (needs ImageMagick 'magick' on PATH)

Pixel values are deterministic so tests can check colours in screenshots and via
the crosshair RGB readout.
"""

import os
import shutil
import struct
import subprocess
import sys
import zlib

REPO = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))


def write_png(path, width, height, pixel_fn, alpha=True):
    """pixel_fn(x, y) -> (r, g, b[, a])"""
    channels = 4 if alpha else 3
    rows = bytearray()
    for y in range(height):
        rows.append(0)  # filter: none
        for x in range(width):
            p = pixel_fn(x, y)
            rows.extend(p[:channels] if len(p) >= channels else tuple(p) + (255,))
    write_png_raw(path, width, height, bytes(rows), alpha)


def write_png_raw(path, width, height, raw_rows, alpha=True):
    def chunk(tag, data):
        c = struct.pack(">I", len(data)) + tag + data
        return c + struct.pack(">I", zlib.crc32(tag + data) & 0xFFFFFFFF)

    color_type = 6 if alpha else 2
    ihdr = struct.pack(">IIBBBBB", width, height, 8, color_type, 0, 0, 0)
    data = b"\x89PNG\r\n\x1a\n" + chunk(b"IHDR", ihdr) + chunk(b"IDAT", zlib.compress(raw_rows, 9)) + chunk(b"IEND", b"")
    with open(path, "wb") as f:
        f.write(data)


def write_solid_png(path, width, height, rgba):
    row = b"\x00" + bytes(rgba) * width
    write_png_raw(path, width, height, row * height, alpha=True)


def write_bmp(path, width, height, pixel_fn):
    row_size = (width * 3 + 3) & ~3
    pixels = bytearray()
    for y in range(height - 1, -1, -1):  # bottom-up
        row = bytearray()
        for x in range(width):
            r, g, b = pixel_fn(x, y)[:3]
            row.extend((b, g, r))
        row.extend(b"\x00" * (row_size - len(row)))
        pixels.extend(row)
    header = struct.pack("<2sIHHI", b"BM", 54 + len(pixels), 0, 0, 54)
    info = struct.pack("<IiiHHIIiiII", 40, width, height, 1, 24, 0, len(pixels), 2835, 2835, 0, 0)
    with open(path, "wb") as f:
        f.write(header + info + pixels)


def add_exif_orientation(jpeg_path, orientation):
    """insert a minimal APP1 Exif segment (IFD0 with just Orientation) after SOI"""
    with open(jpeg_path, "rb") as f:
        data = f.read()
    assert data[:2] == b"\xff\xd8", "not a jpeg"
    tiff = b"II*\x00" + struct.pack("<I", 8)                    # little endian, IFD0 at offset 8
    tiff += struct.pack("<H", 1)                                 # 1 entry
    tiff += struct.pack("<HHIHH", 0x0112, 3, 1, orientation, 0)  # Orientation, SHORT, count 1, value
    tiff += struct.pack("<I", 0)                                 # no next IFD
    payload = b"Exif\x00\x00" + tiff
    app1 = b"\xff\xe1" + struct.pack(">H", len(payload) + 2) + payload
    with open(jpeg_path, "wb") as f:
        f.write(data[:2] + app1 + data[2:])


def hsv_color(i, n):
    import colorsys
    r, g, b = colorsys.hsv_to_rgb(i / n, 0.8, 0.9)
    return (int(r * 255), int(g * 255), int(b * 255), 255)


def main():
    out = sys.argv[1] if len(sys.argv) > 1 else os.path.join(REPO, "build", "test_images")
    for sub in ("basic", "nav", "edge", "exif"):
        os.makedirs(os.path.join(out, sub), exist_ok=True)

    # basic: known pixels
    basic = os.path.join(out, "basic")
    write_solid_png(os.path.join(basic, "red_64x48.png"), 64, 48, (255, 0, 0, 255))
    # quadrants: TL red, TR green, BL blue, BR white - makes flips/rotations visible
    write_png(os.path.join(basic, "quadrants_200x100.png"), 200, 100,
              lambda x, y: [(255, 0, 0, 255), (0, 255, 0, 255), (0, 0, 255, 255), (255, 255, 255, 255)]
              [(1 if x >= 100 else 0) + (2 if y >= 50 else 0)])
    write_png(os.path.join(basic, "gradient_256x256.png"), 256, 256, lambda x, y: (x, y, 128, 255))
    write_png(os.path.join(basic, "alpha_128x64.png"), 128, 64, lambda x, y: (0, 128, 255, x * 2))
    write_bmp(os.path.join(basic, "quadrants_80x60.bmp"), 80, 60,
              lambda x, y: [(255, 0, 0), (0, 255, 0), (0, 0, 255), (255, 255, 255)]
              [(1 if x >= 40 else 0) + (2 if y >= 30 else 0)])

    # nav: lots of files for next/prev and the cache
    nav = os.path.join(out, "nav")
    n = 30
    for i in range(n):
        write_solid_png(os.path.join(nav, f"img_{i + 1:02d}.png"), 320 + i, 240, hsv_color(i, n))

    # edge cases
    edge = os.path.join(out, "edge")
    write_solid_png(os.path.join(edge, "huge_17000x100.png"), 17000, 100, (10, 200, 30, 255))
    write_solid_png(os.path.join(edge, "tall_100x20000.png"), 100, 20000, (200, 10, 30, 255))
    good = os.path.join(edge, "_good.png")
    write_png(good, 300, 300, lambda x, y: (x % 256, y % 256, 0, 255))
    with open(good, "rb") as f:
        data = f.read()
    with open(os.path.join(edge, "truncated.png"), "wb") as f:
        f.write(data[: len(data) // 2])
    os.remove(good)
    with open(os.path.join(edge, "zero_bytes.png"), "wb"):
        pass
    with open(os.path.join(edge, "not_an_image.png"), "w") as f:
        f.write("this is not a png\n")
    write_solid_png(os.path.join(edge, "name with spaces & ünïcödé.png"), 50, 50, (255, 128, 0, 255))

    # cache: 20 images of ~9MB decoded each, for testing the cache size limit
    cache = os.path.join(out, "cache")
    os.makedirs(cache, exist_ok=True)
    for i in range(20):
        p = os.path.join(cache, f"big_{i + 1:02d}.png")
        if not os.path.exists(p):
            write_solid_png(p, 1500, 1500, hsv_color(i, 20))

    # nav_bad: 10 good images with a truncated one in the middle
    nav_bad = os.path.join(out, "nav_bad")
    os.makedirs(nav_bad, exist_ok=True)
    for i in range(10):
        write_solid_png(os.path.join(nav_bad, f"img_{i + 1:02d}.png"), 200, 150, hsv_color(i, 10))
    with open(os.path.join(nav_bad, "img_05b.png"), "wb") as f:
        f.write(b"definitely not a png\n" * 100)    # (a truncated PNG still decodes, partially)

    # big folder: lots of (empty) files so a folder scan takes a measurable time
    big = os.path.join(out, "bigfolder")
    os.makedirs(big, exist_ok=True)
    big_count = 20000
    if len(os.listdir(big)) < big_count:
        for i in range(big_count):
            p = os.path.join(big, f"f{i:05d}.png")
            if not os.path.exists(p):
                with open(p, "wb"):
                    pass
    write_solid_png(os.path.join(big, "f00000.png"), 64, 64, (0, 200, 200, 255))

    # exif orientation: the stored pixels are pre-transformed so that a viewer which
    # applies the orientation tag correctly ALWAYS shows the canonical image:
    # 120x80, red top-left quadrant, blue bottom-left, white right half
    exif = os.path.join(out, "exif")
    magick = shutil.which("magick")
    if magick:
        # orientation tag -> ImageMagick op that produces the stored pixels from the canonical image
        inverse_ops = {
            1: [],
            2: ["-flop"],
            3: ["-rotate", "180"],
            4: ["-flip"],
            5: ["-transpose"],
            6: ["-rotate", "-90"],
            7: ["-transverse"],
            8: ["-rotate", "90"],
        }
        for stale in os.listdir(exif):
            if stale.startswith("orientation_") and stale.endswith(".jpg"):
                os.remove(os.path.join(exif, stale))
        src = os.path.join(exif, "_src.png")
        write_png(src, 120, 80,
                  lambda x, y: (255, 0, 0, 255) if (x < 60 and y < 40) else ((0, 0, 255, 255) if x < 60 else (255, 255, 255, 255)),
                  alpha=False)
        for orientation, ops in inverse_ops.items():
            dst = os.path.join(exif, f"orientation_{orientation}.jpg")
            subprocess.run([magick, src] + ops + ["-strip", "-quality", "95", dst], check=True)
            add_exif_orientation(dst, orientation)
        os.remove(src)
        print("exif: generated 8 JPEGs (all should display as red top-left, 120x80)")
    else:
        print("exif: skipped (ImageMagick 'magick' not on PATH)")

    print(f"test images written to {out}")


if __name__ == "__main__":
    main()
