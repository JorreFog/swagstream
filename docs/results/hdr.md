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
