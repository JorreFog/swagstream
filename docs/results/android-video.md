# android-video results (Odin 2 Portal, 2026-12-11)

Client video path: `android/app/src/main/cpp/video/` (AMediaCodec async -> AImageReader -> ASurfaceControl).
All numbers come from the standalone test APK (`video/testapp/`). It feeds a local clip through the real
`swv_submit` path at exactly 120.000 fps, one whole access unit per 8.333 ms. There is no network and no host:
"queued" stands in for "frame complete at the receiver". Per-frame CSVs are in `android-video/*.csv.gz`;
summarise one with `video/tools/frames_summary.py <csv>`.

## Setup

- Device: Odin 2 Portal (SM8550, Android 13), panel pinned at 120 Hz. Runs before 19:23 used window brightness
  0.05; the test app now uses the user's brightness, with `dim=1` as an opt-in. The screen was put to sleep
  after every run. Brightness does not affect these timings.
- Clips were made on the host with NVENC: `hevc_nvenc -preset p1 -tune ull -profile:v main10`, CBR, 1-frame
  VBV, no B-frames, a single IDR, BT.709 limited, 1920x1080 at 120 fps. The source is testsrc2 plus temporal
  noise so that every frame is expensive. Measured average rates:
  - default clip: 48 Mbit/s (50 KB per frame);
  - high-rate clips: 81 and 116 Mbit/s;
  - AV1 clip: 60 Mbit/s.
- Decoder: `c2.qti.hevc.decoder.low_latency`. It declares 82 vendor params. Of the keys in research 02 §3.1,
  it declares only `vendor.qti-ext-dec-picture-order.enable` and `vendor.qti-ext-output-sw-fence-enable.value`.
  It does not declare `vendor.qti-ext-dec-low-latency.enable` or `vendor.qti-ext-output-fence.*`, so those are
  not sent.
- Each run lasts 10-20 s. The first 240 frames are skipped in the table below.

## Definitions

Times are CLOCK_MONOTONIC on the client.

- **decode**: from `queueInputBuffer` of the access unit to the signal time of the decoder output fence
  (`sync_file` info). This is the true decode-complete time.
- **present**: from decoded to the signal time of the SurfaceFlinger present fence for that frame
  (`ASurfaceTransactionStats_getPresentFenceFd`).
- **total**: from queued to the present fence. Photons at the screen centre come about 3.3 ms later
  (6.5 ms command-mode transfer).
- **dropped**: frames that SurfaceFlinger replaced before latching them (`latchTime` = -1). They were never
  on screen.
- **1x**: the share of consecutive presents that are exactly one refresh apart.

## Results

| run | what | decode p50 / p99 | present p50 / p99 | **total p50 / p95 / p99** | dropped | 1x |
|---|---|---|---|---|---|---|
| a_sc | default (LL decoder, fence keys, ADPF, latest-wins) | 2.65 / 3.23 | 14.22 / 18.18 | **16.93 / 20.25 / 20.80** | 17/960 | 98.3 % |
| c_ref | same, 20 s | 2.64 / 3.23 | 14.02 / 18.22 | **16.75 / 20.46 / 20.85** | 54/2160 | 97.6 % |
| a_nofence | no output-fence keys | 3.78 / 4.93 | 13.81 / 18.70 | 17.70 / 22.08 / 22.44 | 44/960 | 95.4 % |
| a_novendor | no vendor keys at all | 3.73 / 4.96 | 14.93 / 18.69 | 18.77 / 22.03 / 22.49 | 47/960 | 95.1 % |
| a_nolldec | normal decoder (not .low_latency), with keys | 3.74 / 4.93 | 14.97 / 18.60 | 18.77 / 22.03 / 22.49 | 52/960 | 94.5 % |
| a_noadpf | no ADPF hint session | 2.64 / 3.23 | 14.69 / 18.31 | 17.48 / 20.56 / 20.85 | 19/960 | 98.2 % |
| c_prio0 | + KEY_PRIORITY=0 | 3.01 / 3.60 | 13.40 / 18.15 | 16.61 / 20.69 / 21.13 | 9/960 | 99.2 % |
| c_noop | without KEY_OPERATING_RATE | 4.84 / 5.23 | 14.50 / 18.31 | 19.47 / 22.65 / 23.07 | 17/960 | 98.4 % |
| a_oneinf | at most one uncommitted transaction (hold newer) | 2.66 / 3.31 | 20.48 / 24.95 | 23.05 / 27.35 / 27.71 | 0/960 | 100 % |
| a_av1 | AV1 Main10, 60 Mbit/s | 3.01 / 3.69 | 14.38 / 18.06 | 17.54 / 20.60 / 21.04 | 5/960 | 99.6 % |
| d_100r | HEVC 81 Mbit/s | 3.85 / 4.39 | 14.37 / 18.12 | 18.24 / 21.68 / 21.97 | 17/1200 | 98.7 % |
| d_150r | HEVC 116 Mbit/s | 4.95 / 5.46 | 13.97 / 18.15 | 18.98 / 22.72 / 23.05 | 26/1200 | 98.0 % |
| **e_pl1000** | **phase-locked feed, margin target 1.0 ms** | 2.58 / 3.13 | 11.51 / 11.96 | **14.12 / 14.34 / 14.42** | 5/1560 | 99.7 % |
| **e_pl600** | phase-locked, target 0.6 ms | 2.60 / 3.11 | 11.11 / 11.59 | **13.74 / 13.96 / 14.02** | 10/1560 | 99.4 % |
| **e_pl150** | phase-locked, 116 Mbit/s | 4.96 / 5.56 | 11.56 / 12.22 | **16.60 / 16.86 / 16.97** | 7/1560 | 99.5 % |
| c_pl | phase-locked (old apply-based margin, target 1.5 ms) | 2.60 / 3.08 | 11.27 / 11.88 | 13.91 / 14.23 / 14.32 | 17/2160 | 99.3 % |
| c_pl800 / c_pl400 | old margin, target 0.8 / 0.4 ms: too tight | 2.60 | 10.5 / 18.3 | 13.2 / 13.6 / 21.0 | 192 / 408 | 90 / 77 % |
| c_plnf | phase-locked, no fence keys | 3.72 / 4.70 | 12.07 / 13.09 | 15.83 / 16.18 / 16.30 | 12/2160 | 99.4 % |

SurfaceView-direct mode (`a_direct`/`b_direct`, MediaCodec renders into the SurfaceView) was measured with
`dumpsys SurfaceFlinger --latency` over 126 frames. queued -> present was p50 17.81 / p95 18.60 ms, and
decode (queued -> frame ready) was p50 2.67 ms. These are the same class of numbers as SC mode without phase
lock. The 1-second window covers only one phase, so the comparison is weak.

## Findings

1. **The phase is the largest client term, and fixing it works.** Without alignment the wait from the
   transaction to the latch is uniform between 0.6 and 9.7 ms, which is the random phase against
   SurfaceFlinger's latch. The test app emulates host phase alignment by shifting its 120 Hz feed from
   `swv_get_vsync().margin_us` (gain 0.5 every 24 frames). With alignment:
   - total p50 falls by 2.6-3.0 ms and p99 by 6.4-6.8 ms (16.75 / 20.85 -> 14.12 / 14.42 ms);
   - the spread shrinks to under 2 ms;
   - refreshes become more even (97.6 % -> 99.7 % 1x);
   - at 116 Mbit/s, p99 falls from 23.05 to 16.97 ms.

   This is the client half of PROTOCOL `VSYNC_REPORT`; host-session-net needs the host half.
2. **The real deadline is decode-complete before the latch, not the transaction apply.** Over all runs at
   48-116 Mbit/s, SurfaceFlinger never latched a frame whose output fence had not signalled: the maximum
   decoded - latch was -0.11 ms. The device has `debug.sf.latch_unsignaled=1`, but it does not let a buffer
   through ahead of its decode here. `swv_get_vsync().margin_us` is therefore defined as latch - decoded.
   Phase-lock targets:
   - with that definition, about 0.6-1.0 ms works;
   - with an apply-based margin, a 0.4-0.8 ms target misses often (c_pl800/c_pl400). That definition also
     produced a stable "one frame late" lock at 116 Mbit/s (d_150 in the CSVs), which is why it was dropped.
3. **The output-fence keys pay off.** Removing them adds 0.8-1.1 ms at p50 and about 1.8 ms at p99, both
   without alignment (a_nofence) and with it (c_plnf vs c_pl). Without fences, "decoded" can only be measured
   as the time the buffer reaches the ImageReader, which is p50 3.77 ms after queueing. With fences the
   buffer arrives at p50 1.56 ms and the fence signals at 2.62 ms. The true decode-complete time without
   fences is not observable, so the per-stage split is uncertain. The end-to-end gain above is measured.
4. **The decoder clock needs `KEY_OPERATING_RATE`.** Without it, decode p50 goes from 2.6 to 4.8 ms.
   `KEY_PRIORITY=0` on top makes it worse (3.0 ms). The non-low-latency decoder and "no vendor keys" both
   cost about 1.1 ms of decode.
5. **Decode time grows with bitrate:**
   - 2.6 ms at 48 Mbit/s;
   - 3.85 ms at 81 Mbit/s;
   - 4.95 ms at 116 Mbit/s.

   This is a whole-frame decode on the LL instance. The 70 Mbit/s "bitrate-range" is not enforced, but high
   rates cost real time. The normal decoder at 116 Mbit/s took 6.1 ms. The rate/quality trade belongs in the
   congestion controller.
6. **AV1 vs HEVC:** AV1 decode is about 0.35 ms slower at a similar rate (3.0 vs 2.65 ms). HEVC stays the
   default.
7. **SurfaceFlinger's fixed pipeline remains.** latch -> present is about 10.5 ms (decoded -> present with
   alignment is 11.1-11.5 ms). Only a front-buffer path removes it (research 02 §7.3, M3 experiment).
8. **Holding newer frames until the previous transaction commits** (`SWV_F_ONE_IN_FLIGHT`) gives perfect
   cadence but costs about 6 ms. It is not the default; phase alignment gets the cadence without the cost.
9. **ADPF:** the hint session is created on the Odin (HAL support true). It makes no measurable difference in
   this light load (a_noadpf). It stays on with the fallback.
10. **Composition:** the video layer is a DEVICE (overlay) layer in `Y_CBCR_420_TP10_UBWC`, using the DPU
    inline rotator (ROT_90). No GPU composition happens.
11. **Marker detection:** a GPU readback of a 64x64 cell in the decoded buffer read 1175/1175 frames
    correctly on a clip whose marker toggles every 24 frames (c_marker).

12. **Per-slice input (`BUFFER_FLAG_PARTIAL_FRAME`) is broken on c2.qti (SM8550).** A 4-slice clip was fed as 4
    parts over 2 ms. The decoder emitted a separate picture for each input buffer (3350 output images for 1440
    frames) and the image on screen was corrupt (`android-video/partial_frame_corruption.png`). The "gain" it
    appeared to give (total -1 ms) came from showing incomplete pictures. `swv_submit` with `SWV_IN_PARTIAL` now
    copies each part into one decoder input buffer as it arrives and queues the buffer with the last part. The
    picture is then correct (`partial_frame_fixed_ok.png`), with the same latency as queueing the whole AU at
    the end (rx_last -> present p50 16.00 vs 15.88 ms, f_parts2 vs f_accum on a 99 Mbit/s 4-slice x265 clip).
    This matches research 02 §3.5: there is no sub-frame decode on kalama. Sub-frame gains need column stripes
    (separate decoders) instead.

## Not measured yet / caveats

- Network arrival (rx first/last packet), the host clock mapping and input->photon all need the real host.
  `swv_set_clock` and the CSV `present_host_ns` column exist but are untested.
- HDR10: see `docs/results/hdr.md`.
- The phase-lock numbers come from a client-side emulation. A host-side loop adds network jitter to the
  arrival time.
