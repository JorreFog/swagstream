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
