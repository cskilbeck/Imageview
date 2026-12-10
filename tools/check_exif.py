#!/usr/bin/env python3
"""
Check EXIF orientation handling: loads build/test_images/exif/orientation_{1..8}.jpg in a
running automation instance and checks each displays as 120x80 with red top-left.
Every fixture is stored pre-transformed so that a correct viewer shows the same image.

    python tools/check_exif.py [--answer yes|no]    (--answer: click this in EXIF prompts)
"""
import json
import os
import subprocess
import sys
import tempfile
import time

REPO = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
IVCTL = [sys.executable, os.path.join(REPO, "tools", "ivctl.py"), "--raw"]


def iv(*args):
    out = subprocess.run(IVCTL + [str(a) for a in args], capture_output=True, text=True).stdout
    return json.loads(out)


def pixel(png, x, y):
    out = subprocess.run(["magick", png, "-format", f"%[pixel:p{{{x},{y}}}]", "info:"], capture_output=True,
                         text=True).stdout
    return out.strip()


def is_color(magick_pixel, rgb):
    """magick_pixel like 'srgba(254,0,0,1)' or 'srgb(100%,0%,0%)'"""
    nums = magick_pixel[magick_pixel.index("(") + 1:magick_pixel.index(")")].split(",")[:3]
    vals = []
    for n in nums:
        n = n.strip()
        if n.endswith("%"):
            vals.append(float(n[:-1]) * 255.0 / 100.0)
        else:
            vals.append(float(n))
    return all(abs(v - c) < 40 for v, c in zip(vals, rgb))


def main():
    answer = None
    if "--answer" in sys.argv:
        idx = sys.argv.index("--answer")
        if idx + 1 >= len(sys.argv):
            print("--answer requires yes or no", file=sys.stderr)
            return 2
        answer = sys.argv[idx + 1]
    failures = 0
    with tempfile.TemporaryDirectory() as tmp:
        for o in range(1, 9):
            path = os.path.join(REPO, "build", "test_images", "exif", f"orientation_{o}.jpg")
            iv("load", path)
            prompts = 0
            deadline = time.time() + 5
            while time.time() < deadline:
                d = iv("dialogs")
                if d.get("dialogs"):
                    prompts += 1
                    if answer:
                        iv("dialog_click", "Yes" if answer == "yes" else "No")
                        time.sleep(0.2)
                        continue
                    break
                if iv("idle").get("idle"):
                    break
                time.sleep(0.05)
            iv("wait_idle", 5000)
            s = iv("state")
            f = s["current_file"]
            r = s["view"]["current_rect"]
            shot = os.path.join(tmp, f"o{o}.png")
            iv("screenshot", shot)
            # sample the centre of the top-left and bottom-right quadrants of the displayed image
            tl = pixel(shot, int(r["x"] + r["w"] / 4), int(r["y"] + r["h"] / 4))
            br = pixel(shot, int(r["x"] + r["w"] * 3 / 4), int(r["y"] + r["h"] * 3 / 4))
            size = f"{s['view']['texture_width']}x{s['view']['texture_height']}"
            ok = size == "120x80" and is_color(tl, (255, 0, 0)) and is_color(br, (255, 255, 255))
            failures += 0 if ok else 1
            print(f"orientation {o}: {'OK  ' if ok else 'FAIL'} size={size} top-left={tl} bottom-right={br} prompts={prompts}"
                  f" file={os.path.basename(f['filename']) if f else None}")
    print("all ok" if failures == 0 else f"{failures} failed")
    return 1 if failures else 0


if __name__ == "__main__":
    sys.exit(main())
