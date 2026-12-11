# swagstream — project brief

Goal: a game-streaming host (Linux PC) + Android client that beats Sunshine/Moonlight and every fork
(Apollo, Vibepollo/Vibeshine, Polaris, Artemis, Nova, moonlight-noir, ...) on BOTH image quality and
end-to-end latency. Complete freedom over codecs, transport and protocol (GameStream compatibility NOT required).

## Hardware (real, available)
- Host: CachyOS Linux (kernel 7.3), KDE Plasma 6 / KWin Wayland, RTX 4080 SUPER, NVIDIA driver 620.85.02.
  Monitors DP-1 (rotated), DP-2; streaming target = HDMI dummy plug on HDMI-A-1 (card1) with a custom EDID
  ("PVD Dummy": 1080p120 preferred, 1080p119.880, 1080p144/240, 1440p120/144, 4K60, HDR10 PQ/HLG, BT2020, 10-bit).
  EDID source/tool: ~/Projects/pvd/edid/ (make_edid.py). Currently installed host: Vibepollo 2.18.9
  (nvenc h264/hevc/av1 + PyroWave) using the plug; Polaris 1.5.0 also installed (disabled) incl. polaris-kms.
- Client: AYN Odin 2 Portal, adb serial 930ea4b1, Snapdragon 8 Gen 2 (QCS8550), Android 13,
  1080x1920 panel (landscape 1920x1080), 60/120 Hz, HDR10/HLG capable (max 420 nits).
  Also an AYN Thor (same SoC family) exists. Earlier work: github.com/JorreFog/artemis-handheld (Artemis fork,
  pacing telemetry; local clone ~/Projects/artemis-handheld-work/artemis).
- Network: TP-Link router, LAN 192.168.50.0/24 (router-level Mullvad VPN — LAN traffic unaffected).

## Known findings from earlier sessions (do not re-discover)
- On NVIDIA, KWin portal/virtual-display capture goes through a CPU copy -> 70 fps cap. KMS capture of the
  dummy plug (Polaris dongle mode) gave 120 fps, host processing 2.3-2.9 ms, decode 0.77 ms on the Thor.
- Client pacing: "pace by host frame times" hurt; balanced slot pacing + no host-time pacing was best.
- NVIDIA rejects KWin custom modes not in the EDID; EDID reread only on replug.

## Repo layout
- docs/research/   research reports (phase 1)
- docs/design/     architecture + decisions (phase 2)
- host/            host app (phase 2)
- android/         Android client (phase 2)
Repo-local git identity is set (JorreFog noreply). Never commit personal paths, emails or names
(grep for joar|privaterelay|/home/ before committing).

## HARD RULE: OLED burn-in on the Odin 2 Portal (owner, 2026-12-11)
The Odin 2 Portal has an OLED panel. Every agent and every design must protect it:
- Never leave a static image on screen for long: no keep-screen-on outside an active stream, let the screen
  time out / turn it off (`adb shell input keyevent KEYCODE_SLEEP` or SOFT_SLEEP) after every test run.
- Long tests (latency/soak runs) must use moving content and stay short. Do NOT force the screen dim
  (no window screenBrightness override) in anything the owner may watch: test runs use the owner's normal
  brightness (owner complaint 2026-12-11: forced dim made the stream unwatchable). Forced dimming is only
  allowed as an explicit opt-in for unattended soak runs, and never during HDR tests.
- Client UI: dark, no permanently static high-brightness elements; stats/perf overlays must be optional,
  dim, and shift position slowly (pixel-shift) or auto-hide; no persistent bright logos/HUD.
- Idle stream (host shows a static desktop) -> client must dim after a timeout.
- Leave the device with the screen OFF when you finish anything that touched it.
