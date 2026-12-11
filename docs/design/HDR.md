# HDR10 in M1: design + test plan (owner requirement 2026-12-11: in the first build, properly tested)

## Facts (verified on the Odin 2026-12-11, read-only)
- Display: mSupportedHdrTypes=[2,3] = HDR10 + HLG; panel 420 nits peak, 210 max-average, 0.323 min; wide colour, P3.
- Decoder: HEVC Main10HDR10 / Main10HDRPlus profiles (and AV1 Main10). No Dolby Vision; HDR10+ dynamic metadata is not
  used by the display -> send HDR10 static metadata only.
- Host: dummy plug EDID advertises HDR10 PQ/HLG, BT.2020, 10-bit (KWin HDR enable on HDMI-A-1 verified 2026-12-06).

## Pipeline
1. Host: when HDR is negotiated, KWin HDR is enabled on HDMI-A-1 (kscreen-doctor output.HDMI-A-1.hdr.enable +
   wcg.enable; restore to SDR after the session). Scan-out FB is then 10-bit (e.g. AB30/XB30, or FP16) — detect the
   format and colour state per frame (FB format + connector HDR_OUTPUT_METADATA / Colorspace properties), never assume.
2. GPU pass: input -> BT.2020 PQ P010 (if KWin scans out PQ already: pass through, just pack to P010; if it scans out
   linear/scRGB FP16: encode to PQ). **Tone-map on the host to the client's real display volume** (client sends
   max/avg/min nits + primaries from Display.getHdrCapabilities in the handshake caps) — BT.2390 EETF to 420 nits.
3. NVENC HEVC Main10: VUI colour_primaries=9 (BT.2020), transfer=16 (PQ), matrix=9 (BT.2020nc), limited/full range
   consistent with the CSC; SEI mastering display colour volume + content light level (MaxCLL/MaxFALL) on every IDR
   and when they change. AV1: same via sequence header colour config + metadata OBUs.
4. Protocol: caps carry client HDR capability (types, nits, primaries); stream config carries the chosen colour space;
   a control message carries HDR metadata changes (host-session-net owns the format in PROTOCOL.md).
5. Client: decoder format KEY_COLOR_STANDARD=BT2020, KEY_COLOR_TRANSFER=ST2084, KEY_COLOR_RANGE, KEY_HDR_STATIC_INFO
   (never null), output surface/ASurfaceControl dataspace = BT2020_PQ (HAL_DATASPACE_BT2020_PQ) + setHdrMetadata
   (smpte2086 + cta861_3). Verify SurfaceFlinger shows the layer with dataspace BT2020_PQ and hdr metadata types != 0
   (`dumpsys SurfaceFlinger`), i.e. the panel actually goes into HDR mode and the layer is not tone-mapped to SDR.
6. Fallback: SDR 10-bit (Main10, BT.709) when either side can't do HDR; switching HDR on/off mid-session must work
   (new IDR + new config, no restart of the app).

## Test plan (all must pass for M1)
OLED rule applies: moving content only, ≤ 2 minutes per HDR run at a time, screen off afterwards.
1. **Signalling, host:** ffprobe/trace_headers on the dumped HEVC shows BT.2020/PQ VUI + mastering/CLL SEI. (automated)
2. **Signalling, client:** during an HDR stream, `dumpsys SurfaceFlinger` shows our layer with dataspace BT2020_PQ and
   HDR metadata; display reports HDR mode. Capture the output into docs/results/hdr.md. (automated script)
3. **Pixel accuracy:** host test pattern in HDR mode with known PQ code values (ramp 0-1000 nits, patches at 0.5/100/203/420/1000 nits,
   BT.2020 primaries, moving bar for burn-in) -> on the client, read back decoded P010 values (AImageReader) at the patch
   positions and compare with the host's encoded values: ΔE / code-value error within encode noise. (automated)
4. **Tone-mapping:** patches above 420 nits are tone-mapped on the host (client receives ≤ 420 nits content), and
   SDR-white (203 nits) lands at the right level. (automated, from test 3 data)
5. **Real content:** an HDR game or HDR video in mpv fullscreen on the plug: stream 60 s, screenshot via
   `adb exec-out screencap` is NOT valid for HDR (it is SDR-mapped) -> instead compare decoded frames + the owner's eyes:
   take a phone photo request to the owner only if needed. Note it in results.
6. **SDR regression:** same tests in SDR (BT.709) must still pass; HDR on/off toggle mid-session works without a restart.
7. **Latency:** HDR mode must not add latency vs SDR beyond measurement noise (same harness, report both).
Results with numbers and command output in docs/results/hdr.md.

## Owners
host-capture-encode: steps 1-3 (+ test pattern HDR mode). host-session-net: step 4 + protocol fields.
android-video: step 5 + client side of tests 2-4. android-app: HDR setting (Auto/On/Off), caps from Display, test 6 toggle UI.

## OWNER EYE TEST (test 5), 2026-12-11 ~20:00: FAILED -> two M1 blockers
1. **HDR too dark** at the owner's normal brightness (panel 0.496). This firmware has no HDR brightness boost:
   PQ output scales with the user's brightness slider (android-video measured backlight unchanged SDR->HDR), so
   tone-mapping to the 420-nit panel peak is only right at max brightness. FIX: the client reports the panel's
   *effective* peak and SDR-white for the current brightness (from the display's brightness->nits curve:
   DisplayDeviceConfig nits [2..500] vs brightness, or measured) and updates it live when the slider moves
   (HDR_METADATA / caps update); the host tone-maps so that SDR white (203 nits reference) lands at the brightness
   the user sees for SDR white, and highlights use the remaining headroom. HDR must never look darker than SDR.
2. **Washed out with app HDR=Off while the plug is in HDR**: host sent config BT.709 SDR but KWin delivers PQ
   pixels on HDMI-A-1 -> no conversion. FIX: when the source is HDR (PQ/scRGB) and the stream is SDR, the CSC
   pass tone-maps HDR->SDR (BT.2390/BT.2446-style, 203 nits -> SDR white, BT.2020->BT.709 gamut map). Also
   consider switching KWin's plug HDR off when the client wants SDR.
Retest by the owner after both fixes; tests 3/4 numbers must be re-derived for the brightness-relative mapping.
