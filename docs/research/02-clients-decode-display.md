# 02 — Clients, decode and display (Android first)

Research agent 2 of 3, 2026-12-11. Scope: the client side. What every notable Moonlight-family client does
from "packet arrives" to "photons", what the Odin 2 Portal's decoder and display can actually do, and which
techniques swagstream's Android client should adopt.

Evidence tags used throughout:

- **[device]** read today from the Odin 2 Portal over adb (read-only: getprop, dumpsys, codec XMLs, `cmd gpu vkjson`).
  Screen was left off afterwards.
- **[src]** read in source (repos cloned 2026-12-11; commit given in section 9).
- **[measured-prev]** measured in earlier sessions on the Odin/Thor (artemis-handheld bench logs, pvd notes).
- **[measured-3p]** a third party's published measurement (link given).
- **[web]** documentation / issue / forum (link given).
- **[inferred]** reasoning, not verified. Every inferred item lists how to check it.

---

## 0. Executive summary

1. **The client's biggest latency item is not decode, it is SurfaceFlinger.** On the Odin, SF runs with
   `SF duration = 10.33 ms` at an 8.33 ms vsync [device]: a buffer must be ready ~1.24 refreshes before its
   present, so buffer-ready -> present is 10.3-18.7 ms (≈15 ms average). Earlier sessions measured exactly that:
   ~15 ms "SF ready -> present" in lowest-latency mode, and +16.7 ms "queue -> present" with stock Moonlight
   [measured-prev]. A third party measured 17-20 ms receive -> SF present on a Retroid Pocket 6 (same SoC)
   [measured-3p]. Hardware decode itself is 0.8-1.9 ms at 1080p [measured-prev, measured-3p].
2. **Client latency budget today (1080p120, Wi-Fi, best Moonlight-family path): ≈ 20-24 ms from first packet
   to photons, of which ≈ 70 % is the Android display pipeline.** Balanced (smooth) pacing adds one more
   refresh (≈ 8 ms). See section 4.
3. **Therefore the winning client is the one that attacks the display pipeline**, in this order:
   (a) host/client **phase lock** so each frame finishes decoding just before SurfaceFlinger's latch deadline
   (removes the 0-8.3 ms random phase wait; Nightjar already does a version of this);
   (b) **timestamped release aimed at a known vsync** (`releaseOutputBuffer(idx, t)` from API 33
   `Choreographer.postVsyncCallback` frame timelines) — proven on this device by the artemis-handheld slot pacer;
   (c) keep the video layer a **HWC DEVICE (overlay) layer** — never TextureView/GL composition by default;
   (d) a research spike on a **front-buffer / shared-presentable Vulkan path** (`VK_KHR_shared_presentable_image`
   is present on the Odin [device]) that could remove most of the 10-18 ms SF wait at the cost of tearing risk.
4. **Decoder setup that is known good on SD 8 Gen 2:** `c2.qti.{hevc,av1,avc}.decoder.low_latency` +
   `KEY_LOW_LATENCY=1` + `vendor.qti-ext-dec-low-latency.enable=1` + `vendor.qti-ext-dec-picture-order.enable=1`
   + Qualcomm output fences (`vendor.qti-ext-output-sw-fence-enable.value=1`, `...output-fence.enable=1`,
   `...fence_type=1`) + `KEY_OPERATING_RATE=Short.MAX_VALUE`. **Never** `picture-order.enable=0` on c2.qti (hangs
   with no output, [measured-3p]). Upstream Moonlight sends only `KEY_LOW_LATENCY` on these decoders (it returns
   early when `FEATURE_LowLatency` is advertised) [src].
5. **Odin decoder facts [device]:** HEVC Main/Main10 (+HDR10/HDR10+), AV1 Main 8/10-bit level 6.1, AVC High 6.2;
   **no 4:4:4 in any hardware decoder**; `.low_latency` variants report `bitrate-range 1-70 Mbps` and
   `blocks/s ≤ 3.9 M` (1080p ≤ 480 fps, 4K ≤ ~120 fps) vs 160-220 Mbps for the normal variants; 32 concurrent
   instances; no tunneled playback. No Vulkan Video extensions.
6. **A custom GPU codec does not beat the hardware decoder on decode time** (HEVC 1.4 ms vs PyroWave 3.0-3.8 ms
   last-packet -> decoded on the same SoC at 400 Mbps [measured-3p]). Its only real lever is **sub-frame
   (progressive) presentation**, which requires a front-buffer path anyway. (Qualcomm's own slice-level decode
   output exists only on 8 Gen 3 / 8 Elite, not on the SM8550 — section 3.5.) Keep MediaCodec as the default.
7. **Best existing prior art to study:** Nightjar (RamazanKara/nightjar: Rust engine, Vulkan renderer, AAudio,
   phase-lock reports, display-queue take-back, measured everything) and Nova (papi-ux/nova: source-time pacing
   on API 33 frame timelines). Upstream Moonlight's frame pacing is simple and costs a refresh; Artemis
   20.3.0-experimental.9 has a pacing bug that loses ~5 fps of 120 on SD 8 Gen 2 (issue #416) [measured-prev].
8. **Audio:** the Odin has **no MMAP output** (only MMAP input) [device]; AAudio LOW_LATENCY will land on the
   FastMixer path (4 ms mix period, FastMixer reports 21 ms latency). Use AAudio from native code anyway (no JNI
   hop, tighter buffers), 5 ms Opus frames, and a drift-trimming jitter buffer (Nightjar does this).
9. **OLED rule** shapes UI: stats overlay must be optional, dim and pixel-shifted; idle-stream dimming; black UI.

---

## 1. The Odin 2 Portal: what the hardware/OS really offers [device]

### 1.1 Identity

| Item | Value |
|---|---|
| SoC | QCS8550 (`ro.board.platform=kalama`, IoT variant `_kalama_iot` codec XMLs), Adreno 740 |
| OS | Android 13, API 33, build `TKQ1.231222.001` (AYN, 2025-03-12) |
| Installed clients | `com.limelight` (Moonlight 12.1), `com.limelight.noir` (Artemis 20.3.0-experimental.9), `com.limelight.handhelddebug` (artemis-handheld 20.2.6-handheld.1), GeForce NOW 6.38 |
| Perf settings | `performance_mode=1`, `min_refresh_rate = peak_refresh_rate = 120.00001` (panel pinned at 120 Hz), fan mode 1 |
| ADPF | `dumpsys performance_hint`: HAL support **true**, preferred rate 16.67 ms (SystemUI already uses hint sessions) |
| Qualcomm perf | `vendor.perf.framepacing.enable=1`, perf HAL 2.3 |

### 1.2 Video decoders (from `dumpsys media.player`, i.e. the runtime Codec2 capabilities)

| Decoder | Profiles / max level | bitrate-range | blocks/s (16x16) | Notes |
|---|---|---|---|---|
| `c2.qti.avc.decoder.low_latency` | Baseline/CBP/Main/High/CHP, 6.2 | **1-70 Mbps** | 3,916,800 | FEATURE_LowLatency |
| `c2.qti.avc.decoder` | same | 1-220 Mbps | 7,776,000 | |
| `c2.qti.hevc.decoder.low_latency` | Main, Main10, Main10HDR10, Main10HDR10+, MainStill; High tier 6.2 | **1-70 Mbps** | 3,916,800 | FEATURE_LowLatency; output formats incl. P010 |
| `c2.qti.hevc.decoder` | same | 1-160 Mbps | 7,776,000 | |
| `c2.qti.av1.decoder.low_latency` | Main8, Main10, Main10HDR10, Main10HDR10+; level 6.1 | **1-70 Mbps** | 3,916,800 | FEATURE_LowLatency |
| `c2.qti.av1.decoder` | same | 1-160 Mbps | 7,776,000 | |
| `c2.qti.vp9.decoder.low_latency` | profiles 0/2 (+HDR) | 1-30 Mbps | 2,211,840 | |
| `c2.android.av1.decoder` (sw, libgav1/dav1d) | Main8/10, 5.3 | 1-120 Mbps | 2,073,600 | software |
| `c2.android.hevc.decoder` (sw) | Main only, 5.2 | 1-10 Mbps | 2,000,000 | software, no Main10 |

- Vendor XML (`/vendor/etc/media_codecs_kalama_iot.xml`) declares 1080p performance points of 240 fps and frame
  rate 1-480 for all c2.qti H.264/HEVC/AV1 decoders; `media_codecs_performance_kalama_iot.xml` measured-frame-rate
  ranges at 1080p are 220-800 fps for the HEVC/AV1 low-latency decoders, 120-410 for AVC low-latency.
- **No 4:4:4 anywhere**: no HEVC RExt profile, no AV1 High/Professional profile. Any "4:4:4" must be done by
  packing chroma into a 4:2:0 frame (Nightjar's "full chroma packed into HEVC/AV1") or by a GPU codec.
- **The 70 Mbps figure is advisory** (MediaCodec does not enforce `bitrate-range`); Moonlight users stream well
  above it. Still, it is the vendor's stated envelope for the low-latency instances — test 100-150 Mbps on the
  `.low_latency` decoder for decode-time regressions before relying on it [inferred; check with a bitrate sweep].
- 32 concurrent instances (relevant for multi-stripe ideas, section 7.4).
- No `FEATURE_TunneledPlayback` (tunneling is irrelevant anyway: it is AV-sync playback, not low latency).
- `video_system_specs.json` loads Qualcomm C2 plugins `libqc2vppfilter.so` and `libqcodec2_imgtxrfilter.so`
  (VPP post-processing). Nothing should enable VPP for streaming.

### 1.3 Display and SurfaceFlinger

| Item | Value | Why it matters |
|---|---|---|
| Panel | 1080x1920 portrait native, rotated to landscape; modes 60.000004 and **120.00001 Hz**; HDR10 + HLG; max 420 nits, max-avg 210, min 0.323 | Stream exactly 120.000 fps; HDR target 420 nits |
| Panel type | **DSI command mode** (`Mode:Command`), `TransferTime 6526 us` (min 6276), `PartialUpdate:false`, `QSync:false` (no VRR) | The DPU pushes each frame into the panel's RAM over ~6.5 ms after TE; no VRR possible |
| Scan direction | native portrait rows = **columns in landscape** | Any tear line / beam race runs left->right in landscape, not top->bottom |
| SF config | `use_phase_offsets_as_durations=1`; at 120 Hz **app duration 13.67 ms, SF duration 10.33 ms**, app phase +1 ms, SF phase -2 ms | SF latches ~10.3 ms before the present -> ≥1.24 refreshes of pipeline |
| Display info | `appVsyncOffset 1 ms`, `presentationDeadline 11.33 ms` | Matches the SF duration (+1 ms) |
| Latch | `debug.sf.latch_unsignaled=1` (latch buffers whose acquire fence has not signalled), `auto_latch_unsignaled=0` | Lets a decoder output fence overlap decode with SF's wait (section 3.2) |
| Composition | all current layers `DEVICE` (SDE pipes); `max_frame_buffer_acquired_buffers=3`; `enable_hdr10_gpu_target=1` | A SurfaceView video layer can be a pure overlay |
| Colour | `persist.sys.sf.color_mode=9` (Display P3) with a **non-identity colour matrix** (diag ≈ 0.84 / 0.94 / 0.81) active | Some AYN colour/night setting is desaturating the panel; check it before judging image quality [inferred source of the matrix] |
| HWC HDR | hdr10 = true, hlg = true, hdr10plus = false, dv = false | HDR10 static metadata only |
| Missed frames | SF counters since boot: HWC missed 2965, GPU missed 53 | Normal background noise |

### 1.4 GPU (Vulkan, from `cmd gpu vkjson`)

- Adreno 740, Vulkan **1.3.128**, 113 device extensions.
- Present: `VK_ANDROID_external_memory_android_hardware_buffer`, `VK_KHR_sampler_ycbcr_conversion`
  (MediaCodec output can be imported zero-copy), `VK_GOOGLE_display_timing` (past present times + desired present
  time), **`VK_KHR_shared_presentable_image`** (front-buffer rendering), `VK_KHR_incremental_present`,
  `VK_EXT_subgroup_size_control` (min 64 / max 128, required-size stages = compute only), `computeFullSubgroups`,
  `VK_KHR_shader_float16_int8`, 8/16-bit storage, integer dot product, timeline semaphores, external fence fd.
- **Absent:** every `VK_KHR_video_*` extension (no Vulkan Video decode on this driver).
- Queues: 3x graphics+compute, 1x transfer. Shared memory 32 KiB per workgroup.

### 1.5 Audio

- Primary output: `AUDIO_OUTPUT_FLAG_PRIMARY|FAST`, 48 kHz, HAL frame count 192 (4 ms), FastMixer mix period
  4 ms, FastMixer-reported latency 21 ms; audio policy lists the primary output latency as 61 ms (HAL estimate).
- MMAP: `aaudio.mmap_policy=2`, `mmap_exclusive_policy=2`, `hw_burst_min_usec=2000`, but the audio policy only has
  an **`mmap_no_irq_in` input profile — there is no MMAP output profile**, so AAudio playback cannot get the
  MMAP/NOIRQ path on this firmware; AAudio LOW_LATENCY falls back to the FastMixer ("legacy fast") path.
- A deep-buffer output exists (1920 frames) — avoid it (it is what plain AudioTrack without the low-latency flag
  can land on).

### 1.6 Wi-Fi (at query time)

5 GHz, Wi-Fi 6 (11ax), 160 MHz capable (max 2401 Mbps), current TX 1441 / RX 864 Mbps at RSSI -63. No MLO
(Android 13 has no MLO API anyway). Earlier sessions saw the Odin hop between saved networks and stall for
0.1-2.7 s every 20-30 s on a weak AP [measured-prev] — the client should surface link changes in its stats.

---

## 2. Client survey

### 2.1 Overview table

| Client | Platform / engine | Decoder low-latency setup on c2.qti | Render path | Pacing modes | Audio | Notable |
|---|---|---|---|---|---|---|
| **Moonlight Android** (moonlight-stream, 12.x, master `b33c545`) | Java + moonlight-common-c (JNI) | `KEY_LOW_LATENCY` only (try 0 returns early when `FEATURE_LowLatency` is set); vendor keys + operating rate only on fallback tries | SurfaceView, sync MediaCodec, `releaseOutputBuffer(idx, t)` | Latency (newest-only, release `nanoTime`), Balanced (Choreographer, queue ≤ 2), Smoothness/Cap-FPS (release ts 0, never dropped) | AudioTrack `PERFORMANCE_MODE_LOW_LATENCY`, 2x5 ms buffer | Unbuffered input dispatch; Wi-Fi HIGH_PERF+LOW_LATENCY locks; `setFrameRate(FIXED_SOURCE, CHANGE_ALWAYS)`; new: `Surface.setProducerThrottlingEnabled(false)` on Android 17 |
| **Artemis** (ClassicOldSong, "moonlight-noir", 20.3.x) | Java fork of the above | "Ultra Low Latency" toggle: + picture-order 1, qti low-latency, **sw fence + output fence + fence_type 1** (from alonsojr1980), Tegra/MTK presets | SurfaceView; GLSurfaceView for AI-SBS 3D | upstream modes + "LFR" (drop queued frames) | AudioTrack | Virtual display, Apollo integration; **20.3.0-experimental.9 forces BALANCED + latest-only drain -> ~115 of 120 shown on SD 8 Gen 2** (issue #416) |
| **artemis-handheld** (JorreFog, local) | Artemis fork | Artemis keys | SurfaceView | **Slot pacing** on API 33 `postVsyncCallback` (one frame per refresh slot, 12.5 ms margin), never-drop Smoothness/Cap | AudioTrack | Measured with SF ground truth (section 4.2); HHPACING telemetry; DSCP/thread priority in common-c |
| **Nova** (papi-ux, 1.5.0, Kotlin) | Kotlin rewrite of Artemis; common-c + 13 patches | Artemis keys (behind "Ultra Low Latency") + operating rate + priority 0 | SurfaceView; Vulkan swapchain for PyroWave | latency (default: newest + second 2 ms dequeue), balanced (queue 2, Choreographer), cap-fps, smoothness, warp x2/x4, **source-time pacing** (RTP source timestamps -> local clock, API 33 frame timelines) | AudioTrack | Polaris API (session telemetry, ABR, display modes), companion screen on Thor |
| **Moonlight V+** (qiin2333, most-starred fork, ~5.1k) | Java fork | alonsojr1980 SoC keys | SurfaceView (+ framegen dir, PyroWave runtime dir) | upstream | AudioTrack | 144/165 Hz, up to 800 Mbps, live bitrate, HDR calibration profiles, HLG, 1% lows overlay, frame generation |
| **moonlight-android-turbo** (alonsojr1980) | Java fork | origin of the sw-fence / output-fence keys ("most important flag for latest Snapdragons") | SurfaceView | upstream | AudioTrack | Basis of the Artemis/V+ "ULL" keys |
| **Axixi2233** (~2.5k) | Java fork | output fence keys | SurfaceView/TextureView/GL options | upstream | AudioTrack | Stereo3D/framegen/haptics optional modules |
| **Nightjar** (RamazanKara, ex-"butterpollo") | **Rust engine** shared across 6 platforms + Kotlin UI | per-chip key ladders, declared-vendor-param discovery (API 31+), hang detector that retries without vendor keys | Direct MediaCodec->SurfaceView by default; optional **Vulkan renderer** (AHardwareBuffer import, HDR10/HLG/HDR10+ on Android 10-14, SGSR/FSR), PyroWave Vulkan decoder | Lowest latency / Balanced (next free refresh with host phase-lock reports) / Smoothest / PC's frame times / Real VRR; "take back display queue delay" | **AAudio** low-latency, PLC, drift trimming | **ADPF hint sessions** on decode threads (`DecoderPerformanceHints.java`); measurement culture: per-frame CSV, `dumpsys SurfaceFlinger --latency` validation, decoder benchmark DB, input-latency probe, Wi-Fi facts in overlay |
| **DELOS** (DELOS-STREAM, Artemis fork for handhelds) | Java + native | Artemis keys | SurfaceView; PyroWave/SGSR GL renderer | `PhaseLockPacer`, `NanoPacer` | native AAudio | Frame generation via Adreno `GL_QCOM_frame_extrapolation` + `GL_QCOM_motion_estimation` |
| **Moonlight-qt** (`c8b3e89`) | C++/Qt, FFmpeg | n/a (desktop) | D3D11VA, VAAPI/EGL, DRM, VDPAU, VT (AVSampleBufferLayer/Metal), **libplacebo Vulkan** | Pacer with vsync thread (DX, Wayland), `MAX_QUEUED_FRAMES 3`, drop-oldest | SDL | Best desktop reference for HDR via libplacebo |
| **Moonlight iOS** (`002c6a0`) | ObjC, VideoToolbox | n/a | `AVSampleBufferDisplayLayer` fed from a `CADisplayLink` callback | pacing on: keep 1 frame pending (1 frame extra latency) | AudioQueue/AVAudio | `preferredFrameRateRange` pinned to stream fps |
| **Moonlight-Switch** (XITRIX) | C++ borealis, FFmpeg | nvtegra hwaccel; Switch 2 native decoder backend | deko3d renderer | simple | audren | Has an Android FFmpeg-MediaCodec backend too; Switch 2 decoder tracing |

### 2.2 Per-client detail: good / bad

**Moonlight Android (upstream)** — `app/src/main/java/com/limelight/binding/video/MediaCodecHelper.java`,
`MediaCodecDecoderRenderer.java`, `Game.java`.
- Good: robust decoder selection with a long errata list (`decoder-errata.txt`), fallback ladder of
  `configure()` tries (`setDecoderLowLatencyOptions(format, info, tryNumber)`), RFI on c2.qti AVC/HEVC/AV1,
  direct submit (decode units submitted from the receive thread, `CAPABILITY_DIRECT_SUBMIT`), unbuffered input
  dispatch for all input classes (`Game.java:255`, plus per-touch `requestUnbufferedDispatch(event)`),
  `Surface.setFrameRate(fps, FIXED_SOURCE, CHANGE_FRAME_RATE_ALWAYS)`, Wi-Fi HIGH_PERF + LOW_LATENCY locks,
  `preferMinimalPostProcessing`, GameManager state.
- Bad: on a decoder with `FEATURE_LowLatency` it sends **only** `low-latency=1` on try 0
  (`MediaCodecHelper.java:502-509`) — none of the Qualcomm vendor keys, no operating rate. Balanced mode is a
  Choreographer `postFrameCallback` loop on a default-priority thread that releases one queued frame per vsync
  with `frameTimeNanos - appVsyncOffset` (a timestamp in the past = "next vsync") and a queue of up to 2
  (`OUTPUT_BUFFER_QUEUE_LIMIT = 2`): up to two frames of standing latency. Smoothness/Cap-FPS release with
  timestamp 0. The 50 ms `dequeueOutputBuffer` timeout is fine (it returns as soon as a frame is ready). Audio via
  Java `AudioTrack` with a JNI hop. No present-time telemetry (`OnFrameRenderedListener` is wired but compiled out
  in the forks that inherited `USE_FRAME_RENDER_TIME=false`).
- Measured on the Odin [measured-prev]: Moonlight 12.1 showed ~114 of 120 fps in a game with SF presents at a
  constant +16.7 ms after queueing (two refreshes).

**Artemis (ClassicOldSong)** — same files + `PreferenceConfiguration.java`.
- Good: "Ultra Low Latency" adds the Qualcomm vendor keys *and* the output-fence keys even when
  `FEATURE_LowLatency` is advertised (`MediaCodecHelper.java:553-611`); safe-set wrappers; Apollo virtual-display
  integration; clientRefreshRateX100 sent in the SDP.
- Bad: settings sprawl; experimental builds regress (exp.9 forced BALANCED + latest-only path → ~115/120 on
  S23 Ultra, Tab S9 Ultra, Odin 2 Portal — https://github.com/ClassicOldSong/moonlight-android/issues/416 and
  [measured-prev]); the log line `Balanced: preferLowerDelays=...` is a decoder profile, not the pacing mode
  (a trap that cost an evening).

**artemis-handheld (our own fork)** — `docs/PACING-MEASUREMENTS.md`, slot pacer in `MediaCodecDecoderRenderer`.
- Good: the only client in the family measured against **SurfaceFlinger actual present times** on this exact
  device. Slot pacing (API 33 `postVsyncCallback`, frame-timeline expected present, margin 12.5 ms) gives 99.8 %
  even presents at 120 fps with decode-done -> on-screen p50 22.5 ms vs 26.2 ms for upstream Balanced.
  Found that `OnFrameRenderedListener` on c2.qti reports the *requested* render time, not the real present.
- Bad: still MediaCodec->SurfaceView, so it inherits SF's ~1.4-refresh pipeline; Java audio.

**Nova (papi-ux)** — `app/src/main/java/com/papi/nova/binding/video/{MediaCodecHelper.kt,
MediaCodecDecoderRenderer.kt,FramePacingPolicy.kt,sourcetime/*}`.
- Good: **source-time pacing**: maps per-frame host RTP source timestamps to the local clock (lower envelope,
  8-frame warm-up), holds frames to a learnt target delay with a 3-12 ms adaptive reserve and releases at most one
  frame per reachable vsync using API 33 frame timelines (`SourceTimeFrameTimelineVsync`). Renderer thread at
  URGENT_DISPLAY. Rich host API (session telemetry, ABR, Polaris display modes). Measured on the Thor with a KMS
  dongle host: 118.9 of 120 rendered, decode 0.77 ms (AV1 low_latency) [measured-prev].
- Bad: default "latency" mode does a *second* `dequeueOutputBuffer` with a 2 ms timeout every frame (up to 24 %
  of a 120 Hz period wasted); "pace by host frame times" made things worse on the Thor [measured-prev, BRIEF];
  HDR capability sent as all zeros (no panel luminance reaches the host); one stream per process.

**Moonlight V+ (qiin2333)** — biggest community fork; README lists 144/165 Hz, up to 800 Mbps, per-device HDR
calibration profiles, HLG, live bitrate, 1 % low FPS in the overlay, frame generation module, PyroWave runtime.
Decoder keys from alonsojr1980. Feature-rich, latency path is upstream's.

**Nightjar (RamazanKara)** — the most engineered client in the ecosystem today and the closest to swagstream's
goals. Docs worth reading in full: `docs/decoder-flags.md`, `docs/measurements.md`, `docs/video-and-latency.md`,
`docs/early-decode.md`, `docs/real-vrr.md`, `docs/devices.md`.
- Good: per-chip decoder key ladders with automatic hang detection (5 s without input -> reset -> retry without
  vendor keys) and logging of applied/dropped keys; on SD 8 Gen 2 (Retroid Pocket 6) HEVC 1080p60 decode
  **1.43-1.49 ms median, client total 2.3-2.5 ms, "end to end" 7.5-8.0 ms** (`decoder-flags.md`);
  **Balanced = "next free refresh" with host phase-lock reports**: 0.10 % off-expected intervals at 120 fps vs
  7.73 % without, for ~1 refresh more delay than Lowest latency (**25 vs 17 ms receive -> present, medians**,
  measured with `dumpsys SurfaceFlinger --latency`); "take back display queue delay" (drop one frame when the
  display queue holds a refresh too many for 3 s); optional Vulkan renderer with HDR10/HLG/HDR10+, SGSR/FSR;
  AAudio with packet-loss concealment and clock-drift trimming; decoder benchmark + device result DB.
- Bad / caveats: enormous scope (6 platforms, library, sharing, frame warp); many features need its own host
  (Rubylight); measured on Retroid/Fold/TCL, not on AYN devices.

**Moonlight-qt** — `app/streaming/video/ffmpeg-renderers/pacer/pacer.cpp`: a vsync thread (DXGI or Wayland
presentation feedback) pulls frames from a queue of ≤ 3, dropping the oldest. libplacebo Vulkan renderer
(`plvk.cpp`) is the cleanest HDR path in the family.

**Moonlight iOS** — `Limelight/Stream/VideoDecoderRenderer.m`: decode units are pulled in a `CADisplayLink`
callback (`LiPollNextVideoFrame`), decoded by VideoToolbox and enqueued to an `AVSampleBufferDisplayLayer`;
with pacing on it deliberately keeps one frame pending ("at the cost of 1 frame of latency").

**Moonlight-Switch** — FFmpeg decoder with per-platform helpers (`FFmpegVideoDecoderDekoHelpers.cpp`,
`...AndroidHelpers.cpp`), deko3d renderer, a native Switch 2 decoder with tracing (`switch/Switch2VideoDecoder.cpp`).
Not relevant for Android latency beyond showing that a pull-at-vsync renderer is the common design.

**DELOS (DELOS-STREAM/DELOS-android)** — Artemis fork for handhelds, tested against Vibepollo. Has a
`PhaseLockPacer` and `NanoPacer`, native `aaudio_renderer.c`, Wi-Fi lock holder, PyroWave + SGSR, and "DELOS Tide"
frame generation built on Adreno's **`GL_QCOM_frame_extrapolation`** / **`GL_QCOM_motion_estimation`**
(`app/src/main/jni/pyrowave-renderer/sgsr_frame_generation.cpp`) — the only client using Adreno hardware motion
estimation. Its README warns that fast camera turns warp. https://github.com/DELOS-STREAM/DELOS-android

**chiaki-ng Android** (PS Remote Play) — NDK MediaCodec without vendor low-latency keys, immediate
`releaseOutputBuffer(..., true)`, **Oboe** audio. https://github.com/streetpea/chiaki-ng

### 2.3 Known bugs and lessons from issue trackers [web]

| Problem | Where | Lesson for swagstream |
|---|---|---|
| Rendered fps < incoming fps on SD 8 Gen 2 (S23U, Tab S9U, Odin 2 Portal: ~115 of 120) | Artemis #416, [measured-prev] | Never "present newest now" at 120 fps; one frame per refresh slot |
| Random lag spikes with Balanced on SD 8 Gen 2 | moonlight-android #1432 | Pacer thread priority + bounded queue + telemetry |
| Panel drops to 60/90 Hz under dynamic refresh when no frame-rate hint is set | moonlight-vplus #707 | Always `setFrameRate(fps, FIXED_SOURCE, CHANGE_FRAME_RATE_ALWAYS)` |
| **Gyro/accel freezes 12-25 % of play time on an AYN Thor**: ENet's packet throttle drops *unreliable* motion packets when reliable stick packets drive the throttle down under Wi-Fi jitter (freezes cluster at 40-149 ms) | moonlight-vplus #851 | Don't share a throttled ENet channel between reliable and unreliable input; own input transport |
| AudioTrack FAST flag denied (frameCount 480 -> 6152) → ~300 ms audio lag, gone with an Oboe renderer | moonlight-android #1238 | Use AAudio/Oboe, verify the granted path (`getPerformanceMode`, burst size) |
| AV1 decode 2-4 ms → 10-14 ms after a Samsung firmware update; back < 1 ms with the Snapdragon low-latency keys | Artemis #488 | Always send vendor keys; re-benchmark per firmware |
| Odin 2 Portal decoded only 40-50 of 60 fps until ULL + LFR + performance profile; ~1-2 ms decode afterwards (anecdote); Thor 3.5-5 ms without | Apollo discussion #1475 | Keys + performance profile matter on AYN firmware |
| HDR washed out / greyed (host virtual display reports 3800-nit peak; first-launch HDR) | Artemis #372, moonlight-android #1340, vplus #395 | Send real panel luminance; set dataspace before the first frame |
| Decode 10-30 ms on MediaTek/Exynos/Amlogic | moonlight-android #1241, #1355, #1285, #1176 | Not our hardware, but the key-ladder design must degrade safely |
| Overlay "decode latency" not trustworthy ("trust your feeling") | Artemis release notes v12.1.250415 | Measure with SF/Perfetto truth, not app counters |
| Frame generation (lsfg-vk) crashes on Retroid Pocket 5 although the support check passes | moonlight-vplus #452 | Gate GPU features on a real smoke test |

Issue URLs: https://github.com/ClassicOldSong/moonlight-android/issues/416 , .../issues/488 , .../issues/372 ;
https://github.com/moonlight-stream/moonlight-android/issues/1432 , .../issues/1238 , .../issues/1340 , .../issues/1241 ;
https://github.com/qiin2333/moonlight-vplus/issues/707 , .../issues/851 , .../issues/452 ;
https://github.com/ClassicOldSong/Apollo/discussions/1475 .

### 2.4 Published decode numbers (Nightjar decoder benchmark, 1080p60 clip, median ms) [measured-3p]

| Device | SoC | H.264 | HEVC | AV1 |
|---|---|---|---|---|
| Galaxy S25 Ultra | SD 8 Elite | 0.60 | 0.55 | 0.39 |
| OnePlus 13 | SD 8 Elite | 0.88 | 0.73 | 1.58 |
| Retroid Pocket 6 (from `decoder-flags.md`, in-stream) | **SD 8 Gen 2** | — | 1.43-1.49 | — |
| iPlay 70 Mini Ultra | SD 7+ Gen 3 | 1.35 | 1.10 | — |
| Shield Pro | Tegra X1+ | 1.83 | 2.06 | — |
| iQOO 7 | SD 865/870 | 2.42 | 2.83 | — |
| Reno 10 Pro+ | SD 8+ Gen 1 | 4.48 | 4.26 | — |
| Galaxy S24+ | Exynos 2400 | 12.79 | 12.72 | 10.53 |

Our own [measured-prev] SD 8 Gen 2 numbers: Thor AV1 low_latency 0.77 ms (KMS host, Nova) and 1.84 ms (other
session). Nightjar's README claims 6.92 ms median end-to-end "picture age" (0.92 ms decode) for HEVC 1080p60
40 Mbit/s over 5 GHz Wi-Fi on Android — the best published Android figure in the family (author-measured).


---

## 3. Decoder setup in depth

### 3.1 The key ladder (what to send on `c2.qti.*.low_latency`)

| Key | Value | Source | Status on SD 8 Gen 2 |
|---|---|---|---|
| decoder name | `c2.qti.<codec>.decoder.low_latency` | all | Advertises FEATURE_LowLatency [device] |
| `low-latency` (`KEY_LOW_LATENCY`) | 1 | Android 11 API | Always send |
| `vendor.qti-ext-dec-low-latency.enable` | 1 | Qualcomm vendor ext | Send (Artemis ULL, Nova, Nightjar) |
| `vendor.qti-ext-dec-picture-order.enable` | **1** | Qualcomm | 1 = output in decode order (no reorder wait). **0 hangs** c2.qti HEVC LL with zero output [measured-3p Nightjar, Retroid Pocket 6] |
| `vendor.qti-ext-output-sw-fence-enable.value` | 1 | alonsojr1980 ("8 Gen 2") | Send; the decoder returns the output buffer with a fence before the picture is finished |
| `vendor.qti-ext-output-fence.enable` + `.fence_type` | 1 / 1 (sw) | alonsojr1980 ("8s Gen 3, Elite") | Send; harmless where unknown (ignored) |
| `KEY_OPERATING_RATE` | `Short.MAX_VALUE` | Moonlight | Send on Adreno ≠ 620 (crashes on SD 765G) |
| `KEY_PRIORITY` | 0 (real-time) | Moonlight | Only *instead of* operating rate (rate + priority crashed decoders) |
| `vendor.qti-ext-dec-frame-drop.enable` | — | Nightjar | **Don't** (let decoder drop pictures; no measured gain) |
| `vendor.qti-ext-dec-info-misr.disable`, `instant-decode.enable`, `error-correction.conceal` | 1 if declared | Nightjar (API 31+ declared params) | Optional; API 31+ lets us list declared params via `MediaCodec.getSupportedVendorParameters()` |
| `KEY_MAX_INPUT_SIZE` | ≥ largest frame | Nightjar | Needed above ~125 Mbps |

Implementation rules worth copying from Nightjar: build each try's format from scratch; log applied/dropped keys;
detect "configure OK but no output for N s" and retry without vendor keys; persist per-decoder success.

### 3.2 Why the output fence matters on this device [inferred, needs a measurement]

With sw output fences the decoder can hand the app an output buffer whose content is still being written,
guarded by a fence. The Odin runs `debug.sf.latch_unsignaled=1` [device], so SurfaceFlinger can latch such a
buffer at its wake-up and only the HWC waits on the fence. Net effect: decode time overlaps SF's latch wait
instead of adding to it. This is the most plausible explanation of alonsojr1980's note that the sw fence is "the
most important flag" on recent Snapdragons. **Check:** A/B the fence keys with SF `--latency` (ready vs latch
times) and Perfetto FrameTimeline at 120 fps.

### 3.3 How many frames does the decoder hold?

- With picture-order=1 and a P-only stream (no B-frames, which every NVENC ULL host uses), the C2 decoder outputs
  each picture as soon as it is decoded — 0 frames of reorder delay. Measured decode (queue -> output) 0.77-1.84 ms
  on the Thor (AV1 LL, Nova), 1.43-1.49 ms HEVC on the RP6 (Nightjar).
- The artemis-handheld HHPACING "receive -> release" of **6.6 ms p50** on the Odin (HEVC 60 Mbps, 120 fps)
  [measured-prev] is first packet -> release, i.e. includes the frame's air time and the depacketizer. That gap
  (6.6 vs ~1.5 ms decode) is the network/reassembly part and is worth instrumenting per hop (section 8).
- `releaseOutputBuffer` with a future timestamp holds that buffer until it is shown; keep ≤ 2 held, the
  decoder's output pool is small.

### 3.4 Slices, partial input

- Upstream requests 4 slices per frame only for old Qualcomm decoders (`getDecoderOptimalSlicesPerFrame`);
  modern c2.qti gets 1. MediaCodec accepts partial input (`BUFFER_FLAG_PARTIAL_FRAME`, API 26) but Qualcomm's C2
  component still outputs whole pictures only on SM8550; slice-level output (`SLICE_DECODE`/`EARLY_NOTIFY`)
  exists only in the 8 Gen 3 / 8 Elite driver tables (section 3.5). Slices would only help by letting the host start sending earlier (host side).

### 3.5 What the Qualcomm video driver says (downstream `msm_vidc` platform files) [src]

Read in Qualcomm's downstream video kernel driver (CodeLinaro `video-driver`; platform tables `kalama.c` = SM8550,
`pineapple.c` = SM8650, `sun.c` = SM8750; control logic `msm_vidc_control.c`):
- **Output-buffer fence (`META_OUTBUF_FENCE`, `SW_FENCE_ID/FD`) exists on kalama** for H.264/HEVC/VP9/AV1 decode,
  and `msm_vidc_adjust_dec_outbuf_fence()` **disables it unless `OUTPUT_ORDER` (picture order = decode order) is
  enabled** — so the fence keys only work together with `vendor.qti-ext-dec-picture-order.enable=1`. This is the
  mechanism behind section 3.2.
- **Sub-frame decode is NOT available on our SoC:** `SLICE_DECODE` and `EARLY_NOTIFY_ENABLE` (output notification
  before the whole picture is decoded) exist only in the pineapple (8 Gen 3) and sun (8 Elite) tables, gated on
  low-latency + decode order + output fence. kalama has neither. A future client on 8 Gen 3/Elite hardware could get
  slice-level output; the Odin/Thor cannot.
- `LOWLATENCY_MAX_BITRATE = 70 Mbps` appears in the kalama table (encoder side); the runtime `bitrate-range` of the
  `.low_latency` decoders is also 70 Mbps [device]. Treat > 70 Mbps on the LL decoder as "verify decode time".
- `LOWLATENCY_MODE` (`V4L2_CID_MPEG_VIDC_LOWLATENCY_REQUEST`) is the kernel control that
  `vendor.qti-ext-dec-low-latency.enable` / `KEY_LOW_LATENCY` end up setting for DEC on all four codecs.
- AOSP SurfaceFlinger (Android 13, `SurfaceFlinger.cpp::getLatchUnsignaledConfig`): `debug.sf.latch_unsignaled=1`
  -> `LatchUnsignaledConfig::Always` (otherwise `AutoSingleLayer`). The Odin is set to Always [device].


---

## 4. Client-side latency budget: packet arrival -> photons (Odin, 1080p120)

### 4.1 Budget

| Stage | Typical | Range | Evidence | Lever |
|---|---|---|---|---|
| A. Frame air time (first -> last packet) at 60-100 Mbps | ~1 ms | 0.5-3 ms; Wi-Fi stalls 100 ms+ | 83 KB frame at ~600-800 Mbit/s effective; arrival jitter sd 1.5 ms [measured-prev] | host pacing, 160 MHz, 6 GHz, AP config |
| B. FEC/reassembly wait | 0 (no loss) | +RTT on RFI/IDR | common-c submits on completion | FEC % / ABR |
| C. Depacketize + JNI + queueInputBuffer | 0.2-1 ms | | Nightjar "client total minus decode" ≈ 1 ms | direct submit, native thread priorities, ADPF |
| D. Decode (HW) | 0.8-1.9 ms | to 2.1 p95 | Thor 0.77/1.84, RP6 1.43-1.49 [measured] | LL decoder + keys |
| E. Release / pacing hold | 0 (lowest latency) | +0-8.3 ms (balanced) | slot pacer, Nightjar | phase lock (section 5) |
| F. SurfaceFlinger: ready -> latch -> present | **≈ 15 ms** | 10.3-18.7 ms | SF duration 10.33 ms [device]; ~15 ms measured [measured-prev]; RP6 17-20 ms receive->present [measured-3p] | phase lock, front buffer, fences |
| G. Panel: present (TE) -> pixels | ~3-4 ms average | 0-6.5 ms across the screen | command-mode transfer 6.5 ms [device] | none (hardware) |
| **Total (lowest-latency pacing)** | **≈ 21-23 ms** | 15-35 ms | consistent with Nightjar's 17 ms receive -> present + panel | |
| Total (balanced, one frame per refresh) | ≈ 29-31 ms | | Nightjar 25 ms receive -> present; artemis-handheld 22.5 ms decode-done -> present | |

Context for the whole chain (host side belongs to report 01/03): host capture+encode measured 2.3-2.9 ms with KMS
capture [BRIEF]; Wi-Fi one-way ~1-3 ms. So a realistic best-in-class glass-to-glass today is ≈ 28-35 ms at 120 Hz,
of which the client's display pipeline (E+F+G) is the dominant share.

### 4.2 Measured pacing modes on the Odin (artemis-handheld, 2026-12-03, HEVC 60 Mbit/s, SF ground truth)

| Mode | fps | Even spacing (actual presents) | Decode done -> on screen p50 / p95 |
|---|---|---|---|
| Lowest latency (newest frame, present now) | 120 | 91.8 % (8 % skipped refreshes) | ~15 ms (SF ready -> present) |
| Balanced, upstream (Choreographer, queue 2) | 120 | 99.7-99.9 % | 26.2 / 30.2 ms |
| **Balanced, slot pacing (API 33 frame timelines)** | 120 | **99.8 %** | **22.5 / 26.6 ms** |
| Lowest latency | 60 | 94.0 % | ~18 ms |
| Balanced, upstream | 60 | 99.8 % | 39.4 / 46.7 ms |
| Balanced, slot pacing | 60 | 99.6 % | 31.0 / 37.4 ms |
| Cap FPS slot (stream 119) | 120 | 99.4 % | 19.2 / 33.4 ms |

Lessons: (1) SF needs ~1.4 refreshes between buffer and present — margins below 10 ms aimed at slots already gone;
(2) "newest frame, present now" loses ~8 % of refreshes at 120 fps because arrival jitter (sd 1.5 ms) puts two
frames into one SF latch window; (3) on Android 13 the real present runs at a fixed phase from the Choreographer
frame time (7.2 ms on the Thor) and must be read from `FrameTimeline.getExpectedPresentationTimeNanos()`, not
guessed; (4) `OnFrameRenderedListener` on c2.qti is useless as ground truth (reports the requested time).

---

## 5. Display path techniques, ranked by expected gain on the Odin

| # | Technique | Expected gain | Cost / risk | Status |
|---|---|---|---|---|
| 1 | **Host<->client phase lock**: client reports (decode-done time − SF latch deadline) per frame; host shifts its capture/encode phase (or the virtual output's vblank phase by a tiny mode tweak) so frames land 1-2 ms before the deadline | removes the random 0-8.3 ms phase wait: **≈ 4 ms average, 8 ms worst** at 120 Hz; makes "lowest latency" also smooth | needs host control of capture phase (KMS dummy plug runs its own vblank — coordinate with host agent); drift ~ppm needs continuous correction | Nightjar + Rubylight host: control message 0x5530 "phase lock" reports how long frames wait for the next display latch so the host times frames to land just before it (`docs/PARITY-MATRIX.md`, `docs/video-and-latency.md`); DELOS has a `PhaseLockPacer` [src] |
| 2 | **Slot pacing on frame timelines** (`postVsyncCallback`, release ts = expected present − period/2) with adaptive lead (0/1 refresh) and one-frame-per-slot | even cadence at ≤ +1 refresh; −4 ms vs upstream Balanced | proven on this device | artemis-handheld, Nova |
| 3 | **Keep the video a DEVICE overlay layer**: SurfaceView, no alpha/rounded corners/scaling surprises, no TextureView, overlays as separate small layers | avoids GPU composition (+1 refresh, +power) | none | check `dumpsys SurfaceFlinger` composition type in tests |
| 4 | **Decoder output fences + latch_unsignaled** (section 3.2) | 0.5-1.5 ms (overlap decode with SF wait) | already used by forks; verify | measure |
| 5 | **Front-buffer / shared-presentable Vulkan path**: decode (MediaCodec -> AHardwareBuffer via ImageReader) -> Vulkan import (YCbCr sampler) -> one blit into a `VK_PRESENT_MODE_SHARED_CONTINUOUS_REFRESH_KHR` image that the HWC scans out directly; write each frame "behind the beam" | potentially **−8 to −12 ms** (skips SF's latch-to-present queue); enables sub-frame/striped presentation | tearing if the write crosses the scan position (scan runs left->right in landscape); Qualcomm's DPU auto-refreshes a single-buffered layer only if it is the *only* app layer (section 7.5); +GPU copy ~0.3 ms; power | **research spike** — see section 7.3 |
| 6 | `ASurfaceControl`/`ASurfaceTransaction` present path (`setBuffer` + `setDesiredPresentTime`/`setFrameTimeline(vsyncId)`, per-frame present fences via OnComplete) | exact vsync targeting + true present feedback; small latency gain vs #2 | NDK rewrite, UBWC/PRIVATE format must be preserved | optional, after #2 |
| 7 | 60 fps on 120 Hz: keep panel at 120, choose odd/even phase by readiness | up to 8.3 ms vs a 60 Hz mode | none | artemis-handheld (stride-2 fix) |
| 8 | `Surface.setFrameRate(120, FIXED_SOURCE, CHANGE_FRAME_RATE_ALWAYS)` + `preferMinimalPostProcessing` | keeps 120 Hz, disables vendor post-processing | none | all clients |
| 9 | Reduce SF durations via `debug.sf.*` props | could cut F by a few ms | needs SF restart = root; not shippable | lab only |

Not worth it: TextureView (extra GPU pass + latch), MediaCodec tunneling, VPP filters, client-side frame
interpolation for latency (adds a frame), GLSurfaceView post-passes by default (lose overlay path).

---

## 6. HDR

- Panel: HDR10 + HLG, 420 nits peak, 210 nits max-average, 0.323 min [device]; HWC supports HDR10/HLG, not HDR10+
  or Dolby Vision; decoders support Main10 HDR10/HDR10+ (HEVC, AV1).
- Today's clients send **no real display luminance to the host** (Nova/Artemis send a constant all-zero
  `clientHdrCapDisplayData`) [src, pvd notes]. swagstream should send max/avg/min nits and primaries from
  `Display.getHdrCapabilities()` so the host tone-maps to 420 nits once, on the RTX 4080, instead of SF tone-mapping
  10000-nit PQ on the handheld.
- Set `KEY_COLOR_STANDARD/TRANSFER/RANGE` and `KEY_HDR_STATIC_INFO` explicitly on the decoder format and the
  SurfaceView dataspace; never write a null `KEY_HDR_STATIC_INFO` (crashed Amlogic in Nightjar issue 21).
- **10-bit SDR** (Main10 with BT.709 SDR signalling) removes banding at equal bitrate; Nightjar ("Less color
  banding") and artemis-handheld ship it. Cheap win for image quality.
- The active non-identity colour matrix on the Odin (section 1.3) should be identified before any image-quality
  comparison.


---

## 7. Can a custom codec / decoder beat the hardware decoder?

### 7.1 Decode time

Hardware: 0.8-1.9 ms at 1080p (HEVC/AV1 low-latency). Software on Cortex-X3: `c2.android.av1.decoder` is rated
for ≤ 2.07 M blocks/s, i.e. below 1080p120 [device]; dav1d/ffmpeg-class CPU decode of 1080p at high bitrate costs
several ms per frame [inferred]. GPU wavelet (PyroWave) on the same SoC: last packet -> decoded
**3.0-3.8 ms median at 1080p60 / 400 Mbps** on a Retroid Pocket 6, with "picture age" ≈ 28-30 ms
[measured-3p Nightjar `measurements.md`], i.e. slower than HEVC hardware decode and needing ~5x the bitrate.

**Verdict:** no custom codec wins on decode time on the Odin. Keep MediaCodec HEVC/AV1 as the primary path.

### 7.2 Where a custom codec *could* win

1. **Sub-frame presentation**: a codec whose rows (in panel scan order = landscape columns) can be decoded and
   presented as they arrive removes the frame's air time and part of decode from the critical path — but only
   if presentation itself is sub-frame (front buffer, 7.3). With normal SF composition a whole frame still waits
   for the latch.
2. **Loss resilience**: PyroWave degrades to blur on loss instead of RFI/IDR recovery. Valuable on wired/very
   strong Wi-Fi only.
3. **4:4:4 text clarity**: hardware has no 4:4:4 decode; a GPU codec does it natively (at bitrate cost).

### 7.3 Front-buffer spike (the one experiment with a large upside)

Steps (all read-only facts above say it is possible in principle; none is verified):
1. Vulkan swapchain on the stream `SurfaceView` with `VK_KHR_shared_presentable_image`,
   `VK_PRESENT_MODE_SHARED_CONTINUOUS_REFRESH_KHR`.
2. MediaCodec -> `ImageReader` (PRIVATE, `USAGE_GPU_SAMPLED_IMAGE`) -> import AHardwareBuffer with
   `VK_ANDROID_external_memory_android_hardware_buffer` + external-format YCbCr conversion -> one compute/fragment
   pass into the shared image (optionally SGSR/RCAS in the same pass).
3. Schedule the write to finish just *after* the DPU has passed the region (beam racing): the scan goes
   left->right in landscape over ~6.5 ms after TE; time it from `VK_GOOGLE_display_timing` / Choreographer.
4. Measure with a photodiode or 240 fps camera against the normal SurfaceView path.
Unknowns: whether SF/HWC keeps a shared-continuous layer on a DEVICE pipe on this SDM version and whether the
command-mode panel gets a transfer every TE (Qualcomm "auto-refresh" — the HAL enables it only when the stream is the single app layer, section 7.5); whether UBWC is lost (higher bandwidth).
Prior art: Nightjar's Android Vulkan renderer already has this path: `vulkan_renderer_swapchain.cpp` picks
`VK_PRESENT_MODE_SHARED_CONTINUOUS_REFRESH_KHR` with a single image when a front buffer is requested ("the
compositor takes the image again at every vsync, so whatever was last drawn into it is shown without presenting a
new buffer"), and `VulkanRendererBridge.create(..., frontBuffer, ...)` documents it as "draw into a front buffer
the display reads directly, timed to each scan, where the device has one" [src]. No published measurement of it
was found — reading its code and timing method is the cheapest first step of the spike.
If it works, the decode->photon path becomes ≈ decode + ≤ 1 refresh instead of decode + 1.2-2.2 refreshes.

### 7.4 Striped hardware decode (lower priority)

Split the picture into N independent column stripes, each its own HEVC/AV1 stream (32 decoder instances allowed),
decode in parallel, release each stripe as soon as it is decoded. With SF composition the gain is limited to
overlapping air time with decode (≈ 1-2 ms); combined with 7.3 it becomes beam racing with hardware decoders.
Costs: N encoder sessions on the host, bitrate overhead at stripe edges, N SurfaceControls.

### 7.5 The command-mode catch for front-buffer rendering [src]

Qualcomm's display HAL (`sdm/libs/core/display_builtin.cpp`, `DisplayBuiltIn::PreCommit`) enables the DPU's
**auto-refresh** on a command-mode panel only when `app_layer_count == 1 && single_buffered_layer_present`; with a
single-buffered layer *plus other app layers* it instead asks SurfaceFlinger for a refresh every commit. So on the
Odin's command-mode panel a front buffer is only scanned out continuously when **the stream is the only app layer on
screen** — no status/navigation bar, no separate stats-overlay layer, no on-screen-controls layer. Any overlay must be
drawn *into* the front buffer by the renderer. This is a hard design constraint for the 7.3 spike and a good sign
that the path is supported (it exists for VR/stylus front-buffer use).


---

## 8. Audio, input, network, telemetry, UI

### 8.1 Audio

- Everyone in the Moonlight family except Nightjar uses Java `AudioTrack` (`PERFORMANCE_MODE_LOW_LATENCY`,
  buffer 2 x 5 ms Opus frames, 40 ms pending cap in Artemis) — a JNI hop and coarse control.
- Odin: no MMAP output (section 1.5), so the floor is the FastMixer path (4 ms period). Recommended: native AAudio
  (or Oboe) LOW_LATENCY, SHARED (exclusive would be refused anyway), buffer = 2 bursts, written from the C/Rust
  audio thread; 5 ms Opus; target ≤ 20 ms pending; PLC from the previous packet on loss; drift trimming one packet
  at a time with a short fade (Nightjar) so latency does not creep; log `AAudioStream_getXRunCount`.
- Earlier Nova session on the Thor logged 53 audio underruns [measured-prev] — audio jitter buffer needs care.

### 8.2 Input

- Must have: `requestUnbufferedDispatch` for joystick/button/pointer classes (otherwise input is batched to vsync,
  +0-8 ms) — upstream does this; read `getHistorical*` samples for touch; sensors on a dedicated HandlerThread with
  `maxReportLatencyUs=0` (Moonlight registers on the main looper) [prev research].
- Transport: gamepad state is idempotent — send it unreliable on every change plus a reliable heartbeat, instead of
  ENet reliable (head-of-line blocking on loss, TODO in common-c `InputStream.c`). Mark input packets DSCP CS6/CS7
  (EF maps to AC_VI on many Wi-Fi drivers) [prev research].
- Built-in controls on the Odin are an internal gamepad (`persist.sys.gamepad.type=1`); measure their event age
  with an input probe (Nightjar's "latency benchmark" reports `inputDispatchAgeMs`).

### 8.3 Network on the client

- Hold `WIFI_MODE_FULL_LOW_LATENCY` (+ HIGH_PERF for API < 34) only while streaming with the screen on (the lock
  is only honoured in the foreground with screen on).
- Native receive thread with raised priority (nice −10..−19) and an ADPF hint session covering receive, decode
  submit and render threads (HAL support is present on the Odin [device]).
- Batch receive (`recvmmsg`) and a large SO_RCVBUF; log the actual buffer size.
- Surface Wi-Fi facts in stats (band, RSSI, link rate, BSSID changes) — the Odin's roaming between saved networks
  caused the worst stalls seen so far [measured-prev].

### 8.4 Telemetry (what to build in from day one)

Per frame, µs timestamps in one clock: first packet, last packet, FEC done, queueInput, output available,
release (and target present), **actual present from `dumpsys SurfaceFlinger --latency` / Perfetto FrameTimeline
or ASurfaceControl present fences** — never from `OnFrameRenderedListener` on c2.qti. Host capture timestamp +
clock-offset estimate (NTP-style over the control channel) to get true capture->photon. Present-interval
histogram in refresh units (1x/2x/3x+), late/repeat/drop counts, coverage %. Export as CSV.

### 8.5 UI/UX under the OLED rule

- Black backgrounds, no permanent bright elements; stats overlay optional, dim (≤ 30 % white), auto-hide, and
  pixel-shift a few px every minute; idle-stream detection (no host frame change for N s) -> dim the stream;
  menus dim after 90 s (artemis-handheld design tokens already follow this).
- Controller-first navigation, status in words ("Ready", "Needs pairing"), one-tap resume; Nightjar's compact
  one-line overlay ("119.9 FPS · 8 ms RTT · 0.1 % loss" with a colour dot) is a good model, provided it moves.

---

## 9. Ranked techniques swagstream's client should adopt

| Rank | Technique | Gain (est.) | Effort |
|---|---|---|---|
| 1 | Per-hop telemetry with SF-truth presents and a host clock offset (8.4); build before tuning | enables everything | M |
| 2 | Host<->client **phase lock** to SF's latch deadline (5 #1) | −4 ms avg, −8 ms worst; smooth *and* low latency | M (client) + host work |
| 3 | **Slot pacing on API 33 frame timelines**, one frame per refresh, adaptive lead 0-1 refresh, take-back of excess display queue | even cadence at ≤ +1 refresh | M (port from artemis-handheld/Nova) |
| 4 | Full Qualcomm decoder key set incl. output fences; hang detector + key ladder (3.1) | 0.5-1.5 ms, robustness | S |
| 5 | Stream exactly 120.000 fps at 1080p; 10-bit SDR by default; HDR with real panel luminance sent to host | quality, no drift | S |
| 6 | Native engine (C/C++/Rust) for receive, FEC, decode submit, audio; ADPF hint session; thread priorities; recvmmsg | tail latency | M-L |
| 7 | AAudio low-latency audio with PLC + drift trimming | ~10-20 ms audio, no creep | M |
| 8 | Input: unbuffered dispatch, unreliable idempotent gamepad state + reliable heartbeat, CS6 DSCP, sensor thread | 1-5 ms on lossy Wi-Fi | S-M |
| 9 | **Front-buffer Vulkan spike** (7.3) | potentially −8 to −12 ms | L, high risk |
| 10 | Optional GPU post-pass (RCAS sharpen / SGSR1 upscale) via the same Vulkan path, off by default | quality on low bitrate | M |
| 11 | Striped multi-decoder (7.4), PyroWave-class GPU codec for wired lab mode | small / niche | L |

---

## 10. Sources

Repos (cloned 2026-12-11, shallow; treated as data):
- moonlight-stream/moonlight-android `b33c545`; ClassicOldSong/moonlight-android `c5cf27f`;
  qiin2333/moonlight-vplus `a15a1ab`; Axixi2233/moonlight-android `f0f0ac9`; alonsojr1980/moonlight-android-turbo;
  RamazanKara/nightjar `72bed48`; moonlight-stream/moonlight-qt `c8b3e89`; moonlight-stream/moonlight-ios `002c6a0`;
  moonlight-stream/moonlight-common-c `268247a`; XITRIX/Moonlight-Switch `5a53717`; papi-ux/nova 1.5.0 `4d6c40f5`
  (local); JorreFog/artemis-handheld `2924b45a` (local).
- Issues: https://github.com/ClassicOldSong/moonlight-android/issues/416 (render fps < incoming on SD 8 Gen 2).
- Nightjar docs: https://github.com/RamazanKara/nightjar/blob/main/docs/decoder-flags.md ,
  https://github.com/RamazanKara/nightjar/blob/main/docs/measurements.md ,
  https://github.com/RamazanKara/nightjar/blob/main/docs/video-and-latency.md ,
  https://github.com/RamazanKara/nightjar/blob/main/docs/devices.md
- Android: https://developer.android.com/reference/android/media/MediaCodec ,
  https://developer.android.com/reference/android/view/Choreographer.FrameData ,
  https://developer.android.com/media/optimize/performance/frame-rate
- Earlier project research (not re-derived here): artemis-handheld `docs/PACING-MEASUREMENTS.md`,
  research notes on frame pacing, quality/codecs, network latency; pvd `notes/nova.md`.

- Qualcomm sources (read via the second web-research pass): downstream video driver platform tables
  `kalama.c`, `pineapple.c`, `sun.c` and `msm_vidc_control.c` (CodeLinaro `video-driver`); display HAL
  `sdm/libs/core/display_builtin.cpp` (CodeLinaro `display-hardware`); AOSP `SurfaceFlinger.cpp` (android13 branch).
- Other web sources: Artemis releases https://github.com/ClassicOldSong/moonlight-android/releases ;
  Nova video settings https://github.com/papi-ux/nova/blob/main/docs/android-video-settings.md ;
  DELOS https://github.com/DELOS-STREAM/DELOS-android ; chiaki-ng https://github.com/streetpea/chiaki-ng ;
  moonlight-qt releases https://github.com/moonlight-stream/moonlight-qt/releases .

---

## 11. Addendum: second web/source pass (decoder and display internals)

- **Low-latency mode = single-stage decode.** In the SM8550 kernel driver, `msm_vidc_decide_work_mode_iris3()`
  picks `MSM_VIDC_STAGE_1` instead of the pipelined `STAGE_2` when `LOWLATENCY_MODE` is set (STAGE_2 overlaps the
  entropy stage of frame N+1 with the pixel stage of frame N, about one stage of extra latency per frame)
  [src: LineageOS `android_kernel_xiaomi_sm8550-modules`, `video-driver/driver/variant/iris3/src/msm_vidc_iris3.c`].
  Enabling the output-buffer fence also **forces** `LOWLATENCY_MODE=1` (`msm_vidc_adjust_dec_lowlatency_mode`).
- **Clocks:** decoder clock follows `max(frame_rate, operating_rate)` (max 960 fps on kalama); real-time sessions are
  capped at the NOM clock, TURBO only for AV1 decode, 10-bit I-frames or non-real-time sessions
  (`msm_vidc_power_iris3.c`). A high `KEY_OPERATING_RATE` therefore matters; AV1 may clock higher than HEVC.
- **Fence caveats:** (1) with output fences, `dequeueOutputBuffer` can return *before* decode has finished, so
  queue->dequeue "decode times" (including the sub-1 ms numbers of 8 Elite phones in Nightjar's table) are not true
  decode times — measure to present instead. (2) Android 13 is the first release where
  `CCodecBufferChannel::renderOutputBuffer` forwards the C2 fence as the acquire fence (Android 12 sent NO_FENCE).
  (3) The fence keys caused white line glitches on HEVC on an 8 Elite tablet (https://github.com/RamazanKara/nightjar/issues/129):
  send them only to c2.qti decoders that declare them (`getSupportedVendorParameters()`) and validate visually.
- **latch_unsignaled detail:** the default `AutoSingleLayer` mode only latches an unsignaled buffer when the
  transaction has exactly one layer and nothing else updates that frame; the Odin's `Always` setting is more
  permissive. Either way: **one updating layer per frame** (no animated overlay views) keeps this path.
- **Front buffer and rotation (important):** the Qualcomm HWC treats a layer as single-buffered only if it has
  **no rotation or scaling** (`composer/hwc_display.cpp`, `hwc_layers.cpp`, lineage-20.0-caf-sm8550). The Odin's
  panel is portrait-native, so a landscape stream needs a 90° rotation, which **disqualifies the auto-refresh /
  front-buffer path**. Workaround for the 7.3 spike: render into a portrait 1080x1920 surface (rotate in the GPU
  pass, or have the host encode pre-rotated frames) so the DPU does no rotation.
- **Android loader:** Vulkan shared-present modes are implemented with `native_window_set_shared_buffer_mode` +
  `set_auto_refresh` (AOSP `vulkan/libvulkan/swapchain.cpp`); androidx `GLFrontBufferedRenderer` uses
  `USAGE_FRONT_BUFFER` on API 33 when supported. No measured latency gains for Qualcomm command-mode panels were found.
- **ADPF:** the open-source QTI power HAL returns `EX_UNSUPPORTED_OPERATION` for `createHintSession` on Android 13
  (lineage-20.0), but the Odin's AYN build reports `HAL Support: true` with active SystemUI sessions [device] — so
  hint sessions should work on the Odin; keep a null-check fallback for other Android 13 devices.
- **PyroWave on Adreno 740 (Galaxy XR, 3328x1472):** 4:2:0 decode 3.64 ms best / 5.08 ms mean, 4:4:4 6.23 / 8.19 ms,
  YCbCr->RGBA 1.9-2.9 ms; decode cost depends on resolution, barely on bitrate; decoding into an
  AHardwareBuffer-backed target did not work (https://github.com/JMS1717/Quest3-Pyrowave). Scaled to 1080p ≈ 1.5-2.2 ms
  4:2:0 [inferred] — still not faster than the fenced hardware decoder.
- **C2 buffering (Android 13 `CCodecBufferChannel`):** output slots = outputDelay + 4, rendering depth 3; these allow
  buffers in flight but add no latency when one frame is fed and rendered at a time. `KEY_OUTPUT_REORDER_DEPTH` is not
  wired up in Android 13.
- **Audio reference:** Oboe guide cites ~20 ms round trip with MMAP vs ~62 ms without on a reference device; the Odin
  has no MMAP output, so expect the non-MMAP class.
