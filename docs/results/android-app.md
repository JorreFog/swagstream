# android-app results

Owner: android-app. Device: AYN Odin 2 Portal (Android 13, SD 8 Gen 2), app `com.swagstream.client.debug`.
Everything below was run on the device on 2026-12-11; numbers are quoted from logcat / the stats overlay /
dumpsys. Anything not listed here is **untested**.

## Build

```
git submodule update --init android/third_party/opus common/third_party/libsodium
cd android && echo "sdk.dir=$ANDROID_HOME" > local.properties
JAVA_HOME=... ANDROID_HOME=... ./gradlew assembleDebug      # app/build/outputs/apk/debug/app-debug.apk
```
AGP 8.13, Gradle 8.13, Kotlin 2.1.21 + Compose, NDK 28.2, CMake 3.22.1, arm64-v8a only, minSdk 33.
`libswagclient.so` = JNI glue (`app/src/main/cpp/jni/`) + `common/` (swagcommon, libsodium, cm256) + `video/`
(swagvideo, android-video) + Opus 1.5.2 + Oboe 1.9.3. If `common/` or `video/` appear after a first build, delete
`android/app/.cxx` once (CMake caches the existence checks).

## Smoke tests on the Odin

| Test | Result |
|---|---|
| Discovery (PROTOCOL §5) against `swag-fakehost` running on the device | host listed as "swag-fakehost 192.168.50.174:9900 · Needs pairing" |
| Pairing (PAIR_START -> PIN on host -> keypad -> CPace) | `PAIRED cd13… (AYN Odin2 Portal)` on the host, key stored in the app |
| Session: handshake, CLIENT_CAPS -> STREAM_CONFIG -> START | `CAPS 1920x1080 @120000 mHz codecs f`, config 1 HEVC Main10 1080p120 |
| Video (fakehost loops an x265 1080p120 Main10 ~22 Mbit/s clip, testsrc2 = moving content) | picture on screen; overlay: **118 fps, dec 2.1 ms, pres 14.9 ms, tot 17.1 ms (rx_last -> present fence, p50), drop 26, rtt 1.2 ms, 22 Mb/s, 0 lost frames** (loopback: no Wi-Fi in the path) |
| Gamepad input -> host (unreliable redundant INPUT, common/ InputSender) | host applied every press/release, OS-event -> host-apply age **186-865 µs** (same device, no network) |
| Offline loopback session (`--es address offline`) | in-stream menu, stats overlay, trackpad mapping: 516 input changes from one swipe |
| Audio (AAudio via Oboe, Opus 5 ms frames, self-test tone) | granted **AAudio shared, low-latency, burst 192 frames (4 ms), buffer 384**; exclusive requested but refused (no MMAP output on this firmware, as 02 §1.5 predicted); 717 k frames played, **0 underruns, 0 xruns**; queue 23 ms with the old 15 ms target (target since lowered to 10 ms, trim above 20 ms: untested) |
| KEEP_SCREEN_ON | set only on the StreamActivity window while streaming (dumpsys window `fl=KEEP_SCREEN_ON`); menus never hold it |
| Wi-Fi locks | `swag:ll` (FULL_LOW_LATENCY) + `swag:hp` (FULL_HIGH_PERF) held while the stream activity is resumed |

| Latency harness plumbing (fakehost switches between a marker-off and a marker-on clip when pad 15 A changes) | 40/40 samples detected by swv_set_marker; inject -> detect p50 9.4 / p95 17.5 ms, inject -> present fence p50 23.9 / p95 29.6 ms. Includes the fakehost waiting for its next 120 Hz tick and sending an IDR per toggle, device-local: a plumbing check, **not** a comparison number |
| Rumble (fakehost answers pad 0 A with RUMBLE 120 ms) | `vendor.qti.vibrator: Vibrator on for timeoutMs: 120` |

## HDR (docs/design/HDR.md, android-app parts)

| Item | Result (Odin, 2026-12-11, fakehost) |
|---|---|
| Display caps read | `display HDR types=2, 3 max=420.0 avg=210.16 min=0.323 mode=AUTO -> caps.hdr=3` |
| Caps on the wire | host logged `CAPS ... hdr 1 max 420 nits min 323 mnits` (the native glue flattened the bits to bit0 only; fixed after this run to pass bit0 PQ + bit1 HLG, not re-run on the device. Avg nits needs a CLIENT_CAPS field, requested) |
| Setting | Settings > HDR: Auto / On / Off (Auto = display reports HDR10) |
| Test 6, mid-session toggle | in-stream menu "HDR: off (switch to HDR10)" -> `REQUEST_CONFIG hdr=1` -> host `REQUEST_CONFIG transfer 16 primaries 9` -> `STREAM_CONFIG 2` -> decoder recreated, IDR, stream continues; back to SDR -> `STREAM_CONFIG 3`, continues. No app restart. While on: SurfaceFlinger shows `swagvideo` layer `dataspace=BT2020 SMPTE 2084 Full range`, composition DEVICE |
| UI in HDR | menu and stats are SDR layers drawn dim over the video; the menu scrim darkens the video (screenshot taken; screencap is SDR-mapped, so not valid for HDR brightness) |

Open for HDR: the real host's REQUEST_CONFIG handling (host-session-net), mastering/CLL metadata into the decoder and
layer (android-video; the layer said "Full range" while the stream is limited range — to check), the pixel/tone-map
tests 3-5 (android-video + host). The fakehost clip is SDR content, so its HDR-flagged picture looks wrong by design.

Not yet tested: streaming over Wi-Fi from the real host (swagstreamd not ready; PC firewall, see NEEDS OWNER in
BOARD.md), the latency harness end to end (needs the host test pattern flipping its marker on pad 15 A), HDR,
AV1, touch/keyboard against a host, external controllers, idle dimming timings, the AYN Thor.

## Design notes

- OLED: true-black Compose UI, text ≤ ~60 % grey, menus dim to 15 % after 90 s without input, stream dims
  (scrim 80 % + window brightness 0.02) after N min (setting, default 3) without local input or without a new host
  frame; keep-screen-on is dropped 10 min after that so the panel can sleep. Stats overlay optional, dim grey on a
  translucent black pill, 1 Hz updates, pixel-shifted every 60 s. In-stream menu auto-hides after 8 s.
- Input: `requestUnbufferedDispatch` for pad/touch/mouse/keyboard; each change goes straight to native and out
  (common/ repeats it after ~1 ms and keeps alive at 8/100 ms). Chords: Select+Start = menu, Select+R1 = stats.
  Touch modes: touch, trackpad (relative mouse, tap/2-finger tap/2-finger scroll/tap-drag), direct mouse.
  External mice use pointer capture.
- Network: sockets get DSCP CS6 for control/input (common/), session thread nice −16; "disable scans" has no
  public API — FULL_LOW_LATENCY is the only lever an app has.
- Latency harness: `adb shell am start -n com.swagstream.client.debug/com.swagstream.client.stream.StreamActivity
  --es address <ip> --ei harness_period_ms 400 --ei harness_count 300`; CSVs land in
  `/sdcard/Android/data/com.swagstream.client.debug/files/latency/` (harness.csv, frames.csv, host_timing.csv) when
  the activity ends; `adb pull` them.
- `android/tools/fakehost`: device-local protocol host (common/) for client tests without the PC.


## First real run: swagstreamd -> Odin over Wi-Fi (2026-12-11 19:31, SDR, --source test)

swagstreamd (main @ 7677b00) on the PC, `--source test`, HEVC Main10 1080p120 4 slices, CC on; Odin on 5 GHz Wi-Fi,
manual host add (192.168.50.39; broadcast discovery did not reach the app, unicast did), PIN pairing OK.
Latency harness 250 ms period, 183 samples (all detected). Another agent's GPU load test may have overlapped part of it.

| Stage (p50 / p95 / p99 ms) | value |
|---|---|
| input inject -> marker detected (decoded frame read back) | 15.05 / 23.43 (max 115.4) |
| **input inject -> present fence (photon)** | **28.83 / 35.94** (max 132.3) |
| host capture -> encode end | 1.17 / 4.54 |
| host capture -> last packet sent | 2.97 / 6.06 |
| capture -> last packet received (host + Wi-Fi) | 4.14 / 7.71 / 9.71 |
| last packet -> decoded | 2.57 / 3.21 / 3.43 |
| decoded -> SF latch | 4.28 / 7.97 / 8.82 |
| latch -> present fence | 9.87 / 10.00 / 10.06 |
| capture -> present (glass) | 21.14 / 25.92 / 27.90 |

Frames: 6949 received, 6471 shown, 478 not shown (SF dropped / superseded). inject->present = glass latency + input
uplink + wait for the next 120 Hz capture (~4 ms avg) + host input apply. This run used the pre-fix common/ (FEC stuck at 30 %,
fixed on main 19:34).

HDR over Wi-Fi: NOT measured yet. One attempt with the latest main negotiated HDR10 correctly (host `colour HDR10`,
client `video config: hdr 1 full_range 0 mastering 420.0-0.3230 nits CLL 420 FALL 210`), but the host failed in
vkCreateDevice (GPU entered NV_ERR_RESET_REQUIRED at 19:35, unrelated to the client); PC reboot pending.


## Wi-Fi runs after the reboot (2026-12-11 19:44-19:50, main @ e89fb6f + this branch)

swagstreamd on the PC (SCHED_FIFO net thread, fixed loss tracker), HEVC Main10 1080p120 4 slices, CC on, Odin on
5 GHz Wi-Fi. Harness: 250 ms period, pad 15 A drives the host test-pattern marker. All values ms, p50 / p95 (p99).
Another agent's localhost swagstreamd test (port 9922) ran on the same GPU during the SDR run.

| Stage | SDR test pattern | HDR10 test pattern | SDR KMS plug (mpv) | HDR10 KMS plug (mpv HDR clip) |
|---|---|---|---|---|
| **input inject -> photon (present fence)** | **28.59 / 35.59** (162/162 detected) | **28.20 / 33.85** (162/162) | n/a (no marker) | n/a (no marker) |
| input inject -> marker detected | 13.54 / 22.50 | 12.54 / 19.58 | - | - |
| host capture -> encode end | 0.96 / 1.47 | 1.06 / 1.83 | 1.37 / 2.88 | 2.07 / 2.40 |
| host capture -> last packet sent | 1.47 / 3.01 | 1.52 / 2.33 | 2.46 / 5.35 | 3.57 / 4.64 |
| capture -> last packet received (host + Wi-Fi) | 2.02 / 4.34 (5.77) | 1.75 / 4.03 (5.17) | 3.34 / 6.95 (8.57) | 4.65 / 6.86 (8.59) |
| last packet -> decoded | 2.04 / 3.08 (4.07) | 2.00 / 2.57 (4.06) | 2.41 / 4.07 (4.75) | 2.47 / 3.35 (3.75) |
| decoded -> SF latch | 4.97 / 9.11 (9.81) | 4.82 / 9.12 (9.82) | 5.79 / 9.65 (10.37) | 6.51 / 10.02 (11.05) |
| latch -> present fence | 9.95 / 10.09 | 9.95 / 10.10 | 9.94 / 10.10 | 10.03 / 10.16 |
| **capture -> photon (glass)** | **19.44 / 23.79 (25.09)** | **19.15 / 23.43 (25.03)** | 21.99 / 27.23 (29.14) | 23.58 / 28.32 (29.67) |
| frames shown / received | 5828 / 6255 | 5856 / 6250 | 1606 / 1704 | 1220 / 1222 |

- HDR adds no latency over SDR here (capture->photon p50 19.15 vs 19.44 ms) — HDR.md test 7, client view.
- KMS runs capture only what the plug shows: mpv drew testsrc2 at ~57 fps (SDR) and the HDR clip at ~29 fps, so the
  "not shown" counts and the frame totals are not comparable with the 120 fps test pattern. The harness rows are
  empty for KMS (no marker in desktop content).
- latch -> present is a constant ~10 ms: SurfaceFlinger latches one vsync before scan-out + the 120 Hz scan-out
  itself; decoded -> latch (avg ~5 ms) is the wait for the next SF wake-up. Phase alignment (android-video) targets that.
- Host CC: the target rate swings 16-130 Mbit/s with 0 loss and capacity estimates ~250 Mbit/s; CC traces for
  host-session-net are in the PC cache dir (`cc_sdr.csv`, `cc_hdr.csv`, `cc_kms.csv`, `cc_kmshdr.csv`, not in git).

HDR signalling, KMS plug with KWin HDR on (HDR.md tests 2 and 5 groundwork):
host `colour auto (follow KWin)` -> `config 2 from frame 1: HDR (transfer 16), mastering 420.0/0.3230 nits, MaxCLL 420
MaxFALL 210`; client `video config: hdr 1 full_range 0 mastering 420.0-0.3230 nits CLL 420 FALL 210`; SurfaceFlinger:
`swagvideo ... dataspace=BT2020_ITU_PQ (298188800) hdr metadata types=1`, BufferStateLayer `BT2020 SMPTE 2084 Limited range`.

Test 6 over Wi-Fi (test pattern): menu toggle HDR -> SDR -> HDR: `REQUEST_CONFIG hdr=0` -> host `colour mode 1: source
restarted in 223.8 ms, frame ids continue at 584` -> client `STREAM_CONFIG 2 ... video config: hdr 0`; back:
`source restarted in 245.6 ms` -> `STREAM_CONFIG 3`, `hdr 1`, mastering 420/0.323, CLL 420 FALL 203. No reconnect, no restart.

Discovery: works. Broadcasts from the Odin reach the PC on 9901 both as 192.168.50.255 and 255.255.255.255 (verified
with a listener using IP_PKTINFO); the earlier "no discovery" was swagstreamd having exited (another process stopped it),
not ufw. The host list now also detects a stale pair key (same address, different host id) and shows "Needs pairing".


## After the second reboot (2026-12-11 20:31-20:38, main @ 837aa35)

Scripts are now in the repo: `android/tools/run-host.sh` (exactly one swagstreamd, refuses if 9900/9901 are taken or the
owner HDR check is in progress, stops only its own PID), `android/tools/harness/odin-run.sh` (one harness run, pulls the
CSVs, screen off after) and `android/tools/harness/summary.py`. Host identity: the default config dir
(`~/.config/swagstream`) that the owner paired during the eye check.

**Rejected-host message:** swagstreamd with the same host id but an empty client list -> the stream screen shows
"Host rejected this device (re-pair?) (not paired with this host)" and the host list shows "Host rejected this device
(re-pair?)" instead of "Needs pairing"; it clears on the next successful stream (verified by screenshot). Bonus find:
my scratch host config (id 612c...) then rejected the Odin with BadMac, because the owner had re-paired the Odin with
the default host (id 58c9...): the stored key belonged to a different host identity at the same address.

**60 s SDR runs with --cc-csv, phase alignment on vs --no-phase** (test pattern, harness 250 ms x 240; data
`docs/results/data/android-app/phase_{on,off}/`: harness/frames/host_timing/cc CSVs + host log):

| | phase on | --no-phase |
|---|---|---|
| VSYNC_REPORTs sent (one per latched frame) | 3599 | 2623 |
| harness samples detected | 107 / 194 | 76 / 194 |
| input -> photon p50 / p95 (detected samples) | 28.29 / 34.66 | 29.38 / 43.01 |
| capture -> photon p50 / p95 (shown frames) | 19.34 / 23.09 | 19.24 / 23.27 |
| decoded -> latch p50 | 4.18 | 4.24 |
| frames shown / received | 3765 / 7398 | 2714 / 7409 |

Not a phase A/B yet: the host cannot move the test-pattern frame clock until host-capture-encode adds
`VideoPipeline::shift_phase` (swagstreamd only uses it once it exists), and both runs are cut short by a client stall.

**BLOCKER found (android-video, client video path): presentation stops after a network gap.** In both runs video
stops reaching the screen ~25-35 s in and never recovers for the rest of the session, while frames keep
arriving and decoding:
- phase on: frame 4076 is the last one latched; the next frame arrived 107 ms late (q_first 863 ms -> 970 ms). From
  frame 4077 on SurfaceFlinger never latches again (latch -1). From frame 4089 on the codec still outputs
  (codec_out set) but no image is acquired (image_ns 0, decoded 0) until the session ends: the ImageReader/SC buffers
  are never released.
- Host stats agree: `client fr rx 7152 dec 4080 pres 0`. No error in logcat.
- --no-phase run: same pattern at ~2900 frames.
The earlier 50 s runs at ~20-30 Mbit/s did not hit it; these ran at ~61 Mbit/s with the 250 Mbit/s pacing floor.

**Test 6 on the set_color path (host live switch):** 4 toggles HDR->SDR->HDR->SDR->HDR in one session:
- host: `colour mode N: live switch in 0.00 ms (IDR next)`, new config from the next frame (550, 1017, 1482, 1949).
- client: REQUEST_CONFIG -> STREAM_CONFIG in 10-15 ms; decoder re-created and `session up` 69-75 ms after the request
  (was 224/246 ms of host restart before).
- The remaining ~60 ms is the client tearing down and re-creating the decoder.


**Rerun on main @ b024bb1 (CC gap-recovery fix), 2026-12-11 20:45, 60 s SDR test pattern** (data
`docs/results/data/android-app/cc2/`): 194/194 harness samples, **input -> photon p50 28.84 / p95 35.73 ms**,
capture -> photon p50 20.11 / p95 24.48 ms, 6949 of 7408 frames shown. Host rate target steady at 120-125 Mbit/s
(content needs ~61), capacity ~275, 0 loss. No presentation stall this time (no large arrival gap in this run), so
the stall bug above is still open, just not triggered.

**Live display volume (HDR blocker 1 plumbing):** `DisplayVolume.Watcher` (brightness ContentObserver, 250 ms
debounce) -> `DisplayVolume.effective()` -> `sessionSetDisplayVolume` -> `ClientSession::update_caps`. Verified with
the test-only linear model (`--ez volume_test true`), brightness 200 / 80 / 127 via adb mid-stream:
client `CLIENT_CAPS update: display volume 329/164/0.323`, `131/65/0.323`, `209/104/0.323` nits; host logged the
same three caps (`panel 329/164/0.323 ... -> colour HDR10` etc.) without a reconnect. The real model is
android-video's: `effective()` returns the static caps (no change) until they define it.

## Freeze after a network gap: root cause + fix (2026-12-11 21:00)

**Reproducer.** `swag-netem --gap-every-s S --gap-ms M` holds all downlink packets for M ms every S s and then
releases them as one burst (a Wi-Fi stall, nothing lost). `android/tools/harness/gap-run.sh <out> [gap_ms] [every_s]`
runs swagstreamd (test pattern) behind it with the Odin on proxy port 9905 and prints frames received / shown /
imaged per 10 s.

**Before (main at d0a636e):** 3 of 3 runs froze for good: after 1 gap (gap3: 140 ms every 3 s, 0 frames shown from
10 s on), after ~16 gaps (gap2), and the earlier phase_on/phase_off runs after a natural 107 ms stall. Codec output
keeps coming, no AImage is acquired again. Logcat: `acquireNextImage -30002 (acq 249 del 241)` (MAX_IMAGES_ACQUIRED),
then 0 images.

**Root cause** (`android/app/src/main/cpp/video/swv_session.cpp`, on_image): the burst puts many transactions in
flight; each pins its image until the next one's OnComplete, so all maxImages (8) are held. acquireNextImageAsync
then fails with -30002 and on_image just breaks out. AImageReader only calls the listener on a new queueBuffer, never
again for buffers that were already queued, so nothing ever drains them: permanent freeze.

**Fix:** on MAX_IMAGES_ACQUIRED set a `starved` flag (with one retry to close the race), and every image release
(AImage_deleteAsync) re-runs the drain on the output thread; within one drain only the newest image is presented
(latest wins, older ones counted as dropped).

| run (2 min, gap 140 ms every 6 s) | gaps | freezes | reader starved + recovered | first frame shown after burst | harness |
|---|---|---|---|---|---|
| fix1 | 21 | 0 | 19 times | 0-2 frames, 15.3-29.1 ms after burst arrival | 387/387, inject->present p50 28.22 p95 32.89 |
| fix2 (with race retry) | 21 | 0 | logged 5 (log capped) | every 10 s bucket 1070-1146 shown | 387/387, p50 27.66 p95 38.32 |

Data: `docs/results/data/android-app/gap3/` (frozen run), `fix1/` (+ `starvation-logcat.txt`).

## Phase alignment A/B with real shift_phase (2026-12-11 21:05, main 2bf811c + freeze fix, SDR test pattern, 90 s each)

| | phase on (default) | --no-phase |
|---|---|---|
| harness detected | 292/292 | 292/292 |
| inject->present p50 / p95 | **26.79 / 31.44** | 29.22 / 36.30 |
| decoded->latch p50 / p95 / p99 | **2.03 / 3.40 / 5.67** | 3.93 / 7.90 / 8.45 |
| capture->present (glass) p50 / p95 | **18.15 / 20.07** | 20.45 / 24.49 |
| frames shown / received | 10345 / 10980 | 10194 / 11037 |

Phase alignment works: -2.3 ms p50 and -4.4 ms p95 glass-to-glass, all of it in decoded->latch. No freeze in either
run. Data: `docs/results/data/android-app/ph2_{on,off}/`.

## HDR boost (android-video contract 21:01) on the app side

While an HDR stream is shown the window brightness is t.hdr_window_brightness, our overlays (stats, menu) get a
colour-matrix RenderEffect x t.overlay_scale_srgb, the slider observer recomputes it; restored on SDR/pause. Verified on
the Odin (HDR test source): `sbrt=1.0` in dumpsys window; slider 0.496 / 0.232 / 0.783 -> sdr white 128 / 14 / 401
PQ nits, overlay x0.463 / 0.203 / 0.767; "hdr boost off" on pause. **Not yet sent to the host**: the CLIENT_CAPS
fields hdr_sdr_white_pq_nits / hdr_peak_pq_nits are pending host-session-net. Overlay brightness not eye-checked.
