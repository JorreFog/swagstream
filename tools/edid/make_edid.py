#!/usr/bin/env python3
"""Build the 256-byte EDID for the UGREEN HDMI dummy plug (base block + CTA-861 extension).

Modes (all within HDMI 2.0, max TMDS 600 MHz, since a passive plug cannot answer HDMI 2.1 FRL training):
  base DTDs : 1920x1080@120.000 (preferred, VIC 63 timing), 1920x1080@119.880
  CTA VICs  : 63 1080p120, 16 1080p60, 97 2160p60, 1 640x480p60 (required) (drivers add the /1.001 = 59.94 variants)
  CTA DTDs  : 1080p144, 1080p240, 1440p120, 1440p144 (CVT reduced blanking v2)
  plus HDMI Forum VRR 30-240 Hz, HDR10 static metadata (PQ/HLG), BT.2020 colorimetry, 10-bit deep colour, YCbCr 4:4:4/4:2:2.
Usage: make_edid.py OUT.bin
"""
import math
import sys


def dtd(pclk_khz, ha, hb, hfp, hs, va, vb, vfp, vs, hsize_mm=600, vsize_mm=340):
    p = pclk_khz // 10
    b = bytearray(18)
    b[0], b[1] = p & 0xFF, p >> 8
    b[2], b[3], b[4] = ha & 0xFF, hb & 0xFF, ((ha >> 8) << 4) | (hb >> 8)
    b[5], b[6], b[7] = va & 0xFF, vb & 0xFF, ((va >> 8) << 4) | (vb >> 8)
    b[8], b[9] = hfp & 0xFF, hs & 0xFF
    b[10] = ((vfp & 0xF) << 4) | (vs & 0xF)
    b[11] = ((hfp >> 8) << 6) | ((hs >> 8) << 4) | ((vfp >> 4) << 2) | (vs >> 4)
    b[12], b[13] = hsize_mm & 0xFF, vsize_mm & 0xFF
    b[14] = ((hsize_mm >> 8) << 4) | (vsize_mm >> 8)
    b[17] = 0x1E  # digital separate sync, +hsync +vsync
    return bytes(b)


def cvt_rb2(w, h, hz):
    """VESA CVT reduced blanking v2: hblank 80 (fp 8, sync 32), vsync 8, vbp 6, min vblank 460 us."""
    hfp, hs, hb = 8, 32, 80
    vs, vbp, min_vfp, min_vblank_us = 8, 6, 1, 460.0
    htot = w + hb
    # line time from the frame period minus the minimum vblank time
    line_us = (1e6 / hz - min_vblank_us) / h
    vbi = math.floor(min_vblank_us / line_us) + 1
    vfp = max(min_vfp, vbi - vs - vbp)
    if vfp > 63:                       # DTD front porch field is 6 bits: move the rest to the back porch
        vbp += vfp - 63
        vfp = 63
    vtot = h + vfp + vs + vbp
    pclk_khz = math.floor(htot * vtot * hz / 1000)  # rounded down to 1 kHz
    pclk_khz -= pclk_khz % 10                        # EDID resolution is 10 kHz
    return dtd(pclk_khz, w, hb, hfp, hs, h, vtot - h, vfp, vs), pclk_khz * 1000 / (htot * vtot)


def text_desc(tag, text):
    t = text.encode()[:13]
    t = t + (b"\n" + b" " * 12 if len(t) < 13 else b"")
    return bytes([0, 0, 0, tag, 0]) + t[:13]


def checksum(block):
    block[127] = (-sum(block[:127])) & 0xFF


def base_block():
    b = bytearray(128)
    b[0:8] = bytes([0, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0])
    m = "PVD"  # manufacturer ID for this custom EDID
    v = ((ord(m[0]) - 64) << 10) | ((ord(m[1]) - 64) << 5) | (ord(m[2]) - 64)
    b[8], b[9] = v >> 8, v & 0xFF
    b[10], b[11] = 0x20, 0x12            # product 0x1220
    b[12:16] = (0x20261206).to_bytes(4, "little")  # serial
    b[16], b[17] = 49, 36                # week 49, 2026
    # EDID 1.4: 1.3 cannot state H rates above 255 kHz (1080p240 = 291.6 kHz); HDMI 2.x monitors use 1.4 too
    b[18], b[19] = 1, 4
    b[20] = 0x80 | (3 << 4) | 3          # digital, 10 bits/colour, HDMI-a
    b[21], b[22] = 60, 34                # 60 x 34 cm
    b[23] = 120                          # gamma 2.2
    b[24] = 0x02 | 0x04 | 0x08 | 0x10   # preferred = native, sRGB, RGB 4:4:4 + YCbCr 4:4:4 + 4:2:2
    # sRGB-ish chromaticity (standard values used by many monitors)
    b[25:35] = bytes([0xEE, 0x91, 0xA3, 0x54, 0x4C, 0x99, 0x26, 0x0F, 0x50, 0x54])
    b[35:38] = bytes([0, 0, 0])          # no established timings
    b[38:54] = bytes([1, 1] * 8)         # no standard timings
    # 1080p120, CTA VIC 63 timing: htotal 2200, vtotal 1125, 297.000 MHz
    b[54:72] = dtd(297000, 1920, 280, 88, 44, 1080, 45, 4, 5)
    # 1080p119.880 exactly (120/1.001): htotal 2184, vtotal 1100, 288.000 MHz
    b[72:90] = dtd(288000, 1920, 264, 88, 44, 1080, 20, 4, 5)
    # range limits: V 23-240 Hz, H 15-300 kHz (max uses the +255 offset flag), max pixel clock 600 MHz
    b[90:108] = bytes([0, 0, 0, 0xFD, 0x08, 23, 240, 15, 300 - 255, 60, 0x01, 0x0A] + [0x20] * 6)
    b[108:126] = text_desc(0xFC, "PVD Dummy")
    b[126] = 1                           # one extension block
    checksum(b)
    return b


def cta_block():
    blocks = bytearray()
    # Video data block: VIC 63 (1080p120, native), 16 (1080p60), 97 (2160p60)
    vics = [63, 16, 97, 1]
    blocks += bytes([(2 << 5) | len(vics)]) + bytes(vics)
    # HDMI 1.4 VSDB: OUI 00-0C-03, PA 1.0.0.0, deep colour 30-bit + YCbCr444 DC, max TMDS 300 MHz
    hdmi = bytes([0x03, 0x0C, 0x00, 0x10, 0x00, 0x10 | 0x08, 300 // 5])
    blocks += bytes([(3 << 5) | len(hdmi)]) + hdmi
    # HDMI Forum VSDB: OUI C4-5D-D8, version 1, max TMDS character rate 600 MHz, SCDC present
    # + HDMI 2.1 VRR range (byte 7: ALLM/FVA/... flags = 0, byte 8: VRRmin[5:0] | VRRmax[9:8]<<6, byte 9: VRRmax[7:0])
    vrr_min, vrr_max = 30, 240
    hf = bytes([0xD8, 0x5D, 0xC4, 0x01, 600 // 5, 0x80, 0x00, 0x00,
                (vrr_min & 0x3F) | ((vrr_max >> 8) << 6), vrr_max & 0xFF])
    blocks += bytes([(3 << 5) | len(hf)]) + hf
    # Video capability block (ext tag 0): RGB quantization selectable, CE/IT overscan "always underscanned"
    blocks += bytes([(7 << 5) | 2, 0x00, 0x80 | 0x40 | 0x0A])
    # Colorimetry block (ext tag 5): BT2020 RGB + YCC
    blocks += bytes([(7 << 5) | 3, 0x05, 0xC0, 0x00])
    # HDR static metadata (ext tag 6): EOTF SDR + PQ + HLG, SM type 1, max 1000 nit, max-FALL 400, min ~0.005
    max_cv = round(32 * math.log2(1000 / 50))    # 138
    fall_cv = round(32 * math.log2(400 / 50))    # 96
    min_cv = 10
    blocks += bytes([(7 << 5) | 6, 0x06, 0x01 | 0x04 | 0x08, 0x01, max_cv, fall_cv, min_cv])

    dtds = []
    for w, h, hz in [(1920, 1080, 144), (1920, 1080, 240), (2560, 1440, 120), (2560, 1440, 144)]:
        d, actual = cvt_rb2(w, h, hz)
        dtds.append(d)
        print(f"  DTD {w}x{h}@{hz}: {actual:.3f} Hz, {int.from_bytes(d[0:2], 'little') * 10 / 1000:.2f} MHz")

    c = bytearray(128)
    c[0], c[1] = 0x02, 0x03
    c[2] = 4 + len(blocks)                 # offset of the first DTD
    c[3] = 0x80 | 0x40 | 0x20 | 0x10 | 1   # underscan, basic audio, YCbCr 4:4:4, 4:2:2, 1 native DTD
    body = bytes(blocks) + b"".join(dtds)
    assert 4 + len(body) <= 127, f"CTA block overflow: {4 + len(body)}"
    c[4:4 + len(body)] = body
    checksum(c)
    return c


if __name__ == "__main__":
    out = sys.argv[1]
    data = bytes(base_block() + cta_block())
    assert len(data) == 256
    open(out, "wb").write(data)
    print(f"wrote {out} ({len(data)} bytes)")
