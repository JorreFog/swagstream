# Head-to-head latency: swagstream vs Vibepollo 2.18.9 + Artemis

Goal: one number the owner can trust. **Button press on the Odin → the result visible on the Odin's screen**, for both
stacks, on the same PC, the same plug, the same Odin and the same Wi-Fi, measured with the same tools. The Moonlight
client (Artemis / Artemis Handheld) is a black box, so every probe must work without access to its decoder.

## 1. What is measured

`t_in`: the kernel timestamp of the injected button event on the Odin (evdev, CLOCK_MONOTONIC).
`t_vis`: the composition time of the first Odin screen frame that shows the marker (SurfaceFlinger, same clock).

**latency = t_vis − t_in**, measured entirely on the Odin's clock, so the PC↔Odin clock offset doesn't matter.

Scan-out after composition (≤ 1 refresh) is the same for both apps. A camera run (§6) checks that offset once.

Path covered, identical for both stacks except the stream itself:

    Odin evdev pad -> client app -> Wi-Fi -> host input (virtual uinput pad) -> marker app (PC, Vulkan mailbox)
    -> KWin -> plug scan-out -> capture -> encode -> Wi-Fi -> client decode -> SurfaceFlinger composition on the Odin

## 2. Host side: `swag-marker` (built, host/tools/marker)

A small fullscreen Vulkan app on the plug (HDMI-A-1):
- **Mailbox present mode**, rendering continuously. Every vblank therefore has a fresh frame, which suits both stacks'
  capture. It also avoids the NVIDIA FIFO + direct-scanout 30 fps trap.
- **Input from any gamepad.** It reads every readable `/dev/input/event*` with `BTN_SOUTH` (Vibepollo/inputtino pads
  and swagstream's uinput pads alike) and picks up pads that appear later (inotify). The kernel event timestamps are
  CLOCK_MONOTONIC (EVIOCSCLOCKID).
- **Marker.** While A is held, a large region (default: the centre 50 % of the screen) is white; otherwise the screen
  is black with a small moving bar (so there is always motion). The region is large because the Odin probe samples a
  downscaled copy.
- **Log (CSV):** per press and release, the evdev time, the time the first frame with the new state was submitted
  (vkQueuePresentKHR), and the time of the present after it. This gives the host-side input→present part for both
  stacks.

Both stacks see exactly the same app, display mode (1920x1080@120, VRR as configured) and content.

## 3. Odin side: injection (same for both apps)

The press must enter both apps through the same path a real thumb uses:

1. **Chosen (verified 2026-12-11):** writes to the Odin's **built-in gamepad evdev node**: EV_KEY BTN_A + SYN, then the
   release. Verified: the adb shell user is in group `input` and can write the built-in pad, which shows up as
   `/dev/input/event7 "Xbox Wireless Controller"`; `--find` picks it by button. `getevent` shows the injected events
   with kernel stamps 0.01–0.22 ms before the logged `t_in` (a write takes 0.03–0.5 ms). The injection also wakes a
   dozing screen. Both apps then receive a real InputDevice event (the gamepad source), exactly like a
   thumb press. A tiny native injector (`swag-inject`, NDK, pushed to /data/local/tmp) writes the events and logs
   `t_in` from the same `struct input_event` it writes. The kernel overwrites that timestamp, so the injector also
   records CLOCK_MONOTONIC just before and just after the write and uses the midpoint (sub-ms).
2. **Fallback:** `input gamepad keyevent KEYCODE_BUTTON_A` (InputDispatcher level). Moonlight-family clients may
   ignore events from the virtual device. Not used for the result unless (1) is impossible, and then for both apps.

Schedule: a press every 400 ms, held for 150 ms (it must be longer than one frame interval of both stacks), with a
random 0–8 ms jitter so the presses don't lock to the vsync phase. 300 presses per run.

## 4. Odin side: detection (black-box friendly)

**Primary: `swag-probe` (a small Android app, MediaProjection).**
- Mirrors the screen into a VirtualDisplay, downscaled (e.g. 240x135) → ImageReader.
- `Image.getTimestamp()` is SurfaceFlinger's composition time for that frame (CLOCK_MONOTONIC, the same clock as
  `t_in`).
- It reads the mean luma of the marker region in each frame and logs transitions with their timestamps.
- Permission without a dialog: `appops set <pkg> PROJECT_MEDIA allow`. If that is refused on this build, it is a
  one-tap consent; the owner taps once, or adb taps it.
- Cost check: run the swagstream harness with and without the probe; the probe must not change swagstream's own
  latency by more than 0.5 ms p50. Otherwise it is not neutral.
- SurfaceFlinger composites the virtual display in the same frame as the panel, so it sees what the panel gets at
  that composition. Both apps go through SurfaceFlinger (SurfaceView), so the probe is equally fair to both.

**Cross-check A (swagstream only).**
- The swagstream client already logs decode/latch per frame (android-app harness).
- For swagstream, `t_vis(probe)` must sit within one refresh of its own latch time. If it doesn't, the probe has an
  offset, and it is corrected the same way for both.

**Cross-check B (owner, optional): a 240 fps phone camera** films the Odin screen and the PC plug output (or a test
LED). It measures the composition→photon offset once and confirms ±4 ms on ~30 presses per stack. This needs the
owner, so it is not on the critical path.

Rejected options:
- `screencap`: 100+ ms, not per-frame.
- `screenrecord`: its timestamps are relative and through an encoder.
- `dumpsys SurfaceFlinger --latency`: times only, not content.
- Odin light sensor: too slow and placement-dependent.

## 5. Fair-run rules

- Same PC state:
  - plug at 1920x1080@120, HDR off (SDR comparison first; HDR later), VRR policy as left by the owner;
  - nothing else streaming;
  - same `swag-marker` build and flags.
- Same Odin state:
  - brightness, performance mode and refresh 120 Hz;
  - Wi-Fi on the same AP/band; the Odin stays at the same spot;
  - BT off unless needed.
- **Stream settings matched as closely as each stack allows; differences are listed in the report:**
  1080p, 120 fps, codec (HEVC 10-bit SDR for both if Artemis allows, else each stack's best), bitrate (fixed, the
  same number, e.g. 60 Mbit/s for both; swagstream also has a run with its CC on), Artemis frame pacing /
  "lowest latency" options as the owner normally uses them, plus a "max latency settings" variant.
- Interleaved: A B A B … with 4 runs per stack × 300 presses, so drift (Wi-Fi, thermal) hits both.
- Report per stack: p50 / p90 / p99 / max, missed presses (no marker within 500 ms), and the distribution
  (histogram). The comparison metric is p50 with a 95 % bootstrap CI and p99.
- Raw CSVs + exact settings go to `docs/results/data/comparison/<date>/`.

## 6. Vibepollo rules

- Do **not** reconfigure Vibepollo, Polaris or the stream-displays script/conf. Only start/stop of its service for a
  run, and only once `docs/design/BOARD.md` contains `OWNER OK VIBEPOLLO TESTS`.
- Until then, everything is built and validated with swagstream only:
  - marker app, injector and probe;
  - probe vs harness cross-check;
  - probe neutrality.
- Artemis is used as installed. Pairing already exists (owner's setup); if it doesn't, the owner pairs.

## 7. Build order (owner not needed for 1–4)

1. `swag-marker` (host, `host/tools/marker/swag_marker.cpp`) + check it sees swagstream's uinput pad. **Done**, see
   `docs/results/host-session-net.md`.
2. `swag-inject` (NDK, `host/tools/marker/swag_inject.c`). **Done:** it injects on the Odin (above). Still to check:
   that both apps see the press as gamepad A (in-app, on the next swagstream run).
3. `swag-probe` (APK, with android-app): MediaProjection + appops; the timestamp clock is verified against
   `t_in` on a local test (a probe-only app that flips its own colour on the injected key).
4. swagstream run: marker app on the plug + injector + probe + harness. Cross-check A and the neutrality check.
5. With `OWNER OK VIBEPOLLO TESTS`: the interleaved A/B runs, then the report.
6. Optional with the owner: the 240 fps camera cross-check.
