# HDR10 results (M1)

Test plan: docs/design/HDR.md. Each owner adds its section. All numbers below were measured on 2026-12-11.

## Host side (host-capture-encode): tests 1, 3, 4, 6 and 7

Tools:
- `swag-capbench --color hdr [--display MAX:AVG:MIN] [--display-at N]`: the 10-bit test pattern in HDR mode
  (layout: host/gpu/shaders/pattern.comp).
- `host/encode/tools/hdr_pattern_check.py STREAM [--display ...]`: runs tests 1, 3 and 4 on the dump. Exit 0 means pass.

Pattern contents (BT.2020 PQ code values):
- Grey patches at 0.5, 100, 203, 420 and 1000 nits.
- Pure BT.2020 R, G and B patches at 203-nit PQ.
- A 0-1000 nit ramp.
- Moving gradient content (≤203 nits) and a moving 1000-nit bar.
- The counter strip and marker use 203-nit white.

The pattern is mastered as 1000 nits, BT.2020, D65.

### Test 1: signalling (HEVC and AV1)
```
$ swag-capbench --color hdr --display 420:210:0.323 --frames 120 --out hp_420.hevc
$ hdr_pattern_check.py hp_420.hevc --display 420:210:0.323
test1 signalling: {"codec_name": "hevc", "profile": "Main 10", "pix_fmt": "yuv420p10le", "color_range": "tv",
  "color_space": "bt2020nc", "color_transfer": "smpte2084", "color_primaries": "bt2020"}
  mastering: R=(0.7080,0.2920) G=(0.1700,0.7970) B=(0.1310,0.0460) W=(0.3127,0.3290) max=420.0 min=0.3230 nits
  CLL: MaxCLL=420 MaxFALL=203
test1 PASS
```
- **AV1:** the same check passes (`hp_420.av1`).
  - NVENC 13.1 does not write the AV1 HDR metadata OBUs itself, so the host inserts HDR_CLL and HDR_MDCV metadata OBUs on key frames.
  - ffprobe reads them back as mastering 420 nits and CLL 420/203.
- **Real KWin HDR scan-out** (`kms_raw.hevc`): signalling is the same, with KWin's primaries (0.6396,0.3301 …) and max 400 / min 0.0153.

### Test 3: pixel accuracy
Method: decode the stream (ffmpeg, yuv420p10le), then compare a 48x48 box mean at each patch centre against the code value the host meant to encode.

Tone-mapped to the Odin (420/210/0.323), frame 30:
```
  patch          Y exp   Cb exp   Cr exp |    Y got   Cb got   Cr got | max|e|  nits sent -> displayed
  grey 0.5       211.2    512.0    512.0 |    211.0    512.0    512.0 |   0.21  0.5 -> 1.4
  grey 100       510.0    512.0    512.0 |    510.0    511.9    512.0 |   0.05  100.0 -> 101.1
  grey 203       572.9    512.0    512.0 |    573.0    512.0    512.0 |   0.08  203.0 -> 203.7
  grey 420       628.1    512.0    512.0 |    628.0    512.0    512.0 |   0.08  420.0 -> 368.7
  grey 1000      640.3    512.0    512.0 |    640.0    512.0    512.0 |   0.27  1000.0 -> 418.9
  2020 red       197.7    439.3    772.3 |    198.0    439.0    772.0 |   0.32
  2020 green     409.0    324.4    272.7 |    409.0    324.0    273.0 |   0.41
  2020 blue       94.2    772.3    491.1 |     94.0    772.0    491.0 |   0.27
test3 PASS (worst 0.41 codes, tolerance 3.0)
```
- **Without tone mapping:** worst error is 0.46 codes. 1000 nits decodes to 1004.2 nits and 203 to 203.7.
- **AV1:** worst error is 0.36 codes.
- **The 0.5-nit patch decodes to 1.4 nits.** This is expected: BT.2390 lifts black toward the display's 0.323-nit minimum.
- **Client side:** android-video compares the same patch positions after decoding on the Odin. The host's expected values are the `Y/Cb/Cr exp` columns above.

### Test 4: tone mapping
```
test4 ramp (nits in -> decoded nits): 50->51 200->200 350->334 500->393 650->414 800->419 950->419
  peak decoded 418.9 nits (display 420) PASS; graphics white 203 -> 203.7 nits (EETF says 203.5) PASS; ramp monotonic PASS
```
- **Real KWin scan-out:** mpv with gpu-next and the colorspace hint played the 1000-nit pattern clip fullscreen on the HDR plug.
  - Captured without tone mapping, the plug carried up to 764 nits, although KWin's metadata said 400.
  - With `--display 420:210:0.323` (content max is taken from the EDID peak, 993.5), the peak was 418.9 nits and the ramp was monotonic.
  - Graphics white came out at 63-66 nits in both captures. That is KWin/mpv's own rendering of the clip, not our pipeline, so it is not comparable to test 3.

### Test 6: SDR regression and HDR on/off without a restart
- **SDR pattern:** VUI is bt709/bt709 (`--color sdr`).
- **KWin HDR toggled mid-capture** (kscreen-doctor enable, 2 s, then disable) during one 6 s KMS capture:
  - 3 key frames; frames went 239 bt709, then 240 smpte2084, then 224 bt709.
  - The whole stream decodes without errors.
  - The worst frame was 31 ms at the encoder re-create.
- **`set_display()` mid-stream** (`--display-at 60`): a new IDR at frame 61, mastering max changed from 1000 to 420, and frames 30 and 100 both pass tests 3 and 4.

### Test 7: latency, SDR vs HDR
Pattern with 0.3 noise, HEVC P1, split 2, 1080p120, 5 s each:

| mode | CSC GPU p50 | total p50 / p99 (ms) |
|---|---|---|
| SDR BT.709 | 0.035 | 0.794 / 1.881 |
| HDR PQ, no tone map | 0.042 | 0.808 / 1.929 |
| HDR PQ + BT.2390 to 420 nits | 0.165 | 0.843 / 2.044 |

- **Real KMS capture:** HDR is 0.819 p50, and 0.837 with tone mapping; SDR was 0.806.
- **Cost of tone mapping:** about 0.13 ms GPU (the per-pixel PQ pow()s), which is about +0.05 ms end to end.

### Not covered on the host
- **FP16 (scRGB) scan-out → PQ:** the code exists but is untested, because KWin always scanned out AB30 PQ here.
- **HLG:** signalling only (transfer 18); no HLG tone map.
- **Restore state:** the plug was set back to SDR 1080p120 after each run.

## Client (android-video), Odin 2 Portal, 2026-12-11

These are local clip tests without the host. The test app (`android/app/src/main/cpp/video/testapp/`) feeds
x265 Main10 clips at 120 fps through the real `swv_*` path in SurfaceControl mode. The clips come from
`video/tools/make_test_clips.sh`:

- **`clip_hdr.mp4`**: BT.2020 / PQ / limited range, HDR10 SEI with mastering 0.005-420 nits and
  MaxCLL 1000 / MaxFALL 400.
- **`clip_sdrp.mp4`**: BT.709, 10-bit.

Both clips have six 256x256 flat patches in the top band, centred at x = 192 + 320i, y = 192, with moving
testsrc2 content below. HDR patch luma codes are the PQ limited-range codes for 0.5 / 100 / 203 / 420 / 1000
nits (167 / 509 / 573 / 640 / 723), plus black (64). SDR patch codes are 100 / 300 / 502 / 700 / 940, plus 64.
Cb and Cr are 512 everywhere.

**Brightness caveat:** the runs in this section before 19:23 used a forced window brightness of 0.05. That
was the test app's old default, now removed: the app uses the user's brightness, and `dim=1` is an opt-in
that is never applied with `hdr=1`. The checks below do not depend on panel brightness (they cover signalling,
decoded code values and latency). How HDR looks has not been judged yet. That needs the owner's eyes at
normal brightness (HDR.md test 5).

### What the client sends

- **Decoder format** (when `hdr=1`):
  - `KEY_COLOR_STANDARD` = BT2020 (6);
  - `KEY_COLOR_TRANSFER` = ST2084 (6);
  - `KEY_COLOR_RANGE` = limited (2), or full when `swv_config.full_range` is set;
  - `KEY_HDR_STATIC_INFO`: always a 25-byte CTA-861.3 type-1 blob, never null. It is built from
    `swv_config.hdr_meta`. When that is NULL the defaults are BT.2020 primaries, D65 white, mastering
    0.005-420 nits (the host tone-maps to the panel) and CLL/FALL 0.
  - `swv_set_hdr_metadata()` updates the blob through `AMediaCodec_setParameters` and the layer on the next
    frame.
- **SDR**: BT.709 (1), SDR_VIDEO (3), limited range, no HDR info.
- **Layer**: `ASurfaceTransaction_setBufferDataSpace(BT2020_PQ)` or `BT709` on the first frame, plus HDR
  metadata.
- **Android 13 limitation:** the NDK creates a fresh `HdrMetadata` in each `setHdrMetadata_*` call, so the
  second call wipes the first. Measured: with smpte2086 then cta861_3, SurfaceFlinger showed
  `hdr metadata types=2`. Only one type can reach the layer, so the client sends CTA-861.3 first and
  SMPTE 2086 last, giving `types=1`. The mastering luminance is what HWC uses.

### Test 2: signalling seen by SurfaceFlinger — PASS

`video/tools/check_hdr_sf.sh` was run 6 s into a 10 s HDR run. Output
(`android-video/hdr_sf_check_hdr.txt`):

```
layer:   dataspace=BT2020_PQ (163971072) hdr metadata types=1
hwc:      rel 1 | 0 | 0 | DEVICE | ROT_90 | 0 0 1080 1920 | 0.0 0.0 1920.0 1080.0 | 120.00 Hz ExactOrMultiple SeamedAndSeamless [*]
hwc buf: composition: Device/Device alpha: 255 format:   Y_CBCR_420_TP10_UBWC dataspace:0x09c60000
display: HWC Support: wideColorGamut=true hdr10plus=false hdr10=true hlg=true dv=false metadata=3
PASS (hdr)
```

The video layer reaches the HWC as a DEVICE overlay in 10-bit TP10_UBWC with dataspace 0x09c60000
(BT2020_PQ). There is no GPU composition and no tone-mapping by SurfaceFlinger's GPU path. The display HDR
mode could not be confirmed separately: `dumpsys display` shows `mIsHdrLayerPresent=false`. That is probably
because this firmware registers no HDR listener (`mRefreshRateInHbmHdr: 0`), but this is unverified.

### Tests 3/4, client half: decoded code values — PASS (exact)

The decoded output was read back with `swv_set_probe`. It samples raw Y'CbCr through GLES
`GL_EXT_YUV_target` (no colour conversion), averages an 8x8 block per point, and runs every 10th frame.
Results (`android-video/hdr_seq_results.txt`):

| clip | probed frames | Y at patches 0..5 (min-max over all probed frames) | Cb / Cr |
|---|---|---|---|
| HDR | 96 | 167, 509, 573, 640, 723, 64 (min = max) | 512 / 512 |
| SDR 10-bit | 96 | 100, 300, 502, 700, 940, 64 (min = max) | 512 / 512 |
| HDR again | 96 | 167, 509, 573, 640, 723, 64 | 512 / 512 |

The values are bit-exact against the encoded source, so the decode path does not alter code values. The host's own pattern is covered in the next subsection.

### Tests 3/4 on the host's own HDR pattern, decoded on the Odin — PASS

The stream came from host-capture-encode's `swag-capbench --source pattern --color hdr --display 420:210:0.323
--frames 480` (NVENC HEVC Main10, tone-mapped to the Odin). It was muxed to mp4 at 120 fps and played through
the client path on the Odin, with probes at the pattern's patch centres (x = 128 + 160i, y = 128):

| patch | host expected Y / Cb / Cr | Odin decoded (8x8 mean, 120 frames, min = max) |
|---|---|---|
| grey 0.5 | 211.2 / 512 / 512 | 211 / 512 / 512 |
| grey 100 | 510.0 / 512 / 512 | 510 / 512 / 512 |
| grey 203 | 572.9 / 512 / 512 | 573 / 512 / 512 |
| grey 420 | 628.1 / 512 / 512 | 628 / 512 / 512 |
| grey 1000 (tone-mapped) | 640.3 / 512 / 512 | 640 / 512 / 512 |
| 2020 red | 197.7 / 439.3 / 772.3 | 198 / 439 / 772 |
| 2020 green | 409.0 / 324.4 / 272.7 | 409 / 324 / 273 |
| 2020 blue | 94.2 / 772.3 / 491.1 | 94 / 772 / 491 |

The worst error is 0.4 codes, which is the rounding of the host's fractional target to integer codes. Every
value is identical to the host's own ffmpeg decode. In the same run, `check_hdr_sf.sh` passed for HDR. Decode
p50 was 1.92 ms at this stream's rate (`android-video/hdr_host_pattern_probe.txt`, `hdr_host_pattern_sf.txt`).
Test 4 on the client therefore matches the host: the 1000-nit patch arrives as PQ 640 (418.9 nits) and
graphics white as 573 (203.7 nits).

### Is the panel really in HDR mode? (`mIsHdrLayerPresent=false`) — yes, in the Qualcomm display pipeline; brightness is not boosted

These were measured on 2026-12-11 at 19:28-19:30, at the user's brightness (system setting 127, window
override none). The Qualcomm composer (SDM) dump inside `dumpsys SurfaceFlinger` shows the state of the
display's colour pipeline, and it follows our layer:

| what is on screen | SDM `Current Color Mode` | `current dynamic_range` |
|---|---|---|
| SDR stream (V0_BT709) | gamut 255 gamma 255 intent 65535 (no override) | SDR |
| HDR stream, BT2020_PQ (full) or BT2020_ITU_PQ (limited) | gamut 12 gamma 1 intent 1 | **HDR** |

The SDM block also reports `HDR Panel:true`. While HDR is up, the hardware composer gets our layer as a
DEVICE overlay with dataspace 0x11c60000 (BT.2020 / ST2084 / limited range). The display engine then switches
its colour mode to HDR. In other words, the PQ-to-panel mapping happens in the display hardware, not in
SurfaceFlinger's GPU path. `check_hdr_sf.sh` now also requires the SDM `Dynamice_range HDR` line (sic) for a
PASS (`android-video/hdr_sf_check_limited.txt`).

`mIsHdrLayerPresent=false` belongs to DisplayManager, not to the panel. It is the HDR-layer listener that the
framework uses for HBM / HDR brightness boost. This firmware has no HBM-for-HDR configuration
(`mRefreshRateInHbmHdr: 0`, no HDR brightness entries in `DisplayDeviceConfig`), so that flag never changes.

**Brightness behaviour.** The backlight register `/sys/class/backlight/panel0-backlight/brightness` was
sampled every 0.5 s through an SDR -> HDR -> SDR run (`android-video/hdr_backlight_trace.txt`). It stayed at
126/255 the whole time, and `Display Brightness` stayed at 0.496 (`SdrBrightness` the same). Android does not
raise the backlight when HDR appears.

So HDR highlights are rendered relative to the user's current brightness, by the display engine's HDR mode,
not at a boosted panel level. In practice HDR looks best with the system brightness near maximum. This is
expected behaviour on this firmware, not a bug in our path. Whether the display engine's mapping is
"correct" can only be judged by eye (test 5).

### Fix: the layer dataspace now carries the stream's range

android-app reported that SurfaceFlinger showed "Full range" for our HDR layer. They were right: the NDK's
`ADATASPACE_BT2020_PQ` (0x09c60000) is full range. The client now builds the dataspace from its parts:

- `full_range=0` (the default): HDR = BT2020 | ST2084 | LIMITED, shown as `BT2020_ITU_PQ`, 0x11c60000.
  SDR = BT709 | SMPTE_170M | LIMITED, shown as `V0_BT709`.
- `full_range=1`: the same with RANGE_FULL.

The probe codes are unchanged (Y 167 / 509 / 640 exact). The layer is still a DEVICE overlay (no GPU
fallback) and latency is unchanged: decode p50 2.91 ms, total p50 17.27 ms with no phase lock (`h_itu`).
Before this fix, limited-range HDR streams were expanded as if full range, which lifted blacks and
compressed highlights on screen.

### Test 6, client half: SDR fallback + switching mid-session — PASS

The run was HDR -> SDR -> HDR (8 s each) on the same SurfaceView window, with `swv_destroy` + `swv_create`
for each change and no app restart (`seq=` mode). Results:

- each phase decoded 958-960 of 960 frames;
- the probe values were correct in every phase (table above);
- the HWC buffer dataspace followed the switches: 0x09c60000 (PQ) -> 0x10810000 (BT.709) -> 0x09c60000.

The layer-line check in `hdr_sf_check_seq.txt` says "not found / FAIL". That was a bug in the first version
of the script, which grepped too few lines after the layer header. The HWC lines in the same file show the
correct dataspaces, and the fixed script passes (test 2 above).

### Test 7: latency HDR vs SDR — no difference

Both runs used the same phase-locked feed (target 1.0 ms) and x265 clips of similar rate:

| run | decode p50 / p95 | queued -> present p50 / p95 |
|---|---|---|
| HDR (`h_plhdr`) | 2.85 / 4.56 ms | 14.25 / 15.32 ms |
| SDR 10-bit (`h_plsdr`) | 2.84 / 4.46 ms | 14.20 / 14.96 ms |

The p99 is about 22.5 ms in both runs (8-10 % of frames missed a latch). The x265 clips have bimodal decode
time (1.5-5 ms), which a median-based 1.0 ms target cannot cover. Aiming the 10th-percentile margin
(`swv_vsync.margin_low_us`, new) at 0.5 ms instead gave p50 14.72 / p95 15.66 / p99 15.85 ms with 2.3 %
misses (`h_pllow`, SDR clip, user brightness).

### Open (client)

- The real host stream, with host metadata passed through `swv_config.hdr_meta`, protocol fields
  (host-session-net) and the HDR toggle UI (android-app).
- Visual check at normal brightness (test 5).
- AV1 HDR has not been tested (same code path; the AV1 decoder lists Main10HDR10).
