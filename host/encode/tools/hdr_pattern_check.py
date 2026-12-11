#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""HDR tests 1, 3, 4 (host side) on a swag-capbench dump of the HDR test pattern.

  hdr_pattern_check.py STREAM [--display MAX[:AVG[:MIN]]] [--content-max NITS] [--frame N] [--tol CODES]

1. Signalling: ffprobe shows BT.2020 / PQ / BT.2020nc, 10-bit, mastering display + CLL side data on frame 0.
3. Pixel accuracy: decoded P010 code values at the patch centres vs the values the host meant to encode
   (PQ code of each patch, BT.2390 EETF applied the same way as host/gpu/shaders/csc.comp).
4. Tone mapping: no patch / ramp sample brighter than the display peak; 203-nit graphics white where the
   EETF puts it.
Patch layout contract: host/gpu/shaders/pattern.comp (HDR layout). Needs ffmpeg + ffprobe. Exit 0 = all PASS.

  hdr_pattern_check.py STREAM --sdr [--sdr-white NITS] [--sdr-knee K] [--content-max NITS]

HDR->SDR mode (swag-capbench --pattern-hdr --color sdr): the PQ pattern converted to SDR in the CSC pass.
Checks BT.709 signalling (no HDR SEI), patch codes against the csc.comp hdr_to_sdr maths, SDR white at the
203-nit (or --sdr-white) patch, nothing brighter than SDR white, monotonic ramp, and that the BT.2020 primaries
stay saturated and on hue (R/G/B dominant).
"""
import argparse
import json
import subprocess
import sys

M1, M2, C1, C2, C3 = 0.1593017578125, 78.84375, 0.8359375, 18.8515625, 18.6875
KR, KB = 0.2627, 0.0593  # BT.2020 non-constant luminance


def pq(nits):
    p = (max(nits, 0.0) / 10000.0) ** M1
    return ((C1 + C2 * p) / (1.0 + C3 * p)) ** M2


def pq_inv(e):  # -> nits
    p = max(e, 0.0) ** (1.0 / M2)
    return 10000.0 * (max(p - C1, 0.0) / (C2 - C3 * p)) ** (1.0 / M1)


def eetf(e, src_max_pq, dst_max_pq, dst_min_pq):
    e1 = e / src_max_pq
    maxl, minl = dst_max_pq / src_max_pq, dst_min_pq / src_max_pq
    ks = 1.5 * maxl - 0.5
    e2 = e1
    if e1 > ks:
        t = (e1 - ks) / (1.0 - ks)
        t2, t3 = t * t, t * t * t
        e2 = (2 * t3 - 3 * t2 + 1) * ks + (t3 - 2 * t2 + t) * (1 - ks) + (-2 * t3 + 3 * t2) * maxl
    e2 = e2 + minl * max(1.0 - e2, 0.0) ** 4
    return e2 * src_max_pq


def tone_map(rgb, tm):
    if tm is None:
        return rgb
    m = max(rgb)
    if m <= 0:
        return rgb
    mt = eetf(min(m, tm[0]), *tm)
    ratio = pq_inv(mt) / max(pq_inv(m), 1e-12)
    return [pq(pq_inv(c) * ratio) for c in rgb]


BT2020_TO_709 = [[1.6605, -0.5876, -0.0728], [-0.1246, 1.1329, -0.0083], [-0.0182, -0.1006, 1.1187]]


def hdr_to_sdr(rgb_pq, white, knee, src_max):
    """Mirror of csc.comp hdr_to_sdr(): PQ BT.2020 -> BT.709 gamma 2.2, `white` nits = 1.0."""
    lin = [pq_inv(c) / white for c in rgb_pq]
    l = [sum(BT2020_TO_709[r][k] * lin[k] for k in range(3)) for r in range(3)]
    y = 0.2126 * l[0] + 0.7152 * l[1] + 0.0722 * l[2]
    mn = min(l)
    if mn < 0:
        l = [0.0] * 3 if y <= 0 else [y + (c - y) * (y / (y - mn)) for c in l]
    m = max(l)
    if m > knee:
        mt = 1.0
        if knee < 1.0:
            e, emax = m - knee, max(src_max / white - knee, 1e-3)
            mt = knee + (1 - knee) * (e / (e + (1 - knee))) * ((emax + (1 - knee)) / emax)
        l = [c * min(mt, 1.0) / m for c in l]
    return [min(max(c, 0.0), 1.0) ** (1 / 2.2) for c in l]


def ycc709(rgb):
    r, g, b = rgb
    kr, kb = 0.2126, 0.0722
    y = kr * r + (1 - kr - kb) * g + kb * b
    return 64 + 876 * y, 512 + 896 * (b - y) / (2 * (1 - kb)), 512 + 896 * (r - y) / (2 * (1 - kr))


def check_sdr(a):
    ok = True
    pr = json.loads(subprocess.run(
        ["ffprobe", "-v", "error", "-select_streams", "v:0", "-show_streams", "-show_frames", "-read_intervals",
         "%+#1", "-of", "json", a.stream], capture_output=True, text=True, check=True).stdout)
    st, fr = pr["streams"][0], pr["frames"][0]
    sig = {k: st.get(k) for k in ("codec_name", "pix_fmt", "color_range", "color_space", "color_transfer",
                                  "color_primaries")}
    bad = {k: (sig[k], v) for k, v in {"color_range": "tv", "color_space": "bt709", "color_primaries": "bt709"}.items()
           if sig[k] != v}
    if sig["color_transfer"] in ("smpte2084", "arib-std-b67"):
        bad["color_transfer"] = (sig["color_transfer"], "SDR")
    side = [sd.get("side_data_type") for sd in fr.get("side_data_list", [])]
    if "Mastering display metadata" in side or "Content light level metadata" in side:
        bad["HDR SEI"] = ("present", "absent")
    print("test1 sdr signalling:", json.dumps(sig))
    print("test1", "PASS" if not bad else "FAIL %s" % bad)
    ok &= not bad
    w, h = int(st["width"]), int(st["height"])
    raw = subprocess.run(["ffmpeg", "-v", "error", "-reinit_filter", "0", "-i", a.stream, "-vf",
                          "select=eq(n\\,%d)" % a.frame, "-frames:v", "1", "-f", "rawvideo", "-pix_fmt",
                          "yuv420p10le", "-"], capture_output=True, check=True).stdout
    Y = memoryview(raw)[: w * h * 2].cast("H")
    U = memoryview(raw)[w * h * 2: w * h * 2 + (w // 2) * (h // 2) * 2].cast("H")
    V = memoryview(raw)[w * h * 2 + (w // 2) * (h // 2) * 2:].cast("H")

    def mean(plane, pw, x0, y0, x1, y1):
        vals = [plane[yy * pw + xx] for yy in range(y0, y1) for xx in range(x0, x1)]
        return sum(vals) / len(vals)

    def sample(x, y, r=24):
        return (mean(Y, w, x - r, y - r, x + r, y + r),
                mean(U, w // 2, (x - r) // 2, (y - r) // 2, (x + r) // 2, (y + r) // 2),
                mean(V, w // 2, (x - r) // 2, (y - r) // 2, (x + r) // 2, (y + r) // 2))

    white = pq(203.0)
    patches = [("grey 0.5", [pq(0.5)] * 3), ("grey 100", [pq(100.0)] * 3), ("grey 203", [white] * 3),
               ("grey 420", [pq(420.0)] * 3), ("grey 1000", [pq(1000.0)] * 3),
               ("2020 red", [white, 0, 0]), ("2020 green", [0, white, 0]), ("2020 blue", [0, 0, white])]
    sw = a.sdr_white
    print("test3 hdr->sdr pixel accuracy (frame %d, SDR white %g nits, knee %g, 10-bit limited BT.709 codes):" % (
        a.frame, sw, a.sdr_knee))
    print("  %-11s %8s %8s %8s | %8s %8s %8s | %6s  %s" % ("patch", "Y exp", "Cb exp", "Cr exp", "Y got", "Cb got",
                                                         "Cr got", "max|e|", "SDR rgb (gamma 2.2)"))
    worst, got_all = 0.0, {}
    for i, (name, rgb) in enumerate(patches):
        sdr = hdr_to_sdr(rgb, sw, a.sdr_knee, a.content_max)
        exp = ycc709(sdr)
        got = sample(64 + i * 160 + 64, 128)
        got_all[name] = got
        err = max(abs(e - g) for e, g in zip(exp, got))
        worst = max(worst, err)
        print("  %-11s %8.1f %8.1f %8.1f | %8.1f %8.1f %8.1f | %6.2f  %.3f %.3f %.3f" % (name, *exp, *got, err, *sdr))
    ok3 = worst <= a.tol
    print("test3", "PASS" if ok3 else "FAIL", "(worst %.2f codes, tolerance %.1f)" % (worst, a.tol))
    ok &= ok3
    # test 4: SDR white where it belongs, no grey brighter than white, ramp monotonic, primaries stay saturated
    ramp = []
    for k in range(1, 20):
        x = 64 + (w - 128) * k // 20
        ramp.append((1000.0 * (x - 64) / (w - 129.0), mean(Y, w, x - 2, 240, x + 2, 272)))
    white_y = got_all["grey 203"][0]
    exp_white = ycc709(hdr_to_sdr([white] * 3, sw, a.sdr_knee, a.content_max))[0]
    w_ok = abs(white_y - exp_white) <= a.tol
    peak_ok = max(y for _, y in ramp) <= 940 + a.tol
    mono = all(b[1] >= a_[1] - 1.0 for a_, b in zip(ramp, ramp[1:]))
    def rgb_of(ycc_codes):  # limited-range BT.709 Y'CbCr codes -> R'G'B' in [0,1]
        y, u, v = (ycc_codes[0] - 64) / 876, (ycc_codes[1] - 512) / 896, (ycc_codes[2] - 512) / 896
        r, b = y + 2 * (1 - 0.2126) * v, y + 2 * (1 - 0.0722) * u
        return [r, (y - 0.2126 * r - 0.0722 * b) / 0.7152, b]

    # BT.2020 primaries land on the BT.709 gamut edge: dominant channel kept, one channel ~0 (still saturated).
    hue_ok = True
    for i, name in enumerate(("2020 red", "2020 green", "2020 blue")):
        rgb = rgb_of(got_all[name])
        good = max(range(3), key=lambda k: rgb[k]) == i and min(rgb) < 0.03
        hue_ok &= good
        print("  %s -> SDR R'G'B' %.3f %.3f %.3f %s" % (name, *rgb, "ok" if good else "WRONG"))
    print("test4 ramp (nits in -> Y code):", " ".join("%.0f->%.0f" % r for r in ramp[::3]))
    print("  SDR white: 203-nit patch Y %.1f (expected %.1f) %s; ramp peak <= 940 %s; monotonic %s; primaries on hue %s"
          % (white_y, exp_white, "PASS" if w_ok else "FAIL", "PASS" if peak_ok else "FAIL",
             "PASS" if mono else "FAIL", "PASS" if hue_ok else "FAIL"))
    ok4 = w_ok and peak_ok and mono and hue_ok
    print("test4", "PASS" if ok4 else "FAIL")
    return 0 if ok and ok4 else 1


def ycc(rgb):
    r, g, b = rgb
    y = KR * r + (1 - KR - KB) * g + KB * b
    u = (b - y) / (2 * (1 - KB))
    v = (r - y) / (2 * (1 - KR))
    return 64 + 876 * y, 512 + 896 * u, 512 + 896 * v


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("stream")
    ap.add_argument("--display", default="")
    ap.add_argument("--content-max", type=float, default=1000.0)
    ap.add_argument("--frame", type=int, default=30)
    ap.add_argument("--tol", type=float, default=3.0, help="allowed |error| in 10-bit codes")
    ap.add_argument("--sdr-white-target", type=float, default=0.0,
                    help="client SDR-white level (DISPLAY_LUMINANCE): content 203 nits is scaled there before tone-mapping")
    ap.add_argument("--max-keyframes", type=int, default=0, help="fail if the stream has more key frames (live change test)")
    ap.add_argument("--sdr", action="store_true", help="HDR->SDR mode (PQ pattern streamed as SDR)")
    ap.add_argument("--sdr-white", type=float, default=203.0)
    ap.add_argument("--sdr-knee", type=float, default=1.0)
    a = ap.parse_args()
    if a.sdr:
        return check_sdr(a)
    dmax = davg = dmin = 0.0
    if a.display:
        parts = [float(x) for x in a.display.split(":")] + [0.0, 0.0]
        dmax, davg, dmin = parts[0], parts[1], parts[2]
    gain = a.sdr_white_target / 203.0 if a.sdr_white_target > 0 else 1.0
    tm = (pq(a.content_max * gain), pq(dmax), pq(dmin)) if 0 < dmax < a.content_max * gain else None
    ok = True

    # ---- test 1: signalling
    pr = json.loads(subprocess.run(
        ["ffprobe", "-v", "error", "-select_streams", "v:0", "-show_streams", "-show_frames", "-read_intervals",
         "%+#1", "-of", "json", a.stream], capture_output=True, text=True, check=True).stdout)
    st, fr = pr["streams"][0], pr["frames"][0]
    sig = {k: st.get(k) for k in ("codec_name", "profile", "pix_fmt", "color_range", "color_space",
                                  "color_transfer", "color_primaries")}
    want = {"pix_fmt": "yuv420p10le", "color_range": "tv", "color_space": "bt2020nc",
            "color_transfer": "smpte2084", "color_primaries": "bt2020"}
    bad = {k: (sig[k], v) for k, v in want.items() if sig[k] != v}
    side = {sd.get("side_data_type"): sd for sd in fr.get("side_data_list", [])}
    md, cll = side.get("Mastering display metadata"), side.get("Content light level metadata")
    print("test1 signalling:", json.dumps(sig))
    if md:
        def frac(s):
            n, d = s.split("/")
            return float(n) / float(d)
        print("  mastering: R=(%.4f,%.4f) G=(%.4f,%.4f) B=(%.4f,%.4f) W=(%.4f,%.4f) max=%.1f min=%.4f nits" % (
            frac(md["red_x"]), frac(md["red_y"]), frac(md["green_x"]), frac(md["green_y"]), frac(md["blue_x"]),
            frac(md["blue_y"]), frac(md["white_point_x"]), frac(md["white_point_y"]), frac(md["max_luminance"]),
            frac(md["min_luminance"])))
        want_max = dmax if tm else a.content_max
        if abs(frac(md["max_luminance"]) - want_max) > 1:
            bad["mastering max"] = (frac(md["max_luminance"]), want_max)
    else:
        bad["mastering display SEI/OBU"] = ("missing", "present")
    if cll:
        print("  CLL: MaxCLL=%s MaxFALL=%s" % (cll["max_content"], cll["max_average"]))
        if tm and int(cll["max_content"]) > dmax + 0.5:
            bad["MaxCLL"] = (cll["max_content"], "<= %g" % dmax)
    else:
        bad["CLL SEI/OBU"] = ("missing", "present")
    print("test1", "PASS" if not bad else "FAIL %s" % bad)
    ok &= not bad

    # ---- decode one frame to P010-equivalent planar 10-bit
    w, h = int(st["width"]), int(st["height"])
    # -reinit_filter 0: after a mid-stream SDR->HDR switch ffmpeg would otherwise re-create the filter graph and
    # silently convert BT.2020nc back to the first frame's BT.709 matrix (seen with ffmpeg 8).
    raw = subprocess.run(["ffmpeg", "-v", "error", "-reinit_filter", "0", "-i", a.stream, "-vf", "select=eq(n\\,%d)" % a.frame,
                          "-frames:v", "1", "-f", "rawvideo", "-pix_fmt", "yuv420p10le", "-"],
                         capture_output=True, check=True).stdout
    Y = memoryview(raw)[: w * h * 2].cast("H")
    U = memoryview(raw)[w * h * 2: w * h * 2 + (w // 2) * (h // 2) * 2].cast("H")
    V = memoryview(raw)[w * h * 2 + (w // 2) * (h // 2) * 2:].cast("H")

    def mean(plane, pw, x0, y0, x1, y1):
        s = n = 0
        for yy in range(y0, y1):
            for xx in range(x0, x1):
                s += plane[yy * pw + xx]
                n += 1
        return s / n

    def sample(x, y, r=24):  # centre box, luma + chroma
        return (mean(Y, w, x - r, y - r, x + r, y + r),
                mean(U, w // 2, (x - r) // 2, (y - r) // 2, (x + r) // 2, (y + r) // 2),
                mean(V, w // 2, (x - r) // 2, (y - r) // 2, (x + r) // 2, (y + r) // 2))

    # ---- test 3: patches
    white = pq(203.0)
    patches = [("grey 0.5", [pq(0.5)] * 3), ("grey 100", [pq(100.0)] * 3), ("grey 203", [white] * 3),
               ("grey 420", [pq(420.0)] * 3), ("grey 1000", [pq(1000.0)] * 3),
               ("2020 red", [white, 0, 0]), ("2020 green", [0, white, 0]), ("2020 blue", [0, 0, white])]
    worst = 0.0
    print("test3 pixel accuracy (frame %d, 48x48 box means, 10-bit limited codes): %s" % (
        a.frame, "tone-map to %g nits" % dmax if tm else "no tone mapping"))
    print("  %-11s %8s %8s %8s | %8s %8s %8s | %6s  %s" % ("patch", "Y exp", "Cb exp", "Cr exp", "Y got", "Cb got",
                                                         "Cr got", "max|e|", "nits sent -> displayed"))
    grey_out = {}
    for i, (name, rgb) in enumerate(patches):
        x, y = 64 + i * 160 + 64, 128
        exp = ycc(tone_map([pq(pq_inv(c) * gain) for c in rgb], tm))
        got = sample(x, y)
        err = max(abs(e - g) for e, g in zip(exp, got))
        worst = max(worst, err)
        nits_in = pq_inv(max(rgb))
        nits_out = pq_inv((got[0] - 64) / 876) if name.startswith("grey") else float("nan")
        if name.startswith("grey"):
            grey_out[name] = nits_out
        print("  %-11s %8.1f %8.1f %8.1f | %8.1f %8.1f %8.1f | %6.2f  %.1f -> %.1f" % (
            name, *exp, *got, err, nits_in, nits_out))
    ok3 = worst <= a.tol
    print("test3", "PASS" if ok3 else "FAIL", "(worst %.2f codes, tolerance %.1f)" % (worst, a.tol))
    ok &= ok3

    # ---- test 4: tone mapping
    ramp = []
    x0, x1 = 64, w - 64
    for k in range(1, 20):
        x = x0 + (x1 - x0) * k // 20
        nits_in = 1000.0 * (x - 64) / (w - 129.0)
        yv = mean(Y, w, x - 2, 240, x + 2, 272)
        ramp.append((nits_in, pq_inv((yv - 64) / 876)))
    peak_out = max(max(o for _, o in ramp), max(grey_out.values()))
    print("test4 ramp (nits in -> decoded nits):", " ".join("%.0f->%.0f" % r for r in ramp[::3]))
    if tm:
        exp203 = pq_inv(tone_map([pq(203.0 * gain)] * 3, tm)[0])
        p_ok = peak_out <= dmax * 1.02
        w_ok = abs(grey_out["grey 203"] - exp203) <= exp203 * 0.02
        mono = all(b[1] >= a_[1] - 1.0 for a_, b in zip(ramp, ramp[1:]))
        print("  peak decoded %.1f nits (display %.0f) %s; graphics white 203 -> %.1f nits (EETF says %.1f) %s; "
              "ramp monotonic %s" % (peak_out, dmax, "PASS" if p_ok else "FAIL", grey_out["grey 203"], exp203,
                                     "PASS" if w_ok else "FAIL", "PASS" if mono else "FAIL"))
        ok4 = p_ok and w_ok and mono
    else:
        ok4 = abs(grey_out["grey 1000"] - 1000 * gain) < 20 * gain and abs(grey_out["grey 203"] - 203 * gain) < 4
        print("  no tone mapping: 1000 -> %.1f, 203 -> %.1f nits" % (grey_out["grey 1000"], grey_out["grey 203"]))
    print("test4", "PASS" if ok4 else "FAIL")
    ok &= ok4
    if a.max_keyframes:
        kf = subprocess.run(["ffprobe", "-v", "error", "-select_streams", "v:0", "-show_entries", "frame=key_frame",
                             "-of", "csv=p=0", a.stream], capture_output=True, text=True).stdout.split().count("1")
        okk = kf <= a.max_keyframes
        print("key frames in stream: %d (max %d) %s" % (kf, a.max_keyframes, "PASS" if okk else "FAIL"))
        ok &= okk
    return 0 if ok else 1


if __name__ == "__main__":
    sys.exit(main())
