# swagstream architecture v0 (from research 01/02/03, 2026-12-11)

Read docs/BRIEF.md first, then the research reports. This file is the contract between the four build agents.
Change it only by a commit that says why; tell the other agents in docs/design/BOARD.md.

## Decisions
1. **Own protocol, no GameStream compatibility.** Custom UDP media protocol (03 §8 rank 1): per-stripe units,
   32-bit sequence numbers, per-packet send timestamps, AES-GCM always on (key from pairing), versioned capability
   negotiation. Control channel = small reliable-ish messages over the same UDP socket (own ACK/retransmit), NOT ENet/RTSP.
2. **Shared C++20 core library `common/`** (protocol, packetiser/depacketiser, FEC, crypto, clock sync, congestion
   control, stats). Built by the host (CMake) AND the Android client (NDK via CMake). One implementation, one set of tests.
3. **Mode A (default):** HEVC Main10 via the NVENC SDK directly (no FFmpeg), AV1 Main10 optional. P1 + ultra-low-latency,
   infinite GOP, no B-frames, 1-frame VBV, split-frame encoding forced (2 NVENC engines, 01 §7), slices.
   **ACK-based reference selection**: predict from the newest frame the client acknowledged; never an IDR on loss.
4. **Mode B (later, link ≥ 2.5x its rate):** PyroWave. Not in the first milestone.
5. **Capture:** KMS/DRM scan-out framebuffer of the dummy plug (HDMI-A-1, card1), dma-buf -> Vulkan (or CUDA) import,
   one GPU pass for colour conversion (RGB->P010/NV12, BT.709 SDR first, BT.2020 PQ later) into the NVENC input surface.
   Cache imported framebuffers by FB id (no per-frame re-import). **Capture trigger = poll the CRTC's current FB id**
   (drmModeGetCrtc / plane FB, ~1.4 µs) at 2-4 kHz instead of a timer (NVIDIA ships vblank off; 01 §1).
   Needs CAP_SYS_ADMIN or DRM master for GetFB2 handles: see "System changes" below.
6. **Transport:** UDP GSO + kernel pacing (fq / SO_MAX_PACING_RATE / SO_TXTIME), send each stripe as soon as it is
   encoded, small adaptive FEC per stripe, NACK for late repair only if RTT allows, Pudica-style frame-train congestion
   control (target queue < 1 ms, per-frame rate update). DSCP EF for input, AF41 for video.
7. **Clock sync** on the media socket (NTP-style, 4 timestamps), used for latency stats and phase alignment of host
   capture to the client's vsync.
8. **Client (Android, Odin 2 Portal):** Kotlin app shell + NDK native core. AMediaCodec async, KEY_LOW_LATENCY +
   Qualcomm vendor low-latency keys only when the decoder lists them (02 §3, §11), SurfaceControl/ASurfaceControl
   presentation, latest-frame-wins pacing (no host-frame-time pacing), ADPF hint session with fallback,
   WIFI_MODE_FULL_LOW_LATENCY lock, Oboe/AAudio low-latency audio, unreliable redundant input.
   Stripes (4 vertical, separate decoder instances) and front-buffer rendering = experiments after milestone 1.
9. **Measurement (03 §7):** built-in per-stage timestamps keyed by frame id + the input->marker->detect loop
   (client injects input, host test app flips a marker, client detects it in the decoded frame). Results go to
   docs/results/ as CSV + short markdown. Every "faster" claim needs a number from this harness.

## Ports / coexistence
swagstream uses UDP/TCP **9900-9909** (default media 9900, discovery 9901). Vibepollo (47984-48010) and its
`vibepollo-stream-displays` watcher must keep working; never stop, mask or reconfigure Vibepollo/Polaris.

## Milestones
- **M1 "first light":** host captures the plug, encodes HEVC, sends over our protocol; Android decodes and shows it at
  1080p120 on the Odin; per-stage latency stats on both sides; gamepad input back to the host (uinput).
  **HDR10 is part of M1 (owner, 2026-12-11)** and M1 is not done until the HDR test plan in docs/design/HDR.md passes.
- **M2 "beat them":** ACK reference selection, congestion control + adaptive FEC, phase alignment, audio, HDR10,
  (HDR already in M1), the latency harness producing comparison numbers vs Vibepollo+Artemis on the same machine/device.
- **M3:** stripes + front-buffer experiment, Mode B PyroWave, 4:4:4 packing.

## Ownership (directories)
| Agent | Owns | Delivers |
|---|---|---|
| host-capture-encode | host/capture/, host/encode/, host/gpu/ | KMS capture + trigger, GPU CSC, NVENC (split, slices, ref selection), test-pattern source |
| host-session-net | common/, host/net/, host/session/, host/input/, host/audio/, host/main | protocol spec docs/design/PROTOCOL.md (FIRST, within the first hour), common lib + tests, host daemon, pairing, uinput, PipeWire audio |
| android-video | android/app/src/main/cpp/video/ (decoder, presenter, pacing, telemetry) | decode+present path, latency stats, marker detection |
| android-app | android/ (everything else: gradle, Kotlin UI, JNI glue, input, audio, settings) | buildable APK, host list/pairing UI, OLED-safe UI, Wi-Fi lock |

`common/` is owned by host-session-net; others request changes in BOARD.md or send small PRs-by-commit touching only
what they need, after announcing it. android-app owns the Android CMake that includes ../../common.

## System changes that need the OWNER's approval (do not do them)
- `nvidia_drm.vblank=1` module parameter (reboot).
- Rewriting the dummy plug EDID (VRR range / 120.00001 Hz).
- Anything with sudo, setcap, udev rules, reboots, driver or kernel changes, stopping/masking other services.
If you need one, write the request in BOARD.md ("NEEDS OWNER") with why, and work around it (e.g. run the capture
helper test under a path that doesn't need it, or document the exact command) until the coordinator relays the answer.
Allowed without asking: switching the dummy plug's mode/HDR with kscreen-doctor (restore it to 1080p120 SDR afterwards);
never touch DP-1/DP-2.
