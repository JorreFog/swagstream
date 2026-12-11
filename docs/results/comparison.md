# Head-to-head: swagstream vs Vibepollo 2.18.9 + Artemis (Odin 2 Portal)

Plan and method: `docs/design/COMPARISON.md`. Status: **blocked before the first Vibepollo run** (see below).

## Clients on the Odin (read 2026-12-11 21:30, nothing changed)

| package | version | last used | notes |
|---|---|---|---|
| `com.limelight.handhelddebug` (Artemis Handheld) | 20.2.6-handheld.1 | 2026-12-11 18:21 | the client the owner has used since 12-03 (exp.9 drops ~5 fps); settings below |
| `com.limelight.noir` (Artemis) | 20.3.0-experimental.9 | 2026-12-03 21:37 | its saved host address is the old 192.168.50.113: "cachyos-x8664 is offline", it can't connect (prefs not readable: not debuggable) |
| `com.limelight` (Moonlight) | 12.1 | 2026-12-03 | not used |

Artemis Handheld settings (`shared_prefs/com.limelight.handhelddebug_preferences.xml`, via run-as, read only):
- 1920x1080, 120 fps;
- `video_format = forceav1`; bitrate 155 500 kbit/s (auto bitrate off);
- frame pacing `balanced`; `checkbox_ultra_low_latency = true`; `pref_low_latency_frame_balance = false`;
- HDR off, 10-bit SDR off, full range off;
- **`checkbox_use_virtual_display = true`**;
- perf overlay on; audio config 2 (stereo); host audio off; multi controller on; USB driver on.

## Blocker: the current Artemis Handheld settings cannot stream from the current Vibepollo

- Launch at 21:30 (`ShortcutTrampoline`, UUID of the paired host, AppId 1879962909): Vibepollo logs
  `Error: Linux private display: No unreserved Linux private display could be connected`, then
  `restoring outputs (reason=failed display preparation)`. The Odin shows a black Game activity.
- The cause is "Use Virtual Display" on in Artemis. It is the same failure as the Thor on 12-06, which streamed once
  that was off.
- No Vibepollo session ran between 18:00 and 19:40, so today's 18:21 Artemis use didn't stream from this host either.
- Cleanup: Quit Session, then force-stop. The Odin is back on home with the screen off. Vibepollo is untouched and
  still active.
- Needs an owner decision (BOARD).

## Swagstream side (ready)

- `swag-marker` on the plug, with swagstream from the Odin (swagstreamd, current main, KMS HDMI-A-1, CC + phase on):
  `swag-inject` on the Odin's built-in pad → swagstream app → host uinput pad → marker: 19 of 20 presses seen.
  The first press creates the host pad, so every run starts with 2 warm-up presses that are not counted.
- The marker app now renders at 1000 fps. The fix: 5 swapchain images; with 3, KWin's direct scan-out held two and
  MAILBOX fell to ~135 fps, 4.4 ms event→present.

## Swagstream pilot with the probe (21:36, 40 presses; WIP, stopped by owner order)

`cmp-run.sh swag` (current main, CC + phase on, KMS plug, HEVC 10-bit 1080p120):
- 80 of 80 press/release events matched;
- inject → probe p50 **28.05 ms** (95 % CI 26.67–28.67), p90 33.22, p99/max 80.21;
- host marker evdev → present p50 0.66 ms.
- android-app's calibration: probe timestamp = SF present − 5.5 ms (sd 0.7). So inject → SF present ≈ 33.6 ms p50.

The baseline series (2× swag, 2× swagfixed at 155.5 Mbit/s) was aborted on the owner's STOP order. Its data is
incomplete and not used. No Vibepollo run has been made (blocked, see above).
