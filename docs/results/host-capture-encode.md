# host-capture-encode results

Host: RTX 4080 SUPER (2 NVENC engines), driver 620.85.02 (NVENC API 13.1), KWin 6.8.3, kernel 7.3,
`nvidia_drm.vblank=N` (as of these runs). Dummy plug HDMI-A-1 at 1920x1080@120.000 SDR.
Tool: `swag-capbench` (host/encode/swag_capbench.cpp). Every number below is from a run quoted here, not an estimate.
Stage clocks are CLOCK_MONOTONIC on the pipeline thread:

- **detect**: the fb-id poll that saw a new KWin commit (KMS) / the test pattern frame finished rendering (pattern).
- **acquire**: dma-buf fds in hand (helper IPC: GETPLANE + GETFB2 + PRIME export + GEM close).
- **CSC done**: RGB -> P010/NV12 compute pass finished (CPU saw the fence).
- **encoded**: `nvEncLockBitstream` returned the whole frame (or the first slice, subframe mode).

## 1. Capture privilege (what this machine needs)

| Step | Unprivileged? | Measured |
|---|---|---|
| `DRM_IOCTL_MODE_GETPLANE` (fb id poll) on card1 | yes | 0.72-0.90 us/call |
| `DRM_IOCTL_MODE_GETFB2` metadata | yes | handles = 0 |
| `GETFB2` GEM handles -> dma-buf | **no**: DRM master (KWin) or CAP_SYS_ADMIN | `can_get_handles=0` as a user, `=1` via the helper |

- Polaris' `/usr/libexec/polaris/polaris-kms` is the entire 38 MB Polaris server with `cap_sys_admin=ep`, run by
  group `polaris-kms`. Not reusable as a helper.
- Ours: `swag-kms-helper` (host/capture/swag_kms_helper.c, 50 KB, libc only), installed via the owner's
  `swagstream-root install-kms-helper` at `/usr/local/libexec/swagstream/swag-kms-helper` (cap_sys_admin+ep, 0750).
  It exports only the fb on the named connector's primary plane, over a SOCK_SEQPACKET on fd 3, no master,
  no modeset, `PR_SET_NO_NEW_PRIVS`. The capture library spawns it (or does GETFB2 in-process if the process
  itself already has the capability).
- **fb ids get reused**: the same fb id 808 was AR24 on the idle desktop and AB30 under fullscreen mpv. The import
  cache therefore keys on (fb id, dma-buf inode, format, modifier, size), with the helper exporting every frame
  (cheap: see acquire below).

## 2. Capture trigger: fb-id polling at 4 kHz (01 §5.3 option A)

`swag-kmsprobe HDMI-A-1 5 4000` with mpv playing a 120 fps clip fullscreen on the plug:

```
polls=20000 avg_getplane_us=0.90 changes=600
change interval ms: min=8.205 p50=8.255 p90=8.500 p99=8.501 max=8.503
```

Every KWin commit is seen (600 in 5 s = 120/s), quantised to the 0.25 ms poll period (mean trigger delay
after the commit ~0.125 ms by construction; with vblank=N there is no kernel timestamp to measure it against yet).
With nothing moving on the plug there are no commits and no frames (the pipeline idles, 100 ms timeouts).

### Q1: is the frame complete when the fb id changes?

Test: a 120 fps clip with the source frame number as 32 binary cells in the top AND bottom rows
(ffmpeg `geq`, counter120.mkv), fullscreen on the plug via mpv (`--video-sync=display-resample`), captured by
`swag-capbench --source kms`, decoded and read back by `host/encode/tools/counter_check.py`:

```
frames 963 in 8.02 s (120.0 fps), keyframes 1, dropped 0, recoveries 0
implicit-fence waits 0, dma-buf imports 2 (cache hits 961)
frames=963 torn(top!=bottom)=0 step histogram={-1199: 1, 1: 961}     (-1199 = the clip looping)
```

- **0 torn frames, 0 duplicates, 0 skips in 963 captured frames**: capturing at the moment the fb id changes
  gives the complete, newest frame.
- `DMA_BUF_IOCTL_EXPORT_SYNC_FILE` (read) returned an already-signalled fence every time (0 waits). The code
  still imports a pending fence as a Vulkan wait semaphore if one ever shows up.
- Composited (mpv moved into a 1280x720 window over the desktop by a KWin script): 721 frames, **0 torn**,
  one +2 step that our credit limiter caused (fixed: limiter now only acts when the plug is faster than the stream).
- **Plug at 240 Hz** (kscreen-doctor mode 1920x1080@240, restored to 120 afterwards):
  - 120 fps clip: commits jitter 4.2-12.5 ms; with the fixed limiter 722 frames, 119.9 fps, 0 drops, 0 torn, all +1.
  - 240 fps clip: 480 commits/s, limiter passes 120.2 fps, histogram {+2: 600}, 0 torn, total 0.81 ms p50.

## 3. Per-stage times

### 3.1 Real KMS capture of the plug (mpv 120 fps clip on the plug), HEVC Main10 P1, split=2, 4 slices, 80 Mbit/s

```
frames 963 in 8.02 s (120.0 fps)
  detect -> fds (acquire)    mean 0.022  p50 0.021  p90 0.025  p99 0.033  max 0.463 ms
  fds -> CSC done            mean 0.200  p50 0.195  p90 0.261  p99 0.454  max 2.606 ms
  encode (call -> locked)    mean 0.856  p50 0.898  p90 1.060  p99 1.543  max 2.342 ms
  detect -> encoded (total)  mean 1.077  p50 1.115  p90 1.321  p99 2.127  max 4.156 ms
```

- Commit seen -> whole HEVC frame in memory: **1.1 ms p50, 2.1 ms p99**, plus the ~0.125 ms poll quantum.
  (Polaris on this plug: 2.3-2.9 ms "host processing" [prior], which starts *after* its timer capture.)
- The CSC compute pass itself is **0.020 ms GPU time** (timestamp queries); the 0.13-0.2 ms wall is submit +
  CPU fence wakeup with mpv/KWin on the GPU. Removing the CPU wait (Vulkan timeline semaphore -> CUDA stream ->
  `nvEncSetIOCudaStreams`) is the next small win.
- One dma-buf import per buffer, then cache hits only (2 imports / 961 hits).

### 3.2 Synthetic dma-buf test pattern (same import/CSC/encode path, block-linear modifier 0x0300000000606014-style)

`swag-capbench --seconds 3` (no noise): CSC 0.047 ms p50 wall / 0.011 ms GPU, encode 0.634 p50 / 0.688 p99 ms,
total 0.682 p50 / 0.750 p99 ms, 120.3 fps.

### 3.3 Encoder matrix (pattern + 0.3 noise = hard content, 2 s each, encode = call -> locked, ms)

| Size | Codec | Preset | split=2 (two engines) p50 / p99 | split off p50 / p99 |
|---|---|---|---|---|
| 1080p | HEVC Main10 | P1 | **0.723 / 0.745** | 1.258 / 1.289 |
| 1080p | HEVC Main10 | P4 | 1.710 / 1.723 | 3.128 / 3.151 |
| 1080p | AV1 10-bit | P1 | 0.771 / 0.850 | 1.322 / 1.410 |
| 1080p | AV1 10-bit | P4 | 0.943 / 0.961 | 1.632 / 1.658 |
| 1440p | HEVC Main10 | P1 | 1.518 / 1.546 | 1.870 / 1.897 |
| 1440p | AV1 10-bit | P1 | **1.112 / 1.133** | 1.953 / 1.995 |
| 1440p | AV1 10-bit | P4 | 1.621 / 1.682 | 2.904 / 2.979 |
| 4K | HEVC Main10 | P1 | 2.102 / 2.149 | 3.911 / 3.953 |
| 4K | AV1 10-bit | P1 | 2.164 / 2.230 | 4.042 / 4.090 |
| 4K | AV1 10-bit | P4 | 3.596 / 3.788 | 6.322 / 6.511 |

(80 Mbit/s at 1080p/1440p, 150 Mbit/s at 4K; HEVC P4 4K split-off = 11.5 ms, over the 8.33 ms budget.)
Forced 2-way split saves 40-45 % everywhere. AV1 P4 + split at 1080p (0.94 ms) is a cheap quality step up.

### 3.4 Sub-frame readback (`enableSubFrameWrite`) works on Linux

`NV_ENC_CAPS_SUPPORT_SUBFRAME_READBACK = 1`; polling `nvEncLockBitstream(doNotWait=1)` returns slices as they
finish. It is incompatible with split encode, so it trades total encode time for an early first slice
(HEVC Main10 P1 1080p, pattern + 0.3 noise):

| Mode | first slice available | whole frame |
|---|---|---|
| split=2, 4 slices (default) | (whole frame only) | 0.723 p50 |
| subframe, 4 slices | 0.383 p50 | 1.248 p50 |
| subframe, 8 slices | **0.251 p50** | 1.285 p50 |
| no split, 1 slice | - | 1.246 p50 |

All streams decode clean (ffmpeg, no errors). Whether it wins end-to-end depends on wire time: if sending a
frame takes longer than ~0.55 ms (75 kB at < ~1 Gbit/s, i.e. Wi-Fi), streaming slices during the encode
finishes the last packet earlier than split-then-send. Default stays split; `subframe_readback=true` is the
experiment switch for host-session-net.

## 4. Reference selection without IDR (03 §4.3, §9 risk 1): verified on Linux

Method (`swag-capbench --loss FIRST:COUNT[:EVERY] --out full --lossy-out lossy` + `tools/loss_check.py`):
frames in the loss pattern are written to the full stream but not to the lossy one; the emulated client acks
every received frame and reports the loss one frame after the burst (the realistic case: frames after the lost
one were already encoded against it). Pass = the lossy stream decodes with zero decoder errors **and** every
received frame is bit-identical (framemd5) to the same frame decoded from the full stream, which is only true
if no received frame ever predicted from a lost one.

| Policy | Codec | 100:3 | 100:5 | 100:6 | 50:2 every 20 | 50:1 every 7 | 30:1 every 5 |
|---|---|---|---|---|---|---|---|
| Optimistic (`nvEncInvalidateRefFrames`) | HEVC | PASS, 0 extra IDR | PASS, 0 IDR | PASS via IDR (window) | PASS, 13 recoveries, 0 IDR | PASS, 36, 0 IDR | - |
| Optimistic | AV1 | PASS, 0 IDR | PASS, encoder chose 1 key frame | PASS via IDR | PASS, 13, 0 IDR | PASS, 36, 0 IDR | - |
| AckedOnly (LTR slots + ack, + invalidate lost) | HEVC | PASS, 0 IDR | (100:4: 1 IDR) | - | PASS, 13, 0 IDR | - | PASS, 55, 0 IDR |
| AckedOnly | AV1 | PASS, 0 IDR | (100:4: 1 IDR) | - | PASS, 13, 0 IDR | - | PASS, 55, 0 IDR |

- RFI on Linux (sync mode, CUDA) works as documented; the recovery frame predicts from the last good frame
  (frame 103 -> ref 99 in the 100:3 run), cost ~ a normal P frame, no IDR.
- Window: with `maxNumRefFramesInDPB = 6`, a burst of up to 5 lost frames (reported one frame later) recovers
  without IDR; 6+ falls back to IDR. Raise the DPB if Wi-Fi bursts are longer (cost: memory only).
- **Trap found**: LTR-marking every frame WITHOUT invalidating the lost ones leaves them in the HEVC RPS;
  ffmpeg then fails with "Could not find ref with POC 99 / Error constructing the frame RPS" and stops decoding.
  Fix (in the code): always `nvEncInvalidateRefFrames` the lost range, also in LTR mode.
- AckedOnly with 4 LTR slots: recovers while the newest acked frame is <= 4 frames old.

## 5. Q7: latency under a GPU-bound load (no privileges)

`swag-gpuburn SECONDS ITERS` (host/gpu/swag_gpuburn.cpp) keeps the graphics queue busy with back-to-back
compute submissions of a fixed length, like a GPU-bound game. Pattern + 0.3 noise, HEVC P1 split=2, 1080p120;
our CSC runs on the async-compute family at default priority (HIGH/REALTIME refused without CAP_SYS_NICE):

| Load | fds -> CSC done p50 / p99 | encode p50 / p99 | total p50 / p99 |
|---|---|---|---|
| idle GPU | 0.045 / 0.056 | 0.722 / 0.972 | 0.772 / 0.821 |
| 0.96 ms submissions | 1.044 / 1.052 | 1.664 / 1.875 | 2.709 / 2.923 |
| 2.70 ms submissions | 1.320 / 1.356 | 1.932 / 2.002 | 2.432 / 3.305 |
| 10.3 ms submissions | 1.656 / 2.193 | 2.272 / 2.694 | 3.916 / 4.606 |

- The CSC pass is still 0.011 ms of GPU time; the ~1-1.7 ms is waiting for a GPU timeslice (~1 ms granularity).
- NVENC itself is a separate engine, yet encode also grows by ~1.5 ms under load, with split on or off and for
  AV1 too: the driver does part of the CUDA-input work on the graphics engine. A greatest-priority CUDA stream via
  `nvEncSetIOCudaStreams` (priority -5) changed nothing (2.272 vs 2.273 ms p50).
- Next lever: Vulkan global priority HIGH/REALTIME (needs CAP_SYS_NICE on the host binary) -> owner request.
  Every existing host has this cost too (all do GL/Vulkan CSC + CUDA NVENC at default priority).

### 5.1 A/B with CAP_SYS_NICE (Vulkan global priority), 2026-12-11

Setup:
- `swag-capbench` was installed with `swagstream-root install-nice-binary` (cap_sys_nice=ep). Vulkan then grants REALTIME and HIGH.
- Load: `swag-gpuburn` on the graphics queue. Pattern with 0.3 noise, HEVC P1, split 2, 3 s per run.
- Values are p50/p99 in ms, two runs each. Knobs: `SWAG_VK_QUEUE=async|graphics`, `SWAG_VK_PRIORITY=default|high|realtime`.

| load | queue / priority | fds->CSC done | encode | total |
|---|---|---|---|---|
| idle | async / default (today) | 0.048/0.246, 0.048/0.163 | 0.719/0.767 | 0.769/1.012, 0.768/0.919 |
| idle | async / realtime | 0.207/0.244, 0.186/0.246 | 0.724/0.776 | 0.932/1.058, 0.912/0.985 |
| idle | graphics / realtime | 0.210/0.265, 0.204/0.330 | 0.730/0.792 | 0.941/1.079, 0.936/1.237 |
| 2.7 ms submits | async / default | 1.320/1.336, 1.320/1.572 | 1.918/1.983 | 2.425/3.306, 2.425/3.297 |
| 2.7 ms submits | async / realtime | 1.067/1.685, 1.546/1.663 | 1.932/2.247 | 2.761/3.870, 2.877/3.602 |
| 2.7 ms submits | graphics / high | 0.503/1.342, 1.323/1.345 | 1.922/2.090 | 2.326/3.321, 2.383/3.383 |
| 2.7 ms submits | graphics / realtime | 0.396/0.449, 0.399/0.441 | 1.930/1.980 | 2.299/2.395, 1.995/2.402 |
| 10.3 ms submits | async / default | 1.660/1.937, 1.660/1.978 | 2.275/2.599 | 3.927/4.305, 3.929/4.347 |
| 10.3 ms submits | async / realtime | 2.275/2.369, 0.696/2.443 | 2.273/2.527 | 3.913/4.884, 2.973/4.916 |
| 10.3 ms submits | graphics / high | 1.664/1.683, 1.664/1.688 | 2.277/2.384 | 3.922/4.049, 3.930/4.203 |
| 10.3 ms submits | graphics / realtime | 0.698/0.797, 0.697/1.221 | 2.289/2.430 | 2.984/3.113, 2.965/3.492 |

Real KMS capture (mpv counter clip, 10.3 ms burn), total p50/p99:
- graphics / realtime: 3.065/3.873, with 0 torn frames.
- async / default: 3.413/5.345.

What the numbers show:
- **Only REALTIME on the graphics family helps.** The CSC wait drops by about 1 ms (1.66 to 0.70) and total p99 improves by about 1 ms.
- **HIGH does nothing, and REALTIME on async compute is worse.**
- **Idle cost:** REALTIME adds a constant 0.16 ms to the CSC at idle.
- **NVENC is not affected.** Its encode time still grows by about 1.5 ms under load whatever the Vulkan priority or CUDA stream priority.

**Incident.** At 19:35:09, a few seconds after a REALTIME graphics-family capture started next to mpv, the GPU logged Xid 51 (BAD_TSG on runlist 0) and then Xid 154 (reset required). Other agents' GPU clients were also running at the time.
- Since then, no process can create a GPU context until reboot.
- Cause not proven, but this was the likely trigger.
- REALTIME/HIGH are therefore **opt-in only**. The default is no global priority on async compute.
- I am not recommending swagstreamd use it until a repeat test after the reboot shows it is stable.
- If it does prove stable, the plan is a nice'd encode worker (or swagstreamd itself installed via install-nice-binary), gated by a flag.

### 5.2 Isolated retest of REALTIME after the reboot (19:51)

Setup:
- The only GPU users were KWin, the desktop apps and the test's own clients.
- Each step was checked with `journalctl -k -b | grep Xid` and `vulkaninfo`.
- Binary: `/usr/local/libexec/swagstream/swag-capbench` with `SWAG_VK_QUEUE=graphics SWAG_VK_PRIORITY=realtime`.

| step | result | Xid |
|---|---|---|
| pattern, idle, 2 s | total p50 0.907 / p99 1.069 ms | 0 |
| pattern + gpuburn 2.7 ms, 2.5 s | CSC 0.405/0.524, total 2.281/2.878 ms (default queue: 1.32 / 2.43/3.30) | 0 |
| pattern + gpuburn 10.3 ms, 2.5 s | CSC 0.700/0.882, total 2.988/3.567 ms (default queue: 1.66 / 3.93/4.31) | 0 |
| KMS + mpv mailbox counter clip, 3 s | 120.0 fps, 0 torn, all +1, total 0.901/1.042 | 0 |
| KMS + mpv FIFO (software decode), 3 s | 29.6 fps (FIFO trap §6b), total 0.967/1.323 | 0 |

- **No wedge in isolation, and the gain repeats.** Under load, total p50 is about 1 ms lower and p99 about 0.4-0.7 ms lower.
- **Not re-run: the incident's other ingredient.** At the incident, KWin HDR was toggled (enable/disable, i.e. a modeset) while the REALTIME channel was capturing, with other agents' GPU clients running. I did not repeat that, because it risks another reboot.
- **Verdict:** REALTIME stays **opt-in** (`SWAG_VK_QUEUE=graphics SWAG_VK_PRIORITY=realtime`, with the binary installed via install-nice-binary). Recommended use is only for streaming sessions where HDR is not toggled mid-session, until a soak test passes.

## 6. HDR10 (M1): host side, tests 1/3/4/6/7 — details in docs/results/hdr.md

- Colour state is read per stream from the connector (unprivileged): `Colorspace`, `HDR_OUTPUT_METADATA`
  (eotf, primaries, max/min luminance, MaxCLL/FALL) and the plug EDID's HDR static metadata block (993.5 / 400 /
  0.0153 nits). KWin HDR on HDMI-A-1 scans out AB30 (10-bit) BT.2020 PQ. Re-checked every 60 captured frames;
  a change (KWin HDR on/off) re-creates the encoder with a new IDR, no restart.
- CSC: PQ input passes through (BT.2020nc matrix, limited range, P010); FP16 input is treated as scRGB and encoded
  to BT.2020 PQ (**untested: KWin never scanned out FP16 here**). Optional BT.2390 EETF (on max(R,G,B), ratio
  applied in linear light) from the content max to the client display peak/min (`VideoConfig::display`,
  `set_display()` mid-stream -> IDR).
- NVENC: VUI 9/16/9 (HEVC + AV1), mastering display + CLL as HEVC SEI on every IDR; for AV1 NVENC 13.1 did NOT
  emit the metadata OBUs (OBU dump), so we insert HDR_CLL + HDR_MDCV metadata OBUs after the sequence header.
- KWin under-reports: HDR_OUTPUT_METADATA said max 400 nits while scan-out pixels reached ~764-800 nits (EDID peak
  993). Content max therefore = max(metadata, EDID peak), and the stream's mastering max/MaxCLL are raised to it.

## 6b. vblank (nvidia_drm vblank=Y) and VRR on the plug — 2026-12-11 after the reboot

Tool: `swag-vblankprobe [CONNECTOR] [s] [poll_hz]` (host/capture/swag_vblankprobe.c). It is unprivileged and uses two
mechanisms side by side:
- CRTC sequence events (`DRM_IOCTL_CRTC_QUEUE_SEQUENCE` + read), and `DRM_IOCTL_WAIT_VBLANK` works too.
- GETPLANE fb-id polling at 4 kHz.

**Clock trap.** nvidia-drm 620's vblank timestamps (sequence events and WAIT_VBLANK) are in
**CLOCK_MONOTONIC_RAW**, not CLOCK_MONOTONIC.
- Three minutes after boot, MONOTONIC - RAW was 63.35 ms (NTP slew), so a MONOTONIC comparison shows a fake "62 ms latency".
- In RAW, the event is read 0.29-0.46 ms *before* its timestamp: the timestamp marks the end of vblank (start of scan-out), and the event fires at the start of vblank.

**Fixed 120 Hz** (VRR policy Never), mpv counter clip at 120 fps (mailbox, see the mpv note below), 5 s:
```
vblank events 601 in 5.00 s (120.00 Hz), sequence gaps 0
vblank interval                    min 8.333 p50 8.333 p99 8.333 max 8.333 ms
vblank ts -> event read (wake)     min -0.461 p50 -0.405 p99 -0.346 ms
fb changes 600 (120.00 /s); >1 change within one refresh: 4
fb change seen -> next vblank      min 0.011 p50 0.174 p90 0.262 p99 0.273 ms
```
- KWin commits inside the vblank, and our poll sees the new fb id 0.17 ms (p50) before scan-out of that frame starts.
- The vblank event arrives about 0.2 ms *earlier* than the commit, so it cannot tell us that a new frame exists. Page-flip events go only to the DRM master (KWin).

**Decision: the capture trigger stays fb-id polling.** It is the earliest signal we can get, and the frame is
complete at that point (§2 Q1). vblank can still be used for predictive polling: commits land in a ~0.3 ms window
around the vblank, so we could sleep until just before it and poll at 20 kHz there. That would cut the 0.25 ms
poll quantum and the CPU cost (not done yet).

**VRR** (VRR policy Automatic, new EDID), mpv fullscreen at 90 fps:
```
vblank events 361 in 4.00 s (90.00 Hz)
vblank interval                    min 9.459 p50 11.007 p90 11.933 p99 12.296 max 12.378 ms
fb changes 360 (90.00 /s)
fb change seen -> next vblank      min 8.488 p50 8.673 p99 8.813 ms
previous vblank -> fb change seen  min 0.845 p50 2.340 p99 3.630 ms
```
- **The plug does flip at variable rates.** The refresh follows the content exactly (90.00 Hz, intervals 9.5-12.4 ms).
- Under VRR, each commit starts scan-out immediately: the next vblank comes one 120 Hz active period later (8.67 ms).
- At idle with VRR, the refresh drops to the 30 Hz floor (intervals up to 33.3 ms).

What VRR means for capture:
- One fb change is one content frame, so the stream runs at the game's own rate. KMS capture of the 90 fps clip gave
  362 frames in 4.01 s (90.2 fps), 0 dropped, total p50 0.868 / p99 1.453 ms.
- The credit limiter stays off, because the mode refresh (120) is not above stream fps × 1.05.
- The client gets a variable frame rate. Its pacing must use frame timestamps, not assume 120 Hz.
- With a 120 fps clip under VRR: 465 frames, 0 torn, 7 duplicate frames. The duplicates are mpv mailbox
  re-presenting a frame, not capture errors.

**mpv/FIFO trap.** After the reboot, any FIFO-presenting client on the plug ran at about 30 fps:
- This held for mpv gpu-next and gpu, with or without VRR (fb changes every 33-42 ms). `estimated-display-fps` was unavailable.
- With `--vulkan-swap-mode=mailbox`/`immediate`, or GL swapinterval 0, the same clip runs at 120.
- I suspect the new vblank=1 / KWin FIFO pacing on the plug, but have not shown it. If games use FIFO (vsync on), they may be capped the same way on the plug, which matters for streaming.
- Worth checking with a real game; I have not tested this.

## 6c. Cursor/overlay planes (2026-12-11)

Planes on the plug's CRTC 201:
- primary 65;
- cursor 195 (type 2);
- overlay 202 (type 0).

KWin uses hardware cursor planes on this box: before the reboot, DP-2's cursor plane 549 was active. A hardware
cursor on the plug would therefore be missing from a primary-only capture.

**Capture side** (kms_common `swag_kms_extra_planes`, unprivileged):
- Each poll also reads the cursor/overlay planes that can sit on our CRTC (GETPLANE + OBJ_GETPROPERTIES for the active ones).
- A change in their fb, position or source rect triggers a capture even when the primary fb did not change, so a moving cursor alone produces frames.
- `acquire()` exports those plane fbs through the helper's new op `EXPORT_PLANE_FB`.

**Helper restriction:** `EXPORT_PLANE_FB` only exports an fb that is currently on a cursor/overlay plane of the plug's CRTC. Tested over the real socket protocol against the installed helper:

| request | status | fds |
|---|---|---|
| fb 805 from another screen | 5 NOT_OURS | 0 |
| the plug's own primary fb, asked for via PLANE_FB | 5 | 0 |
| fb 0 | 5 | 0 |
| EXPORT_PRIMARY | 0 | 1 |

The helper was reinstalled via swagstream-root (sha256 8d08d683…).

**Compositing in the CSC pass:**
- Up to 2 planes, premultiplied ARGB, nearest-texel source rect, blended in the encoded R'G'B' domain like a compositor would.
- In HDR (PQ) output the overlay is converted sRGB -> linear -> BT.2020 at 203 nits and blended in linear light.

**Synthetic test:** `swag-capbench --cursor` adds a 64x64 cursor that moves every frame: opaque white, 50% red and transparent regions. `tools/cursor_check.py` compares it with an identical run without the cursor:
```
frame  40 cursor at  480,420 white  exp  940.0  512.0  512.0 got  940.0  512.2  511.9 |e| 0.2
frame  40 cursor at  480,420 red50  exp  359.4  495.0  707.4 got  358.8  494.9  707.9 |e| 0.6
frame  40 cursor at  480,420 clear  exp  471.9  483.2  445.4 got  472.4  483.4  445.6 |e| 0.5
cursor compositing PASS (worst 1.8 codes, tolerance 6.0)   (frames 10, 40, 90)
```
- CSC GPU time with the cursor: 0.030 ms p50.
- KMS regression after the change: 481/481 frames, 0 torn, all +1, total p50 0.82 ms.

**Not yet tested:** a real KWin hardware cursor on the plug. That needs the pointer on the plug, i.e. moving the
owner's mouse or a streaming session with mouse injection. An NV12 video overlay plane is also not handled
(only RGB formats import). mpv `--vo=dmabuf-wayland` cannot run on NVIDIA here, so I could not produce one.

## 6d. vsync'd (FIFO) apps at ~30 fps — 2026-12-11 20:00–20:07

Tools: `swag-kmsprobe HDMI-A-1 2` (fb-change intervals on the plug primary plane, read-only), app fps counters, KWin scripts only to place my own test windows (pointer untouched). Clips: 120 fps counter clip, mpv `--no-config` (gpu-next, FIFO by default).

**(a) DP-2 (windowed only, no settings changed):**
- glxgears (GL, vsync) on DP-2: `1201 frames in 5.0 seconds = 240.160 FPS` (DP-2 is 240 Hz) -> not affected.
- vkcube (Vulkan FIFO) on DP-2: 960 frames in 4.14 s ≈ 232 fps incl. startup -> not affected.
- **Untested:** fullscreen on DP-1/DP-2. That is the case that breaks on the plug (below), and it would cover the owner's screen, so I did not run it.

**(b) Plug matrix. mpv FIFO, fb-change interval p50/p99:**

| VRR policy | HDR | fullscreen | windowed |
|---|---|---|---|
| Never | off | 33.25 / 41.75 ms (~30 fps) | (window did not land on the plug, no data) |
| Never | on | 33.26 / 41.84 ms (~30 fps) | 8.29 / 9.16 ms (120) |
| Automatic | off | 34.50 / 36.73 ms (~29 fps) | 8.29 / 9.61 ms (120) |
| Automatic | on | 34.27 / 34.76 ms (~29 fps) | 8.27 / 8.50 ms (120) |

- Windowed vkcube and glxgears on the plug: 120.05 fps and `604 frames in 5.0 seconds = 120.677 FPS`.
- vkcube forced fullscreen on the plug (KWin script): 25.8 fps.
- Fullscreen mpv with `--vulkan-swap-mode=mailbox`: 8.26 ms (120).
- `fifo-relaxed`: 34.5 ms.
- **Decisive check:** fullscreen FIFO mpv plus a small keep-above window on top, which forces KWin to composite instead of direct scanout: p50 8.268 ms p99 16.749 ms -> 120 fps again.
- **Conclusion:** the regression is **FIFO + fullscreen direct scanout** on the plug. It does not depend on VRR policy or HDR. Composited FIFO and fullscreen mailbox are fine.

**(c) vblank=1:**
- `journalctl --user -b | grep -i kwin`: 0 lines matching vblank/pageflip/timeout.
- The kernel log has only nvidia-drm "Infoframe changed" lines from the HDR toggles.
- So there are no flip timeouts. The ~33 ms looks like FIFO release waiting about 2 extra refresh cycles on the direct-scanout path, a pacing problem rather than a hang.
- (pre-reboot reasoning, superseded by the update below) **vblank=1 is the prime suspect but NOT proven.** It is the only driver change since the reboot, and VRR/HDR are ruled out. Proof needs vblank=0, which means a reboot and is the owner's call.
- Pre-reboot I have no fullscreen-FIFO measurement on the plug, so I cannot show "before" numbers.

**Not changed:**
- Plug restored to 1080p120, 6851,1372, VRR Automatic, HDR off.
- DP-1/DP-2 not touched.

**Workarounds, untested in games:**
- In-game vsync off or mailbox (via a frame limiter).
- Anything that stops direct scanout, e.g. an overlay window.

**Update after the reboot with vblank=N (2026-12-11 20:30–20:37): vblank=1 was NOT the cause.**
- `/sys/module/nvidia_drm/parameters/vblank` = N.
- Fullscreen FIFO mpv (Vulkan) on the plug still runs at ~30 fps: 116 changes / 4 s, p50 33.33 ms, p99 41.82 ms (VRR_ENABLED=0). A second run gave 116 / 4 s, p50 34.50 ms (VRR_ENABLED=1).
- vkcube fullscreen: 31.3 fps.
- **Same fullscreen, OpenGL** (`mpv --gpu-api=opengl`, FIFO / swap interval 1): 476 changes / 4 s, p50 8.28 ms = 120 fps.
- **Vulkan mailbox:** 480 / 4 s, p50 8.28 ms.
- So the bug is **NVIDIA Vulkan WSI FIFO + KWin direct scanout**. GL vsync is fine, and composited Vulkan FIFO is fine.
- The interval is ~33–35 ms whatever the refresh rate. In a run that overlapped other agents' plug tests: 60 Hz p50 34.25, 144 Hz p50 34.49, 240 Hz p50 16.73. So it is not a fixed number of vblanks, more like a timeout or fallback in the present path.
- **Versions:** nvidia 620.85.02 and kwin 6.8.3 were both installed on 2026-12-05. No packages changed after that.
- **"Regression" is unproven:** there is no earlier fullscreen-Vulkan-FIFO measurement on the plug. It may have been there since 12-05 (or earlier) and only became visible now.
- **What it means:** Proton/DXVK/vkd3d games are Vulkan FIFO when vsync is on. If DP-1/DP-2 behave the same, fullscreen vsync'd games there are hit too. That is still untested: it needs a fullscreen app on the owner's screen.
- **Ways out, untested in games:**
  - In-game vsync off and a frame limiter (MangoHud/DXVK `dxvk.maxFrameRate`).
  - Turn off direct scanout (KWin env `KWIN_DRM_NO_DIRECT_SCANOUT=1`; needs a KWin restart = owner).
  - Report to NVIDIA/KDE.

## 6e. VideoPipeline::shift_phase (phase alignment hook), 2026-12-11

- `bool shift_phase(int64_t ns)`:
  - Test pattern: adds to a pending shift. Each frame applies at most ±period/2 of it to the frame clock; the rest carries over, so no burst and no long gap. Returns true.
  - KMS: no-op, returns false.
- `VideoStats::phase_shift_ns` is the total applied. Test flag: `swag-capbench --phase-at FRAME:US`.
- Results (pattern, 120 fps, frame intervals in ms around the shift):
  - +3000 us: `8.317 8.342 11.347 8.320 8.329 ...`, applied +3.000 ms.
  - -3000 us: `8.318 8.340 5.335 8.323 ...`, applied -3.000 ms.
  - +20000 us: `8.339 8.324 12.501 12.503 12.501 12.543 11.639 8.335 ...` (5 frames at +period/2), applied +20.000 ms.
  - KMS source: `shift_phase(+1000 us) -> refused`.
- swagstreamd (main) builds against it. Its wrapper ignores the bool, so it counts KMS shifts as applied (host-session-net's file).

## 7. Not yet measured / next

- Predictive polling around the vblank; FIFO-on-plug 30 fps check with a real game.
- Q7 with HIGH/REALTIME queue priority (needs CAP_SYS_NICE, see §5).
- Real HW cursor on the plug (needs pointer there); YUV overlay planes; real game capture check.
- HDR: FP16 scan-out path (no FP16 case seen yet); HLG passes signalling only (no HLG tone map).
