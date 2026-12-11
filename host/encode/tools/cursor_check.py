#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Check the cursor/overlay compositing path on two swag-capbench dumps of the same SDR pattern run:

  cursor_check.py WITH_CURSOR.hevc WITHOUT_CURSOR.hevc [--frames 10,40,90] [--tol CODES]

The synthetic cursor (gpu_pipeline.cpp cursor_texel(), placed by video_pipeline.cpp at
x = 200 + 7n mod 1400, y = 300 + 3n mod 600, 64x64):
  [0,32)x[0,32) opaque white; [32,64)x[0,32) 50% red premultiplied; the bottom half is transparent.
For each frame, 8x8 box means (10-bit limited codes, BT.709) at the centre of each region are compared with the
expected value: white = (940, 512, 512); red = 0.5*red + 0.5*background (background from the run without a
cursor, blended in the same encoded R'G'B' domain as the host shader); transparent = background.
"""
import argparse
import subprocess
import sys

KR, KB = 0.2126, 0.0722


def frames(path, idx, w=1920, h=1080):
    out = {}
    for n in idx:
        raw = subprocess.run(["ffmpeg", "-v", "error", "-i", path, "-vf", "select=eq(n\\,%d)" % n, "-frames:v", "1",
                              "-f", "rawvideo", "-pix_fmt", "yuv420p10le", "-"], capture_output=True, check=True).stdout
        Y = memoryview(raw)[: w * h * 2].cast("H")
        U = memoryview(raw)[w * h * 2: w * h * 2 + (w // 2) * (h // 2) * 2].cast("H")
        V = memoryview(raw)[w * h * 2 + (w // 2) * (h // 2) * 2:].cast("H")
        out[n] = (Y, U, V)
    return out


def box(f, x, y, w=1920, r=4):
    Y, U, V = f
    sy = sum(Y[yy * w + xx] for yy in range(y - r, y + r) for xx in range(x - r, x + r)) / (4 * r * r)
    su = sum(U[yy * (w // 2) + xx] for yy in range((y - r) // 2, (y + r) // 2) for xx in range((x - r) // 2, (x + r) // 2))
    sv = sum(V[yy * (w // 2) + xx] for yy in range((y - r) // 2, (y + r) // 2) for xx in range((x - r) // 2, (x + r) // 2))
    return sy, su / (r * r), sv / (r * r)


def to_rgb(ycc):
    y = (ycc[0] - 64) / 876
    u = (ycc[1] - 512) / 896
    v = (ycc[2] - 512) / 896
    r = y + 2 * (1 - KR) * v
    b = y + 2 * (1 - KB) * u
    g = (y - KR * r - KB * b) / (1 - KR - KB)
    return r, g, b


def to_ycc(rgb):
    r, g, b = rgb
    y = KR * r + (1 - KR - KB) * g + KB * b
    return 64 + 876 * y, 512 + 896 * (b - y) / (2 * (1 - KB)), 512 + 896 * (r - y) / (2 * (1 - KR))


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("with_cursor")
    ap.add_argument("without_cursor")
    ap.add_argument("--frames", default="10,40,90")
    ap.add_argument("--tol", type=float, default=6.0)
    a = ap.parse_args()
    idx = [int(x) for x in a.frames.split(",")]
    fc, fb = frames(a.with_cursor, idx), frames(a.without_cursor, idx)
    worst = 0.0
    for n in idx:
        x0, y0 = 200 + (n * 7) % 1400, 300 + (n * 3) % 600
        bg_red = box(fb[n], x0 + 48, y0 + 16)
        r, g, b = to_rgb(bg_red)
        exp = {
            "white": (940.0, 512.0, 512.0),
            "red50": to_ycc((128 / 255 + 0.5 * r, 0.5 * g, 0.5 * b)),
            "clear": box(fb[n], x0 + 32, y0 + 48),
        }
        got = {"white": box(fc[n], x0 + 16, y0 + 16), "red50": box(fc[n], x0 + 48, y0 + 16),
               "clear": box(fc[n], x0 + 32, y0 + 48)}
        for k in exp:
            e = max(abs(p - q) for p, q in zip(exp[k], got[k]))
            worst = max(worst, e)
            print("frame %3d cursor at %4d,%3d %-6s exp %6.1f %6.1f %6.1f got %6.1f %6.1f %6.1f |e| %.1f" % (
                n, x0, y0, k, *exp[k], *got[k], e))
    ok = worst <= a.tol
    print("cursor compositing", "PASS" if ok else "FAIL", "(worst %.1f codes, tolerance %.1f)" % (worst, a.tol))
    return 0 if ok else 1


if __name__ == "__main__":
    sys.exit(main())
