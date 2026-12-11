# host-session-net results (2026-12-11)

Scope: `common/` (protocol, crypto, FEC, packetiser/reassembler, clock sync, SFT-CC, control channel, input,
ClientSession), `swagstreamd` (host/net, host/session, host/input, host/audio, host/main), `swag-recv` (PC test
client), `swag-netem` (user-space impairment proxy). Wire spec: docs/design/PROTOCOL.md.

All numbers below come from commands run on the host PC (Ryzen 7 7800X3D, RTX 4080 SUPER, CachyOS), localhost
unless stated. Nothing here was measured over Wi-Fi or on the Odin yet.

## Build and tests

```
cmake -S . -B build -G Ninja -DSWAG_BUILD_TESTS=ON && cmake --build build && ctest --test-dir build
  1/3 swagcommon_tests ... Passed   (29 unit tests incl. in-process loopback sim)
  2/3 hevc_sei ........... Passed
  3/3 e2e_loopback ....... Passed   (swagstreamd -> swag-netem 2 % bursty loss -> swag-recv, synthetic payload CRC-checked)
```
`common/` also builds for Android arm64 (NDK 28, android-33) with the swagcommon_tests binary. **Untested:** that
binary has not run on the Odin yet; the device was locked by other agents when I tried.

## common/ micro-benchmarks (swagcommon_tests, x86-64)

| What | Result |
|---|---|
| AES-256-GCM seal, 1440 B | 0.32 µs (≈ 35.7 Gbit/s on one core) |
| Packetise a 26 KB stripe (19 data + 2 parity) | 1.9 µs |
| Reassemble with RS recovery of 2 shards | 3.4 µs |
| Clock sync (simulated 50 ppm drift, jitter) | worst offset error 85 µs, drift estimate 47.8 ppm |
| SFT-CC, 300 Mbit/s link sim | mean rate 127.7 Mbit/s, capacity estimate 297.5 Mbit/s, queue p95 0 µs |
| SFT-CC after a drop to 100 Mbit/s | rate 45.5 Mbit/s |

In-process loopback sim (Gilbert-Elliott loss, jitter, CC + FEC + RACK NACK):

| Scenario | Frames shown | Corrupt | IDR | capture→complete p50 / p99 |
|---|---|---|---|---|
| clean | 360/361 | 0 | 1 | 3.83 / 3.89 ms |
| 1 % random loss | 600/601 | 0 | 1 | 4.09 / 4.25 ms |
| 2 % loss, bursts ≈ 6 | 590/601 (98.2 %) | 0 | 2 | 5.94 / 9.66 ms |

## End to end over real sockets (swagstreamd → swag-recv, localhost)

Pairing (CPace PIN) + handshake + config + stream work end to end; the client verifies every synthetic slice
(CRC32 + id).

| Run | Frames | Lost | capture→complete p50 / p95 / p99 |
|---|---|---|---|
| synthetic 1080p120, 4 slices, 150 Mbit/s, clean | 1201/1201 | 0 | 1.50 / 1.93 / 1.96 ms |
| **real pipeline**: GPU test pattern → NVENC HEVC Main10 1080p120 P1, 4 slices, 60 Mbit/s | 935/935 | 0 | 1.12 / 1.28 / 1.49 ms (includes encode) |
| synthetic via swag-netem 2 % loss, bursts 6, 1.5 ms delay, 0.5 ms jitter | 1796 shown | 3 | 3.71 / 7.12 / 9.93 ms (577 frames FEC-fixed + NACK) |
| synthetic via swag-netem 1 % random loss, 1.5 ms delay | 1799/1799 | 0 | 3.29 / 3.70 / 3.84 ms (1212 FEC-fixed) |
| synthetic via swag-netem 100 Mbit/s bottleneck, 20 ms queue | 1790 | 9 (all in the first second) | 6.12 / 7.03 / 7.84 ms; CC settled at 46 Mbit/s with capacity estimate 103 Mbit/s |

The real-pipeline dump (`swag-recv --out`) decodes: `ffprobe` → hevc 1920x1080 yuv420p10le, 935 frames.

**Pacing precision.** With no capacity estimate, pacing runs at the 1 Gbit/s default. A 156.6 KB frame should
then take 1.35 ms on the wire; the measured host first→last send p50 is 1.394 ms (p99 1.83 ms) across 1000 frames.
Batching uses GSO sends of ≤ 100 µs of link time.

**Host net facts.**
- UDP GSO works (probe ok).
- SO_TXTIME is accepted, but the egress qdisc on enp14s0 is fq_codel, so the kernel does not pace (EDT and
  SO_MAX_PACING_RATE need fq). Pacing is therefore done in user space.
- DSCP is set per packet via the IP_TOS cmsg: video AF41, audio EF, control CS6.

**Input and audio.**
- `--pad-test` input creates "swagstream X-Box 360 pad 0" (045e:028e, event + js node) through /dev/uinput.
  No sudo is needed, because the user ACL is on /dev/uinput.
- PipeWire capture of the default sink monitor to Opus 5 ms frames: 1597 audio packets in 8 s (≈ 200/s as
  expected), sent with RED-style redundancy.
- With audio and input both on, latency was unchanged in 2 of 3 runs: p99 1.96 / 1.98 ms.
- **Open:** one earlier run with both on had 21 frames with host send-spread stalls of 12-37 ms around t ≈ 5 s.
  The host CSV shows the stall inside the send loop, with pacing at 1 Gbit/s, so it is not the CC. It did not
  reproduce in 2 repeats. Suspect: scheduler preemption of the send thread under desktop load. RT priority would
  need CAP_SYS_NICE (see host-capture-encode's NEEDS OWNER).

## HDR10 (docs/design/HDR.md; my parts: protocol + session)

**Protocol (PROTOCOL.md §7.3 / §7.3.1).**
- CLIENT_CAPS gains `hdr_pref` (auto/on/off), `panel_max_avg_nits` and `panel_primaries`. The types bitmask and
  max/min nits were already there.
- STREAM_CONFIG gains `dynamic_range` and `tonemap_max/avg/min`, next to the existing H.273 colour codes, ST 2086
  mastering block and MaxCLL/MaxFALL.
- New HDR_METADATA message (0x09).
- Mid-session switching works two ways: the client re-sends CLIENT_CAPS (`ClientSession::set_hdr_pref` /
  `update_caps`), or sends REQUEST_CONFIG with transfer 16/1 (android-app's path). The host answers with a new
  STREAM_CONFIG and an IDR. Frame ids keep counting; no reconnect.

**Host.**
- Negotiation is mapped onto host-capture-encode's `ColorMode`, and the client's panel goes in as
  `DisplayVolume` for the BT.2390 tone map. A volume-only change calls `set_display()`.
- Config and metadata are derived from each IDR the encoder emits: the slice hdr/transfer plus a parsed
  mastering/CLL SEI (host/session/hevc_sei.cpp, tested on real NVENC bytes). So the client always gets what the
  bitstream says, including KWin-driven SDR↔HDR switches in `--hdr auto`.

**HDR test 1 (signalling, host): PASS.** Script: `host/tests/hdr_signalling.sh BUILD [OUT]`. Setup: real NVENC
test pattern; swag-recv advertises the Odin panel (HDR10+HLG, 420/210/0.323 nits, P3); HDR is turned off at 3 s.
```
PASS protocol: config 1 is HDR10 (transfer 16)
PASS vui: pix_fmt yuv420p10le
PASS vui: color_primaries=bt2020
PASS vui: color_transfer=smpte2084
PASS vui: color_space=bt2020nc
PASS sei: mastering display metadata      (BT.2020 primaries, 420 / 0.323 nits)
PASS sei: content light level             (MaxCLL 420, MaxFALL 203)
PASS toggle: config 2 decodes
PASS toggle: config 2 is not PQ           (bt709 VUI)
PASS toggle: config 2 has no mastering SEI
TOTAL frames 665 (keyframes 2), lost 0 ... capture->complete p50 1.08 p95 1.21 p99 1.57 ms
```
The ffprobe checks were cross-checked on an x265 HDR10 reference file, which gives the same strings.
STREAM_CONFIG 1 is a pre-encode guess (P3 mastering, MaxFALL 210). The first IDR's SEI then triggered
HDR_METADATA from frame 1 (MaxFALL 203, BT.2020), and swag-recv logged it.

**Toggle timing (before set_color, superseded below).**
- Synthetic source: SDR↔HDR toggles at 2 s and 4 s, 0 frames lost, source restart 1.4-5.6 ms.
- Real pipeline: the restart takes 219 ms (no video during it). That is acceptable for a settings toggle but
  visible; a live `set_color()` on VideoPipeline would remove it (asked of host-capture-encode).

## Send-loop stalls: CPU scheduling A/B (2026-12-11 19:36)

16 normal-priority CPU spinners for 15 s; synthetic source, 1080p120, 4 slices, localhost; frames 60+ only.
Script: scratchpad `rt/ab.sh`.

| Run | host send spread p50 / p99 / max | client capture→complete p50 / p99 / max | frames > 5 ms |
|---|---|---|---|
| no load, SCHED_FIFO | 1.40 / 1.85 / 1.9 ms | 1.51 / 1.98 / 2.0 ms | 0 |
| load, SCHED_FIFO (net 9, source 10) | 1.36 / 1.83 / 1.9 ms | 1.62 / 2.24 / 3.2 ms | 0 |
| load, SCHED_FIFO, CAP_SYS_NICE copy | 1.35 / 1.82 / 1.9 ms | 1.61 / 2.44 / 3.4 ms | 0 |
| load, `--no-rt` (run 1) | 7.31 / 15.63 / 17.9 ms | 7.18 / 15.78 / 18.0 ms | 1280 of 1732 |
| load, `--no-rt` (run 2) | 10.08 / 28.75 / 41.6 ms | 9.81 / 28.66 / 41.5 ms | 1028 of 1687 |

This reproduces the 12-37 ms stalls without RT and removes them with SCHED_FIFO.

- This user already has RLIMIT_RTPRIO 99, so pthread SCHED_FIFO works without CAP_SYS_NICE. swagstreamd now asks
  for it by default (`--no-rt` turns it off); the VideoPipeline thread already asks for FIFO 10 itself.

**NVENC test-pattern path (after the reboot, 19:50).** Same 16-spinner load, 15 s each. The baseline forces
`prlimit --rtprio=0 --nice=0` plus `--no-rt`, so neither the pipeline thread nor mine can raise their priority.
Only CPU scheduling is involved: no GPU queue priority.

| Run | frames | send spread p50 / p99 / max | detect→encoded p50 / p99 | capture→complete p50 / p99 / max | > 5 ms |
|---|---|---|---|---|---|
| no load, FIFO | 1718 | 0.43 / 0.55 / 0.9 ms | 1.43 / 2.39 | 1.86 / 2.92 / 4.8 ms | 0 |
| load, FIFO (run 1) | 1716 | 0.43 / 0.52 / 0.5 ms | 1.44 / 1.48 | 1.93 / 2.74 / 3.5 ms | 0 |
| load, FIFO (run 2) | 1716 | 0.43 / 0.52 / 0.6 ms | 1.02 / 2.50 | 1.54 / 3.36 / 7.4 ms | 6 |
| load, no RT (run 1) | 999 | 5.88 / 27.42 / 37.1 ms | 1.16 / 2.59 | 6.74 / 28.08 / 38.8 ms | 915 |
| load, no RT (run 2) | 993 | 14.67 / 22.52 / 123.7 ms | 0.90 / 3.16 | 14.82 / 22.67 / 40.8 ms | 888 |

Without RT, the pipeline thread also loses about 40 % of its frames under load (993-999 of 1716 delivered).
SCHED_FIFO (the default: the pipeline asks for 10, swagstreamd's net thread for 9) keeps all frames with the
send spread under 1 ms.

## Live HDR switch (VideoPipeline::set_color)

The client's HDR toggle now calls `set_color()` instead of re-creating the pipeline; the next frame is an IDR
with the new VUI/SEI.
- Measured on the client: the worst inter-frame gap at a switch is 10.3-11.5 ms, about one frame at 120 fps.
  The old pipeline re-create took 219 ms.
- `hdr_signalling.sh` still passes 10/10.

## Phase alignment (VSYNC_REPORT → frame timing)

The host controller follows android-video's law: every 24 reports it shifts by 0.5 × (margin − target), with the
margin wrapped into ±period/2, a 500 µs p10 target, steps clamped to ±period/4 and errors under 50 µs ignored.
Localhost test: synthetic source, and `swag-recv --vsync-sim 119.95` emulates a display latch that drifts against
the 120 Hz host clock. The emulated client margin is frame ready + 1 ms decode → next latch.

| Run | margin p10 / p50 / p90, second 1 → 11 |
|---|---|
| phase alignment on | 0.17/0.58/8.23 → **0.63-0.66 / 0.98-1.03 / 1.14-1.18 ms** (56 shifts, +3.65 ms total) |
| `--no-phase` | 0.07/7.86/8.29 → 0.33/0.69/0.91 → … → 3.61/4.03/4.23 ms (drifting; it wraps every ~20 s) |

Status by source:
- Synthetic: works.
- Test pattern: needs `VideoPipeline::shift_phase(int64_t ns)` from host-capture-encode. It is wired already
  and detected at compile time.
- KMS: no clock to shift.

## Wi-Fi rate collapse (android-app run, 19:4x, `--cc-csv`, 6787 reports / 57 s)

**Symptom.** The target swung between 5 and 110 Mbit/s and was mostly low, while the capacity estimate held at
~260 Mbit/s. Frame trains were not stretched (median Tr 685 µs).

**Causes.**
1. *Clock drift.* The Odin and PC clocks drift 64 ppm (raw one-way delay +3.7 ms over 58 s). The plain 10 s
   minimum lags that drift, so queue-delay readings sat near the old 1 ms target with no real queue (p50 1055,
   p90 1466 µs).
2. *Target and steps too tight for Wi-Fi.* The 1 ms target was at the Wi-Fi channel-access floor. Per-frame
   steps of ×0.97 / ×1.05 at 120 reports/s made the rate thrash: 3983 decreases vs 2459 increases.

**Fixes (common/congestion).**
- Drift is estimated from the client's 20 Hz clock pings on the uplink (bucket-minimum regression). It is not
  taken from the video delays, so a slowly building video queue can't be explained away as drift.
- Queue target 2 ms; −2 % per frame above it; +0.5 % per frame when clear.
- On congestion (> 4 ms or loss with a rising trend): cut to min(×0.85, 0.9 × capacity × air-time budget), at
  most every 2 frames.

**Results.**
- Open-loop replay of the trace through the new controller (scratchpad replay tool, 64 ppm uplink drift):
  queue-delay p50/p90 614/970 µs (was 1049/1462); target p10/p50/p90 61.8/114.1/120.2 Mbit/s;
  decisions 5707 increase / 222 decrease / 24 congested. Drift estimate 64.0 ppm.
- Simulated links: 300 Mbit/s gives a mean rate of 127.9 Mbit/s with queue p95 0. After a drop to 100 Mbit/s
  the rate is 45.5 Mbit/s with queue p95 3.1 ms (new test bound < 5 ms).
- Other traces, old live target p10/p50 vs replay (new CC): HDR 6.9/37.8 → 21.6/89.9; KMS 36.1/67.5 → 57.3/110.7;
  KMS HDR 10.2/34.0 → 29.7/34.3 Mbit/s.
- KMS HDR stays low because of a second trap: a pacing/estimate lock-in.
  - Pacing was 95 Mbit/s, so the capacity estimate (train dispersion) was 79 Mbit/s, and pacing = 1.2 × 79 kept
    it there. The other three runs paced at ~300 and measured ~250 Mbit/s on the same link.
  - Fix: pacing floor 250 Mbit/s (`min_pacing_bps`); capacity is measured only on trains of 8+ packets.
- Not yet confirmed on Wi-Fi: this needs a real closed-loop run.

**Reproduce.**
- Traces: `docs/results/data/cc/wifi-1211-{sdr,hdr,kms,kmshdr}.csv.gz` (swagstreamd `--cc-csv`, Odin over Wi-Fi).
- Command: `gzip -dc docs/results/data/cc/wifi-1211-sdr.csv.gz | build/host/cc_replay - --drift-ppm 64`.
- The replay is faithful. Replaying the old controller over the SDR trace gives exactly the live run's decisions:
  3983 decreases, 2459 increases, target p50 10.9 Mbit/s.
- ctest `cc_replay_wifi_sdr` requires a replayed target p50 of at least 80 Mbit/s. It fails on the old controller
  and passes on the new one (114.1).

## Closed-loop Wi-Fi run (android-app, 60 s x 2, CC from 21b068e + pacing floor)

Traces: `docs/results/data/cc/wifi-1211-closed-phase-{on,off}.csv.gz` (copies of android-app's data).

**Steady state meets the goal.** Per 5 s window:
- target p50 122–125 Mbit/s, which equals the capacity budget (0.45 × 278 = 125);
- queue-delay p50 0.5–0.8 ms, p95 0.8–1.1 ms (goal: under 3 ms);
- FEC 5 %, no loss.

**Weak spot: one Wi-Fi pause per run.** Reports stopped for up to ~107 ms, queue-delay p95 rose to 13 ms, and the
cuts every 2 frames compounded down to 5 Mbit/s. The capacity estimate stayed at ~280 the whole time, so the link
had not slowed. At +0.5 % per frame the rate then needed 5–10 s to climb back (7.3 / 7.9 s below half rate).

**Fix.**
- One congestion episode may cut on delay only to half its starting rate. Loss, or a lower capacity estimate, can
  still push it further.
- While the queue is clear, the rate closes 4 % of the gap to the budget per frame.

**Result.**

| trace (replay) | before: target p10 / below-half | after: target p10 / below-half | queue p95-ish (p90) |
|---|---|---|---|
| closed phase on | 49.4 / 7.9 s | 120.5 / 0.5 s | 833 µs, unchanged |
| closed phase off | 56.9 / 7.3 s | 117.6 / 0.4 s | 761 µs, unchanged |
| open SDR | 61.8 / 5.5 s | 106.5 / 0.3 s | 970 µs |

Simulation: 300 Mbit/s link → mean rate 128 Mbit/s, queue 0. Drop to 100 Mbit/s → 45 Mbit/s, queue p95 3.9 ms
(bound 5 ms). The new ctest `cc_replay_wifi_gap_recovery` requires ≤ 2 s below half rate.

The client presentation stall that android-app reported (decoder output never latched again after the gap)
belongs to the client video path. The host kept sending.

## HDR source -> SDR stream (owner eye test blocker 2)

**What it does.** When KWin scans out PQ but the stream is SDR (client HDR off, or 8-bit), the CSC pass converts
the pixels instead of relabelling them (csc.comp `hdr_to_sdr`, flags bit 6):
- PQ → linear nits; SDR white (KWin's SDR reference luminance; 203 nits by default) → 1.0;
- BT.2020 → BT.709, with luminance-preserving desaturation towards white for out-of-gamut colours;
- highlights clipped keeping the hue; with `sdr_knee` < 1 they roll off instead;
- gamma 2.2 out, the inverse of how KWin draws sRGB content in HDR.

**Test.** `swag-capbench --pattern-hdr --color sdr` (PQ pattern into an SDR stream), checked with
`hdr_pattern_check.py --sdr`, which mirrors the shader maths in Python. Knee 1.0:

| patch | expected Y / Cb / Cr | got | |e| |
|---|---|---|---|
| grey 0.5 nits | 121.1 / 512 / 512 | 121.0 / 512 / 512 | 0.12 |
| grey 100 | 698.9 | 700.0 | 1.06 |
| grey 203 (SDR white) | 940.0 | 940.0 | 0.03 |
| grey 420 / 1000 | 940.0 (clipped) | 940.0 | 0.03 |
| BT.2020 red @203 | 267.8 / 533.7 / 948.6 | 268.0 / 534.0 / 948.9 | 0.33 |
| BT.2020 green @203 | 702.1 / 422.5 / 97.6 | 702.0 / 422.0 / 98.0 | 0.47 |
| BT.2020 blue @203 | 236.9 / 780.1 / 399.7 | 237.0 / 780.0 / 400.0 | 0.27 |

Checks that pass:
- BT.709 signalling with no HDR SEI.
- The ramp is monotonic and never above 940.
- Primaries land on the BT.709 gamut edge with the right channel dominant. Green becomes R'G'B'
  0.00 / 0.96 / 0.54: the line to white leaves BT.709 through its green-blue edge.
- With knee 0.75: 203 → Y 892 (expected 891.6), 420 → 929, 1000 → 940; ramp 200→889, 500→932, 950→940; PASS.

Regressions, all PASS:
- HDR pattern: worst 0.46 codes.
- Tone-map to 420 nits: worst 0.59.
- Cursor compositing: worst 2.4.
- hdr_signalling.sh.
- ctest: 4 of 4.

**Real plug (HDMI-A-1, KWin sdr-brightness 400).** SMPTE bars + moving box from a non-colour-managed mpv. Reference:
plug in SDR. Then plug HDR on, swag-capbench `--color sdr` (conversion).
- **KWin's SDR-in-HDR mapping (measured).** PQ code = SDR value × PQ(SDR white), per channel, with no primaries
  conversion. Ref 0.734 / 0.432 / 0.808 / 0.057 and raw PQ ÷ PQ(white) = 0.736 / 0.433 / 0.810 / 0.056; yellow
  (0.732, 0.785, 0.017) → (0.736, 0.789, 0). The same with mpv gpu-next with or without the colourspace hint.
  So the absolute-nits/gamma-2.2 inverse left midtones ~0.26 too dark: 0.734 → 0.473, mean error 58.8/255.
- **Fix.** `sdr_inverse` = PQ-relative (value = code / PQ(white), knee/clip above) is the default for KMS; the
  nits inverse stays for the test pattern / `--sdr-inverse nits`.
- **Result:** converted vs SDR reference, **mean 6.4/255**; greys within 0.3–2.7/255. The worst 18/255 is a 0.078
  channel that KWin itself scanned out as 0.004. Old relabelled PQ: mean 64.5, worst 86.1.
- **`--kwin-hdr-follow` live** (swagstreamd KMS on 9928 + an SDR swag-recv): plug HDR enabled → "switched off
  (client wants SDR)" → disabled during the session (451 frames, 1 key frame through the modeset) → "restored" →
  enabled after; then set back to off.

## Live brightness → tone-map retarget (owner eye test blocker 1, protocol side)

Implementation:
- `DISPLAY_LUMINANCE` (0x0A, c→h, reliable) and `ClientSession::send_display_luminance()`.
- swagstreamd keeps the newest report and applies at most one per 200 ms through `VideoPipeline::set_display_live()`.
  That changes only CSC parameters: no encoder reset, no IDR.
- CSC: a linear gain moves the content's reference white (KWin SDR brightness for KMS, else 203) to the client's
  SDR white, then BT.2390 tone-maps to the client's current peak. Flags bit 7; host-capture-encode may refine the
  mapping.

| Test | Result |
|---|---|
| Static anchor (capbench `--display 420:200:0.005:100`) | 203 → 99.9 nits (target 100), 1000 → 418.9, worst 0.47 codes, PASS |
| Live change at frame 45 (`--display-live-at 45`) | frame 60 pixels PASS, **1 key frame in the stream** |
| Slider drag end to end (swagstreamd + `swag-recv --lum-sweep`: 100 reports, white 203→61, peak 420→160) | host log "100 reports, 11 applied"; stream **1 key frame**; final frame 203 → 60.7 nits (target 61), peak 160.0, worst 0.47 codes, PASS |
| No anchor (regression) | PASS, worst 0.59 codes |

By design, the SEI mastering values keep the session's original target. The live check's test 1 shows mastering
max 1000 where the new target is 420. The client must not tone-map from the SEI again.

## Plug on at session start (coordinator item 1, option b)

A KMS session switches the connector on at the client's mode and undoes exactly what it changed at the end:
- it passes only `output.<connector>.*` to kscreen-doctor;
- `--no-plug-enable` turns this off.

Live test:
- plug disabled → session → enabled at mode 53 (1920x1080@120) during the session → disabled again after;
- DP-1/DP-2 unchanged.

KWin's enable call blocks for **~7–8 s** on this plug: the first measured enable took 7.9 s before KWin reported it
enabled, while a no-op enable took 114 ms. The first version ran the switch on the net thread, so the client gave up
(0 frames). The switch now runs on a helper thread, and the first CLIENT_CAPS is processed when it is ready. Re-test:
the session ran ("streaming to swag-recv", ended by "client said bye"), with 1 frame because the plug showed a static
desktop. The session start is still ~7 s slower whenever the plug was off.

## Static screens: start IDR, idle refresh, loss repair (KMS)

Before: the KMS loop waited for the first fb *change*, so a still desktop gave the client nothing, or at most one frame.

Now:
- the current scan-out is encoded (IDR) at start;
- while nothing changes for `idle_after_ms` (100), the current fb is re-encoded at `idle_refresh_fps` (default 5,
  0 = off; capbench `--idle-refresh`);
- a loss report or IDR request while idle triggers an immediate refresh (the loop wakes at least every 50 ms).

Measured on the plug (still desktop, 5 s, HEVC 10-bit 1080p):

| idle refresh | frames | refresh frames | bitrate | per refresh frame |
|---|---|---|---|---|
| 0 (old behaviour + start IDR) | 2 | 1 | 0.1 Mbit/s | – |
| 5 fps | 26 (5.2 fps) | 25 | 0.6 Mbit/s | encode p50 0.75 ms, total 0.99 ms; P-frame ~9.9 kB (NVENC CBR refines the first IDR's quality) |

Loss on a still screen (`--ref acked --loss 10:1`):
- frame 11 is a refresh that references frame 9 (the last acked one); "recoveries 1";
- the lossy stream (frame 10 removed) decodes all 20 frames without errors.
The repair is sent at the next idle wake-up (≤ 50 ms by construction; the delay itself was not measured).

## Head-to-head tooling (plan: docs/design/COMPARISON.md)

**`swag-marker`** (`host/tools/marker/swag_marker.cpp`, SDL3 + Vulkan):
- Fullscreen MAILBOX app on the plug, picked from KWin's output position. It refuses to run if the compositor puts
  the window anywhere else.
- Renders paced to 1000 fps; reads every gamepad's BTN_SOUTH via evdev, with hot-plug.

Verified on the plug (localhost, swagstreamd KMS + `swag-recv --pad-test`, which toggles A every 250 ms):
- capture of the plug while the marker runs: 120.4 fps (the moving bar keeps every vblank new);
- marker: swagstream's uinput pad found on hot-plug, 17 presses, evdev → vkQueuePresent p50 0.68 ms, p99 3.65 ms;
- stream: the centre region of the decoded swag-recv output changes 33 times in 1056 frames (17 presses + 17 releases;
  the first state is the start).
- Bugs found and fixed while testing: on Wayland the window opened on another output (SDL window positions are
  ignored; fixed with the fullscreen mode of the chosen display plus a check); `VK_ERROR_OUT_OF_DATE` when
  fullscreen took effect (fixed by recreating the swapchain); one pad was opened 3× (inotify CREATE+ATTRIB; fixed by
  dedupe).

**`swag-inject`** (`host/tools/marker/swag_inject.c`, NDK; it isn't built by CMake: `clang
--target=aarch64-linux-android29 -O2`):
- On the Odin, the shell user (group `input`) writes `/dev/input/event7 "Xbox Wireless Controller"` (the built-in pad).
- `getevent -t` shows the 2 injected presses; the kernel stamps are 0.01–0.22 ms before the logged `t_in`.
- Side effect: the injection wakes a dozing screen (the screen was put back to sleep and the lock released).

## Not done / next

- Real Wi-Fi run Odin ↔ swagstreamd (firewall is now open for 9900-9909/udp): CC + FEC + pacing on the real link.
  This is the M1 number that matters.
- swagcommon_tests on the Odin (aarch64 AES/NEON paths): built, not run.
- DualSense via uhid (only the Xbox 360 pad is done); touch/mouse/keyboard devices exist but have not been
  exercised from a real client.
- Latency harness wiring: pad slot 15 A → `set_marker` is in place but has not been run with the Odin app.
- The intermittent 30 ms send stall above.
- Optional owner change: `tc qdisc replace dev enp14s0 root fq` would enable kernel pacing (SO_TXTIME/EDT). It
  is not needed; user-space pacing measures within ~3 % of target.
