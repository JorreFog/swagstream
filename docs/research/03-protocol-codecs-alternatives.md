# 03: Protocol, transport, codecs and alternatives

Research agent 3 of 3, phase 1. Date: 2026-12-11.

Scope: the GameStream/Moonlight wire protocol as Sunshine and moonlight-common-c implement it, competing
streamers and the tricks they use, codecs (hardware and custom) for a 4080 SUPER host and a Snapdragon 8 Gen 2
client, transport (FEC, congestion control, Wi-Fi), and a measurement harness that can show we beat the others.
Client decode and display are covered in `02-clients-decode-display.md`. This report cites that one instead of
repeating it.

Evidence tags used throughout:

| Tag | Meaning |
|---|---|
| **[src]** | Read in source code: commit and file are given in the text |
| **[doc]** | Vendor documentation or a header file |
| **[paper]** | Peer-reviewed paper |
| **[web]** | Secondary coverage, release notes or forums. Treat with care |
| **[device]** | Read from the Odin 2 Portal over adb today (read-only queries, screen left dozing) |
| **[brief]** | Measured in earlier sessions (BRIEF.md) |
| **[est]** | My own estimate or arithmetic. Marked so it can be checked |
| **[bg]** | Background knowledge that I did not re-verify this session |

Source snapshots used for [src]:
- moonlight-common-c `268247a` (2026-12-11), Sunshine `aa15109` (2026-12-11), PyroWave (Themaister) at the
  2026-11-11 head, WiVRn, ALVR and chiaki-ng at their 2026-12-11 heads. All were shallow-cloned into a
  scratch directory and only read, never built.

---

## 0. Executive summary

1. **GameStream is frame-granular from end to end.** Sunshine waits for the whole encoded frame, Reed-Solomon
   encodes it in up to 4 blocks at a fixed 20 % overhead, then sends it in bursts paced for a 1 Gbit/s link.
   moonlight-common-c only hands a frame to the decoder once every FEC block is complete. Network time and decode
   time never overlap, and slices are used only for decoder parallelism. [src]
2. **On a Linux host, Sunshine cannot do reference-frame invalidation with NVENC.** On Linux, NVENC goes through
   FFmpeg, and that encoder entry lacks the `REF_FRAMES_INVALIDATION` flag. Each RFI request from the client
   becomes an IDR (`video.cpp` ~L532 and L970). Every lost frame therefore produces a large keyframe, which means
   a bitrate spike, a quality dip and a higher chance of losing that frame too. Upstream also turns FEC off for
   frames that need more than 4 FEC blocks, which are exactly the big ones. [src]
3. **There is no congestion control.** The client picks the bitrate. The host logs `IDX_LOSS_STATS` and does
   nothing with it (`stream.cpp` L1224-1238). [src] Every serious competitor adapts: Parsec BUD, PS Remote Play
   (loss reports every 200 ms), GeForce NOW (L4S), Tencent START (Pudica, LADR), ALVR and Nightjar.
4. **Our link is Wi-Fi 6, 5 GHz, 160 MHz.** Today the Odin associates at TX 1152 / RX 864 Mbit/s PHY at -62 dBm
   [device]. RX is the AP-to-client direction that carries video. That gives roughly 500-600 Mbit/s of usable UDP
   goodput [est]. A 6 GHz 160 MHz network also exists but the signal is weaker where the device sat. The router is
   11ax, so there is no MLO or 320 MHz.
5. **Serialisation time is the hidden cost of high-bitrate intra codecs.** At 1080p120, one frame of a 300 Mbit/s
   intra stream is 312 KB, about 4.5 ms of air time on this link [est]. HEVC at 100 Mbit/s is 104 KB, about
   1.5 ms. Over Wi-Fi this eats most of PyroWave's roughly 2 ms encode+decode advantage. On the Odin, PyroWave
   also decodes no faster than the hardware HEVC decoder (see 02 §7.1, and Nightjar's 3.0 ms last-packet-to-picture
   on the same SoC). [web]
6. **Recommended codec plan: dual mode.**
   - **Mode A (default, Wi-Fi).** HEVC Main10, with AV1 Main10 as an option. Drive NVENC directly or through
     Vulkan Video, not through FFmpeg. Use ultra-low-latency tuning, P1, infinite GOP, no B-frames and a one-frame
     VBV. Add sub-frame output (slices or tiles, or independent column stripes) and **ACK-based reference
     selection**: always predict from the newest frame the client has acknowledged. That makes IDRs and
     intra-refresh unnecessary on a LAN where the RTT is under one frame.
   - **Mode B ("wire/6 GHz ultra").** PyroWave (MIT licence, Vulkan, has an Android build and a mobile
     "fragment path"). Decode block by block while the frame arrives. Pick it only when the measured link capacity
     is at least 2.5x the PyroWave rate. Do **not** write a new codec in phase 2. Later research items: entropy
     coding in the style of HTJ2K, and skip-static-block replenishment for PyroWave.
7. **Recommended transport.** A custom UDP protocol. Not WebRTC, not ENet.
   - Send per slice or stripe, paced by the kernel (`fq` + `SO_MAX_PACING_RATE`/`SO_TXTIME`, UDP GSO).
   - Use small adaptive MDS FEC per slice, not 20 % per frame.
   - Run a frame-train congestion controller: delay gradient plus dispersion in the style of Pudica's BUR, with
     the target queue under 1 ms and per-frame rate updates.
   - Always encrypt with AES-GCM, keyed at pairing.
   - Send input unreliably and redundantly with DSCP EF (WMM voice).
   - Run a clock-sync ping on the media socket.
8. **Measurement.** Make the headline metric single-clock and immune to sync errors: a synthetic input injected on
   the client, a host probe app that flips a marker, and the client detecting that marker in the decoded frame
   and at present time. Add per-stage timestamps keyed by frame ID, with NTP-style clock sync, for the breakdown.
   For black-box comparisons (Moonlight, Artemis, Steam Link, GFN), use a USB HID button box (Pi Pico with an LED)
   plus a 240 fps camera, which needs no photodiode. Run 200+ trials per configuration on moving, dimmed content
   to respect the OLED rule.

Rough latency targets at 1080p120 on this Wi-Fi link, capture to photons at screen centre, p50 [est]:

| Configuration | p50 |
|---|---|
| Moonlight-class today | about 17-22 ms |
| Mode A with whole-frame present | about 11-13 ms |
| Mode A with stripes and front-buffer beam racing (02 §7.3) | about 6-8 ms |

Details are in §6.

---

## 1. Context facts that drive the design

| Item | Value | Tag |
|---|---|---|
| Host GPU | RTX 4080 SUPER (AD103): 2 NVENC (8th gen), 1 NVDEC | [bg] (the NVENC app note says some Ada parts have 2-3 NVENC) |
| NVENC 1080p throughput per engine, Ada (RTX 4090 at 2415 MHz), P1 CBR low-latency | H.264 910 fps, HEVC 1055 fps, AV1 1090 fps. P3: 652 / 494 / 774. P5: 291 / 343 / 512 | [doc] NVENC Application Note 13.0 |
| Linux NVENC | **synchronous mode only** (async is Windows 10+ WDDM only) | [doc] programming guide 13.0 |
| Host capture | KMS capture of the HDMI dummy plug: 120 fps, host processing 2.3-2.9 ms. Portal capture is capped at 70 fps | [brief] |
| Client SoC | QCS8550 / Adreno 740, Vulkan 1.3, **no Vulkan Video**, no 4:4:4 decode, `c2.qti.{avc,hevc,av1}.decoder.low_latency` | [device] (also 02 §1) |
| HW decode time | 0.77 ms (Thor), 0.8-1.9 ms (Odin, 02) | [brief] / 02 |
| Declared decoder envelope | vendor XML lists 1080p at 240 fps for AVC/HEVC/AV1. The low-latency instances report a bitrate range of 1-70 Mbit/s (advisory) | [device] |
| Panel | DSI command mode, 120.00001 Hz, no VRR, **scan runs along landscape columns** (native portrait), transfer about 6.5 ms after TE | 02 §1.3 |
| Wi-Fi now | 11ax, 5 GHz, 160 MHz, RSSI -62 dBm, TX 1152 / RX 864 Mbit/s PHY (max 2401). 6 GHz 160 MHz network present (11ax). Low-latency Wi-Fi lock has been used on this device before (`low_latency_active_time_ms` > 0) | [device] |
| Host link | wired Ethernet to the router | [bg] (from earlier network notes) |

Consequences:
- The **bottleneck is the AP's downlink queue toward the Odin**. The host can burst at 1 Gbit/s into an AP that
  drains at about 0.5-0.6 Gbit/s. Any burst larger than the AP's per-station buffer is dropped, and any burst
  that fits becomes queueing delay. Our congestion control and pacing must manage *that* queue.
- The panel cannot do VRR. Pacing and phase matter: the frame must land just before the panel needs it.
- Without 4:4:4 hardware decode, true 4:4:4 needs packing tricks (§4.4) or a GPU codec.

---

## 2. GameStream as implemented by Sunshine + moonlight-common-c

### 2.1 Session setup

1. **Pairing and app launch (HTTP/HTTPS, 47989/47984).** Pairing uses a PIN and an exchange of client
   certificates. The launch request carries the AES key (`rikey`) and key ID used later for the streams. [bg]
   (moonlight-common-c `Pairing.c`)
2. **RTSP on TCP 48010** (`RtspConnection.c`). The order is `OPTIONS`, `DESCRIBE` (host capabilities, including
   Sunshine extensions such as `a=x-ss-...`), then `SETUP streamid=audio/0/0`, `SETUP streamid=video/0/0` and
   `SETUP streamid=control/13/0` (each returns ports and session attributes), then `ANNOUNCE` with a large SDP, then
   `PLAY`. [src]
3. **The SDP is the real negotiation** (`SdpGenerator.c`). Attributes include:
   - `x-nv-video[0].packetSize` (reduced by the 32-byte encryption prefix when video encryption is on), `maxFPS`,
     `clientViewportWd/Ht`, `clientRefreshRateX100`.
   - `x-nv-vqos[0].bw.maximumBitrateKbps`, `fec.minRequiredFecPackets=2`, `bllFec.enable=0`.
   - `x-nv-video[0].videoEncoderSlicesPerFrame`, `maxNumReferenceFrames`, `dynamicRangeMode`, `encoderCscMode`.
   - `x-ss-video[0].chromaSamplingType`, `x-ss-video[0].intraRefresh`, `x-ss-general.encryptionEnabled`.
   - `x-nv-vqos[0].qosTrafficType` (DSCP), and the audio attributes `x-nv-aqos.packetDuration` and
     `x-nv-audio.surround.*`. [src]
4. **Ports.** Video on UDP 47998, control (ENet) on UDP 47999, audio on UDP 48000. [bg]

### 2.2 Control and input channel (ENet over UDP)

- **ENet reliable channels.** There are 0x30 channels: generic, urgent (IDR/LTR-ACK/RFI), keyboard, mouse, pen,
  touch, 16 gamepad channels and 16 sensor channels (`Limelight-internal.h` L67-75). Control messages are
  AES-GCM encrypted in "control protocol 13" (`stream.cpp` `encode_control`). [src]
- **Input is almost all `ENET_PACKET_FLAG_RELIABLE`.** That includes gamepad state (`InputStream.c` L439-1560).
  Only touch/pen hover and move are unreliable. A lost gamepad packet therefore **blocks every later packet on
  that channel** until ENet retransmits it (head-of-line blocking, at least about 1 RTT). Mouse motion is batched
  in 1 ms windows. [src]
- **Periodic ping and loss stats every 100 ms** (`PERIODIC_PING_INTERVAL_MS 100`). The client also queues
  per-frame FEC status records (`SS_FRAME_FEC_STATUS`, ptype 0x5502). [src]
- **Recovery messages.** `REQUEST_IDR_FRAME` (0x0302) and `INVALIDATE_REF_FRAMES` (0x0301, first/last frame), plus
  an LTR ACK (0x0350). [src]

### 2.3 Video RTP packet layout and FEC

Each packet is laid out as:

```
[ENC_VIDEO_HEADER 32 B: iv[12], frameNumber, tag[16]]   (only if video encryption)
RTP 12 B (+4 B extension flag 0x10): seq (16-bit), 90 kHz timestamp, ssrc
NV_VIDEO_PACKET 16 B: streamPacketIndex, frameIndex, flags(SOF/EOF/PIC), extraFlags,
                      multiFecFlags, multiFecBlocks(2 bits block idx, 2 bits last block),
                      fecInfo = shardIndex<<12 | dataShards<<22 | fecPercent<<4
payload (packetSize - 16), first packet also carries an 8-byte "short frame header"
  (frameType 1=P, 2=IDR, 5=first-after-RFI, lastPayloadLen, frame_processing_latency in 0.1 ms)
```
(`Video.h`, `stream.cpp` L1720-1900) [src]

- **FEC** is Reed-Solomon over GF(2^8), so at most 255 shards per block. The data shards per block are
  `255*100/(100+fec%)`, which is 212 at the default 20 %. There are **at most 4 blocks per frame**
  (`MAX_FEC_BLOCKS = 4`). If a frame needs more blocks, FEC is **disabled for that frame**, which happens at about
  800+ packets, or about 1.1 MB at 1392-byte packets. There is also a hard limit of 1024 packets per block (the
  10-bit shard index). [src]
- **Default FEC is 20 %** (`config.cpp`: `20, // fecPercentage`), and at least 2 parity shards per block, which is
  up to 200 % for tiny frames. The host shrinks the encoder bitrate by the FEC share, about 2-5 % for audio and
  500 kbit/s for overhead (`rtsp.cpp` L1222-1240). So the "bitrate" the user picks is the wire rate, and the
  encoder gets about 75 % of it. [src]
- **Packet size.** Moonlight uses 1392 bytes on a LAN [bg]. The library caps it at 1024 for remote IPv4 and 1184
  for remote IPv6 (`Connection.c` L440-455). [src]
- **Encryption.** Per-packet AES-GCM with a deterministic IV (64-bit counter plus 'V'). It is **off on the LAN by
  default** (`lan_encryption_mode = NEVER`). [src]

### 2.4 Host send path (Sunshine `videoBroadcastThread`)

1. It pops a **complete encoded frame** from the encoder queue. The FFmpeg path calls `avcodec_receive_packet`
   once per frame, and Linux NVENC is synchronous. [src]
2. It prepends the frame header, splits the frame into the needed FEC blocks, runs RS-encode per block, then
   encrypts and sends each block. [src]
3. **Pacing** (`stream.cpp` L1846-1900): "around 80 % of 1 Gbps" in 1 ms groups, with batches of up to 64 packets
   or 64 KB through `send_batch` (GSO on Linux). On a Wi-Fi bottleneck of about 0.6 Gbit/s, this is effectively a
   line-rate burst into the AP queue. The pacing assumption is hard-coded and does not depend on the link. [src]
4. DSCP tagging is on by default (`dscp_tagging = true`), with `qosTrafficType=5` for video and `4` for audio
   when the client asks. [src]

### 2.5 Client receive path (moonlight-common-c)

- `RtpVideoQueue.c` keeps a pending list per FEC block. `reconstructFrame()` returns -1 until enough shards are
  present, then decodes RS if any data shard is missing. The frame is assembled in `VideoDepacketizer.c` into
  **one decode unit**, which goes to the platform decoder only after the last block has been reconstructed. [src]
- **Speculative RFI.** If the packets received so far show a block cannot be recovered, and no out-of-order
  packets have been seen in 5 minutes, the client reports the loss early (`notifyFrameLost(..., true)`) instead
  of waiting for the next frame. This is a good trick to keep. [src]
- Whole-frame loss (frame number gap) triggers `notifyFrameLost`. The control stream then sends an RFI range if
  the host supports it, otherwise an IDR request. [src]

### 2.6 Loss recovery on the host

- On Windows, Sunshine drives NVENC directly and calls `nvEncInvalidateRefFrames` for the reported range
  (`nvenc_base.cpp` L799-830). [src]
- **On Linux, NVENC uses FFmpeg** (`h264_nvenc`/`hevc_nvenc`/`av1_nvenc` with `delay=0, zerolatency=1,
  tune=ULL, rc=CBR, forced-idr=1`). The Linux encoder flags are `PARALLEL_ENCODING | YUV444_SUPPORT` only, with
  **no `REF_FRAMES_INVALIDATION`** (`video.cpp` L966-970). `avcodec_encode_session_t::invalidate_ref_frames` logs
  "Encoder doesn't support reference frame invalidation" and calls `request_idr_frame()` (`video.cpp` L532). [src]
  This is a large, concrete weakness of every Sunshine-on-Linux setup. Forks may differ, so check Vibepollo.
- Intra refresh can be turned on (`x-ss-video[0].intraRefresh`). Sunshine's NVENC path then uses period 300 and
  count 299, with a recovery-point SEI. [src]
- NVENC rate control: CBR, VBV = one frame (`bitrate/framerate`, optionally raised), `zeroReorderDelay=1`,
  `lowDelayKeyFrameScale=1` (an IDR gets the same budget as a P frame, so the picture is blurry right after
  loss), and optional two-pass at quarter resolution (`nvenc_base.cpp` L258-280). [src]

### 2.7 Audio

- Opus, with packet duration negotiated by `x-nv-aqos.packetDuration` (5 ms typical). RS FEC is 4 data + 2
  parity shards per group (`RtpAudioQueue.h`). Audio is encrypted with AES-CBC. [src]

### 2.8 Where GameStream adds latency or limits quality

| # | Limitation | Cost [est unless noted] | swagstream fix |
|---|---|---|---|
| 1 | Encoder output is consumed per frame (sync NVENC on Linux, FFmpeg packet API) | 0.5-1.5 ms: the first packet waits for the whole encode | Sub-frame output: NVENC `enableSubFrameWrite` + `reportSliceOffsets` (if the cap is present on Linux), or N independent stripe encodes (§4.2) |
| 2 | FEC computed over the whole block before sending | +0.1-0.3 ms CPU, and the first packet waits | Systematic FEC per slice; send data shards as they are ready and parity last |
| 3 | Client submits to the decoder only after *all* blocks are reconstructed | Network and decode serialised (1-2 ms) | Per-slice/stripe submission (stripes as separate decoder instances, 02 §7.4) or block-wise PyroWave decode |
| 4 | Fixed 20 % FEC (min 2 shards), FEC off for frames over 4 blocks | 20 % of airtime wasted when there is no loss. The biggest frames (IDR) are unprotected | Adaptive per-slice parity driven by measured loss bursts. No per-frame cap |
| 5 | No congestion control; pacing assumes 1 Gbit/s | Queue build-up and loss on Wi-Fi; the user must hand-tune bitrate | Frame-train CC (§5.3) + kernel pacing at the estimated capacity |
| 6 | Linux: loss leads to IDR (no RFI) | IDR is 3-10x a P frame: 2-6 ms extra air time, more loss risk, blurry recovery | ACK-based reference selection (§4.3); IDR only at start or on mode change |
| 7 | Reliable ENet input with HOL blocking | Occasional +RTT (several ms) on input after a loss | Unreliable, redundant full-state input packets (last N states), DSCP EF |
| 8 | No host↔client clock sync in the protocol (only `frame_processing_latency`) | Cannot measure true one-way latency | Built-in NTP-style sync on the media socket (§5.6) |
| 9 | Encryption off on LAN by default | Security, not latency | AES-GCM always on (about 1 % of a core at 500 Mbit/s with ARMv8/AES-NI) [est] |
| 10 | 16-bit RTP seq, 4-block cap, 1024-packet cap, 255-shard RS | Frames above about 1.1 MB lose FEC: a hard ceiling for intra codecs at high rate | Leopard-RS (GF(2^16)) or per-slice blocks |
| 11 | `lowDelayKeyFrameScale=1`, CBR, no LTR use | Quality dips after IDR; no smart reference control | Explicit reference control |
| 12 | Slices only for decoder threading | Missed pipelining opportunity | Slices or stripes as transmission and decode units |
| 13 | Codec set fixed by the protocol; PyroWave bolted on as a fork extension (format bits and SDP lines reserved upstream, not negotiated by upstream moonlight-common-c) | Each innovation needs a protocol hack | Our own versioned capability negotiation |

---

## 3. Competitors and what they do

### 3.1 Comparison table

| System | Transport | Codec(s) | Loss handling | Rate/CC | Sub-frame | Published latency | Notes |
|---|---|---|---|---|---|---|---|
| **Sunshine / Moonlight** | RTP-like over UDP + ENet + RTSP | H.264, HEVC, AV1, 4:4:4 if supported; PyroWave in forks | 20 % RS per frame, RFI (Windows), IDR (Linux) | none (static) | no | none official | see §2 |
| **Vibepollo / Vibeshine** (fork) | Sunshine protocol + extensions | + PyroWave (4:2:0/4:4:4, HDR10) | PyroWave: block loss shows as local blur | static | PyroWave record framing | release-note claims only | needs a matching client (Nonary's moonlight-qt VRR fork, Artemis) [web] |
| **Nightjar + Rubylight** (Android client + host, 2026) | own engine (Rust), Moonlight-compatible | HEVC, AV1, PyroWave, "full chroma packed into HEVC/AV1" | SIMD packet recovery; a late packet no longer drops its frame | automatic bitrate: cuts on loss and on a growing queue | PyroWave early decode while the frame arrives; experimental beam racing (desktop) | RP6 (8 Gen 2), PyroWave 1080p60 400 Mbit/s: last packet to picture 3.0 ms median (p95 3.4 ms); HEVC decode median 0.92-1.43 ms; recvmmsg 32 packets per syscall | the closest competitor to our goals [web] |
| **Parsec** | BUD: own UDP protocol, DTLS 1.2, "TCP-like reliability", custom CC | H.264/HEVC (4:4:4 in paid tiers) [bg] | lower bitrate under loss | "ultra responsive" bitrate; detects congestion *before* queueing because it has no video buffers | not public | not published here | priorities: latency > fps > quality [web] |
| **Steam Remote Play / Link** | own UDP (27031/27036) | H.264, HEVC; **PyroWave in Steam beta since 2026-09-21** (100-500 Mbit/s, LAN-oriented; manual cap doubled 2026-10-01; mobile "coming") | skips lost frames [web, weak] | auto bitrate | not public | none | Valve adopting PyroWave validates the intra-wavelet LAN niche [web] |
| **GeForce NOW** | own RTP/UDP; L4S on by default | H.264/HEVC/AV1; "Cinematic Quality Streaming": AV1 + 10-bit 4:4:4 at up to 100 Mbit/s, capped at 60 fps | not public | L4S + delay-based [web] | not public | Click-to-pixel under 40 ms at 240 fps with Reflex (2023); "as low as 30 ms" at 360 fps 1080p (Blackwell, 2025) | Reflex on the server cuts render queueing; Cloud G-SYNC/VRR on the client. L4S gave about 24 % lower average RTT on one DOCSIS operator (NVIDIA slides) [web] |
| **Xbox Cloud, Amazon Luna** | WebRTC | H.264 (+HEVC/AV1 on some clients) [bg] | NACK/RTX + FEC | GCC-class | no | n/a | WebRTC enables FEC only after loss, which means long recovery (LADR measured a 54 ms average recovery delay on >100 ms frames) [paper] |
| **PlayStation Remote Play / chiaki-ng** | Takion: SCTP-like over UDP | H.264/HEVC | Cauchy-RS (jerasure) FEC per frame; corrupt-frame range report so the PS5 recovers (RFI-like) | client sends received/lost counts every 200 ms; the PS5 adapts | no | none | the classic loss-based CC [src: chiaki-ng `congestioncontrol.c`, `fec.c`, `streamconnection.c`] |
| **Shadow** | own UDP | H.264/HEVC/AV1 | not public | adaptive | not public | none | cloud PC, nothing new for LAN [bg] |
| **Rainway** | WebRTC-based | H.264 | WebRTC | GCC | no | n/a | consumer app discontinued [bg] |
| **Virtual Desktop** (VR) | own UDP | H.264 (up to about 500 Mbit/s), HEVC 10-bit, AV1 10-bit | not public | per user | "sliced encoding" (not confirmed in a primary source this session) | user overlays: encode 3-4 ms, network 3-4 ms, decode 3-12 ms on Quest 3 [web] | the Quest decoder is the bottleneck; high bitrate raises decode time |
| **ALVR** (VR) | own UDP/TCP sockets, shards | H.264/HEVC/AV1 | IDR on loss | adaptive: % of measured throughput, plus latency limiters for network, encoder and decoder | no | none | foveated encoding (shrinks the periphery before encode) [src: `settings.rs` `BitrateMode::Adaptive`] |
| **WiVRn** (VR, Linux) | TCP + UDP | H.264/HEVC/AV1, 10-bit, NVENC/VAAPI/Vulkan/x264 | default: any lost frame leads to an I-frame (`default_idr_handler`) | set bitrate | **frame split into independently encoded parts** (VAAPI default 3 parts: 1/8, 3/8, 4/8; groups run concurrently or sequentially) | none | NVENC via CUDA can pin the GPU in P2; fix with the `CudaNoStablePerfLimit` profile (key `0x166c5e`) [src: docs `configuration.md`, `nvenc.md`] |
| **Selkies** | WebRTC (GStreamer) | H.264 (nvh264enc etc.), VP8/9, AV1 | WebRTC | GCC | no | n/a | browser client; a useful reference for clock/stats plumbing only [bg] |
| **Looking Glass** | shared memory (KVMFR), not a network | raw frames | n/a | n/a | n/a | sub-frame | the zero-copy lower bound; irrelevant for Wi-Fi [bg] |
| **Tencent START** (research) | WebRTC-derived | H.264/HEVC | **LADR**: loss avoidance + RACK-TLP detection + opportunistic FEC, giving 0.049 % loss and 99.87 % of frames in 100 ms | **Pudica**: paced frames probe the *bandwidth utilisation ratio* instead of bandwidth. Avg/tail frame delay down 3.1x/4.9x, stalls down 10.3x, bitrate +12.1 % | no | n/a | NSDI'24 / NSDI'26 [paper] |

### 3.2 Lessons to copy

1. **Pudica: probe utilisation, not bandwidth.** Pace each frame over a known fraction of the frame interval.
   The receiver's arrival spread (first to last packet) compared with the send spread gives the bandwidth
   utilisation ratio (BUR) without overshooting the link. Multiplicative increase when BUR is low, AIMD near 1,
   fast multiplicative decrease when short-term BUR is above 1. A few payload-free probe packets in the gap
   between frames detect competing traffic. [paper] This fits a periodic frame source on Wi-Fi exactly.
2. **LADR: avoid loss first, then detect it fast, then recover.** Loss-plus-delay CC avoids congestion loss.
   RACK-style time-based loss detection reacts within a fraction of an RTT. FEC is opportunistic: sent in idle
   gaps, not as a fixed tax. [paper]
3. **Speculative loss reporting** (moonlight-common-c) and **corrupt-range reports** (PS5): tell the encoder as
   early as possible. [src]
4. **Early or block-wise decode** (Nightjar PyroWave) and **split-frame encode** (WiVRn, VD): overlap the stages.
   [src/web]
5. **Delay limiters on the decoder and encoder as CC inputs** (ALVR): a high bitrate can raise *decode* time on
   mobile SoCs (VD Quest reports, and the 70 Mbit/s envelope of the Odin low-latency decoder). [src/web]
6. **Valve shipping PyroWave** confirms there is demand for a "LAN at any bitrate" mode. Steam has no mobile
   support yet, so an Android PyroWave client would put us ahead of Steam on the Odin. [web]
7. **GFN's latency wins** come from three things: no render queue (Reflex on the host game), a short network
   path, and a VRR-like client present (G-SYNC Cloud). Lesson for us: the *host-side game queue* matters.
   Recommend that users enable Reflex or Anti-Lag 2 in games and cap the game at the stream rate with low-latency
   frame limiting. That is outside the protocol, but part of glass-to-glass.

---

## 4. Codecs

### 4.1 NVENC on Ada (4080 SUPER): what we can use

| Feature | Status | Tag |
|---|---|---|
| H.264 High (8-bit, 4:4:4 CAVLC only) | yes | [doc] |
| HEVC Main / Main10 / 4:4:4 (8- and 10-bit RExt) | yes | [doc] |
| AV1 Main 8/10-bit 4:2:0 | yes (no AV1 4:4:4 on Ada) | [doc] |
| Ultra-low-latency tuning, CBR, infinite GOP, `frameIntervalP=1`, `zeroReorderDelay` | yes | [doc] |
| Unidirectional B-frames (past refs only, "in place of P") | HEVC only | [doc] |
| Intra refresh (slice-based for H.264/HEVC, **tile-based for AV1**), `singleSliceIntraRefresh`, recovery-point SEI | yes | [doc] |
| LTR (`enableLTR`, `ltrMarkFrame`, `ltrUseFrameBitmap`, up to `NV_ENC_CAPS_NUM_MAX_LTR_FRAMES`) | yes | [doc] |
| `nvEncInvalidateRefFrames` (keyed by input timestamp) | yes | [doc] |
| `NvEncReconfigureEncoder` (bitrate, fps, resolution change without a new session) | yes, for per-frame rate updates | [doc] |
| **Split-frame encoding** (2-4 strips across NVENCs) | HEVC/AV1 only. Implicit mode only at height ≥ 2112 (HEVC) or ≥ 2048 (AV1). Forced modes (`TWO/THREE/FOUR_FORCED`) exist. Incompatible with sub-frame readback and vidmem output. "Degrades quality". An arXiv study found no added latency at 4K | [doc] [web] |
| **Sub-frame readback** (`enableSubFrameWrite`, cap `NV_ENC_CAPS_SUPPORT_SUBFRAME_READBACK`): "returns data as soon as a slice (H264/HEVC) or tile (AV1) has completed encoding". The app polls `nvEncLockBitstream(doNotWait=1)` and reads `numSlices`/`sliceOffsets` (`reportSliceOffsets` needs sync mode, which Linux has anyway) | **Documented; whether it works on Linux is unverified.** One old forum thread reports failing to read slices early | [doc: nvEncodeAPI.h 13.1] |
| Temporal filter (CUDA) | avoid: adds latency | [doc] |
| CUDA-based NVENC may hold the GPU in P2 | apply the `CudaNoStablePerfLimit` app profile (CachyOS ships one) | [src: WiVRn docs] |
| **Vulkan Video encode** (H.264/H.265/AV1 on NVIDIA) | an alternative with **explicit DPB control** and no CUDA context. Sunshine added Vulkan encode in 2026 | [web] |

Encode-time arithmetic [est]: P1 HEVC at 1055 fps per engine is 0.95 ms per 1080p frame of engine time. 1440p
is 1.78x the pixels, about 1.7 ms. Two engines can work on two independent stripes in parallel. The measured
2.3-2.9 ms host processing [brief] includes capture, colour conversion and packetisation, so about 1-1.5 ms of it
is not encode and can be optimised (zero-copy KMS to CUDA/Vulkan, CSC fused into one compute pass).

### 4.2 Sub-frame pipelining options with hardware codecs

| Option | Host | Client | Gain [est] | Risk |
|---|---|---|---|---|
| **S1: NVENC slices with sub-frame readback** (4-8 slices) | send each slice as soon as `sliceOffsets` show it | still one AU into MediaCodec (Qualcomm outputs whole pictures, 02 §3.4) | 0.5-1 ms (encode overlaps send) | Linux support for subframe readback unknown; slices are horizontal rows, the wrong axis for the panel |
| **S2: N independent column stripes**, each its own encoder session (vertical strips, e.g. 4 x 480x1080) | encode the stripes back to back or on 2 NVENCs; send each when done | N decoder instances (32 allowed), present each stripe when decoded | 1-2.5 ms with normal present; up to a frame with front-buffer beam racing (02 §7.3/7.4) | Seams: no prediction across stripe edges (+3-8 % bitrate). N sessions; CBR per stripe. The panel scans along landscape columns, so **stripes must be vertical** |
| **S3: AV1 tiles + tile groups** | tiles in columns, sub-frame readback per tile | AV1 decoder still whole-frame | same as S1, right axis | same unknowns as S1 |
| **S4: PyroWave** | encode is about 0.1-0.25 ms on desktop, packetise per 32x32 block | push packets as they arrive; decode at any time (missing blocks are zero) | the transmit/decode overlap is native | bitrate (§4.6) |

Recommendation: build **S2** as the primary sub-frame mechanism, because it works with stock MediaCodec and puts
the split on the right axis for the panel. Spike **S1/S3** on Linux early: one afternoon to query the cap and try
polling. If it works, S1/S3 is the cheaper way to get the encode/send overlap.

### 4.3 Loss recovery: ACK-based reference selection

On this LAN the RTT over Wi-Fi is about 2-5 ms, which is **less than one frame period at 120 fps (8.33 ms)**
[est; measure]. So when frame *n+1* is encoded, the host normally already knows whether frame *n* arrived. The
scheme:

1. The client ACKs every frame (or stripe) the moment it is fully received, in a tiny unreliable packet that is
   repeated in the next few packets.
2. The encoder keeps the last K reconstructed frames as references: LTR slots via `ltrMarkFrame` and
   `ltrUseFrameBitmap`, or an explicit DPB with Vulkan Video.
3. Each new frame predicts **only from the newest ACKed frame**. In steady state that is frame *n*, so there is
   no compression cost. When frame *n* is lost or late, frame *n+1* predicts from *n-1*. The client then shows
   one repeated frame and never sees corruption or an IDR.
4. Recovery cost: one frame with a slightly older reference (a few % larger), instead of an IDR that is 3-10x
   larger.

This is better than both intra-refresh (a constant compression tax and a visible "crawl" at low bitrate, as
PyroWave's author notes) and RFI-then-IDR. It needs direct NVENC or Vulkan Video control, **not FFmpeg**.
Fallbacks: if the ACK is missing for more than K frames, send an IDR. At session start, start with an IDR.
Combined with small FEC per stripe (§5.2), most losses are repaired with no visible effect at all.

### 4.4 Client decoder constraints (from 02, summarised)

- HEVC Main10 and AV1 Main10 with HDR10 static metadata, up to 1080p at 240 fps. No 4:4:4. 32 instances.
  `.low_latency` instances declare 1-70 Mbit/s (advisory; must be tested at 100-200 Mbit/s).
- **4:4:4 without 4:4:4 decode.** Use the RDP AVC444 approach: two 4:2:0 streams, where stream 1 is normal YUV
  4:2:0 and stream 2 carries the missing chroma samples packed as luma. Decode both (two instances in parallel)
  and recombine in one shader pass. Expect about +30-60 % bitrate and the same latency if both decoders run in
  parallel [est]. Nightjar already ships "full chroma packed into HEVC/AV1" [web]. This is worth it for desktop
  and text, and low priority for games on a 6" panel.

### 4.5 Other codecs: can any of them help?

| Codec | Verdict | Why |
|---|---|---|
| **VVC/H.266** | **No** | No NVENC VVC on Ada, no hardware VVC decode on 8 Gen 2. Qualcomm's own software VVC with GPU loop filter reaches 4K60 on 8 Gen 2 as a *playback* demo, which is far from 1-2 ms low-latency decode [web] |
| **LCEVC** (MPEG-5 Part 2) | **No (for now)** | Its value is at *low* bitrates over constrained links. We have hundreds of Mbit/s. It adds a decode pass, and the enhancement layer only pays off where the base codec is starved [bg] |
| **JPEG XS** | **No (licensing and tooling), conceptually yes** | The mezzanine standard for exactly our niche: latency configurable from 30 lines to one frame, visually lossless at about 6:1 to 12:1 (about 3 bpp). Commercial CUDA SDKs exist (intoPIX FastTicoXS, MainConcept), but there is no open Adreno decoder and there are patent and licence costs. At 1080p120 4:2:0 (3 Gbit/s raw), 10:1 is about 300 Mbit/s: the same ballpark as PyroWave, which is free [web] |
| **HTJ2K** (JPEG 2000 Part 15) | **Research input** | The "proper entropy coder" PyroWave's author points to. A block coder that is much faster than classic J2K. nvJPEG2000 decodes HTJ2K on NVIDIA. Could cut PyroWave-like bitrate by an estimated 20-35 % [est, unverified] at extra decode cost on Adreno |
| **PyroWave** | **Yes, as Mode B** | MIT. Intra-only CDF 9/7 DWT, 32x32 blocks coded in isolation, exact single-pass rate control (lands about 10-20 bytes under target), raw bit-plane coding. Encode 0.08-0.25 ms and decode under 0.1 ms on desktop. Has an Android build and a **fragment-shader iDWT path for weak-compute mobile GPUs**, a `push_packet`/`decode_is_ready(allow_partial)` API, and `compute_num_critical_packets` for priority FEC on the LL band [src] |
| **Hardware HEVC/AV1** | **Yes, as Mode A** | 3-5x lower bitrate at equal quality, mature decode on Adreno, HDR10 |

### 4.6 Custom GPU codec (CUDA/Vulkan encode on 4080, Vulkan compute decode on Adreno 740): feasibility

**Bitrate needed.** Raw 1080p120 4:2:0 8-bit is 2.99 Gbit/s and 1440p120 is 5.3 Gbit/s. PyroWave's objective
study gives about 125-300 Mbit/s at 60 fps for "good" quality at viewing distance H=2 (distance over picture
height). 4:4:4 costs +15-20 %. **Rate scales linearly with fps for an intra codec**, so at 120 fps the figure is
about 250-600 Mbit/s [src: `eval-results/*.md`]. A 6" handheld at about 35 cm is roughly **H ≈ 4.5**, and the
PyroWave curves fall off sharply with H. A reasonable *starting guess* for the Odin is **1080p120 at about
200-300 Mbit/s** for "imperceptible to perceptible but not annoying" [est; must be checked by eye on the device].

**Air time per frame** on today's link (about 550 Mbit/s goodput assumed [est]; 6 GHz or Ethernet as noted):

| Stream @1080p120 | Bytes/frame | Wi-Fi 5 GHz now (~550 Mbit/s) | Good 6 GHz 160 MHz (~1.1 Gbit/s) [est] | 1 GbE (USB-C dongle) | 2.5 GbE |
|---|---|---|---|---|---|
| HEVC 60 Mbit/s | 62 KB | 0.9 ms | 0.45 ms | 0.53 ms | 0.2 ms |
| HEVC 100 Mbit/s | 104 KB | 1.5 ms | 0.76 ms | 0.89 ms | 0.36 ms |
| HEVC 150 Mbit/s | 156 KB | 2.3 ms | 1.1 ms | 1.3 ms | 0.53 ms |
| PyroWave 250 Mbit/s | 260 KB | 3.8 ms | 1.9 ms | 2.2 ms | 0.89 ms |
| PyroWave 400 Mbit/s | 417 KB | 6.1 ms | 3.0 ms | 3.5 ms | 1.4 ms |

(Add the FEC share. The 1080p60 Nightjar desktop measurement, "a whole frame takes 6.5 ms on the wire" at
399 Mbit/s on 1 GbE, matches this arithmetic.) [web]

**Decode compute on Adreno 740** [est]:
- A 5-level 9/7 iDWT plus dequantisation and bit-plane unpack on 3.1 M samples is about 0.1-0.2 GFLOP and about
  50-100 MB of memory traffic per frame. At about 50 GB/s effective LPDDR5X, that is about 1-2 ms and 15-25 % of
  the GPU's frame budget at 120 fps (power and thermals on a handheld).
- The measured last-packet-to-picture time is 3.0-3.8 ms on a Retroid Pocket 6 (same SoC) at 1080p60. Hardware
  HEVC decodes in 0.8-1.9 ms.
- So **on this client, an intra GPU codec does not decode faster than the hardware decoder**. Its advantages are
  elsewhere:
  - Encode is 5-10x faster: about 0.2 ms against about 1-1.5 ms.
  - Decode overlaps with arrival, block by block.
  - Frame size is exactly constant, so there are no size spikes.
  - Loss shows as a local blur, never an IDR.
  - 4:4:4 and HDR come for free.

**End-to-end comparison, 1080p120, capture to decoded picture** [est]:

| | Mode A: HEVC 100 Mbit/s, 4 stripes | Mode B: PyroWave 250 Mbit/s |
|---|---|---|
| Encode until the first unit can be sent | ~0.3 ms (first stripe) | ~0.2 ms (whole frame) |
| Air time, 5 GHz now | 1.5 ms (overlaps the remaining stripe encodes) | 3.8 ms |
| Air time, 2.5 GbE | 0.4 ms | 0.9 ms |
| Decode tail after the last byte | ~0.4-0.5 ms (last stripe) | ~1-1.5 ms (final blocks + iDWT) [est from Nightjar] |
| **Total, Wi-Fi 5 GHz now** | **≈ 2.5-3 ms** | **≈ 5-5.5 ms** |
| **Total, 2.5 GbE** | ≈ 1.5-2 ms | ≈ 2-2.5 ms |
| Loss behaviour | 1 repeated frame (ACK-ref) or repaired by FEC | local blur in one frame |
| Quality per bit | much better | worse, but no temporal artefacts |

**Verdict.**
- On the Odin over Wi-Fi, a well-pipelined hardware codec **wins on latency and on quality**. PyroWave wins only
  on robustness (loss leaves local blur, no IDR or repeated frame) and simplicity, and its latency advantage
  appears on very fast links, such as a USB-C 2.5 GbE adapter or excellent 6 GHz.
- A *from-scratch* custom codec would need to beat PyroWave's rate/quality while keeping its speed. That is a
  multi-month research project with uncertain payoff. **Not phase 2.**
- Phase-3 research items, in order:
  1. **Skip-block replenishment** for PyroWave: unchanged 32x32 blocks are not sent and the client keeps the
     previous block. This gives huge savings on static UI and some on gameplay, and loss stays local.
  2. **Entropy coding in the style of HTJ2K** on bit-planes.
  3. **Priority FEC** for the LL band, using the existing `compute_num_critical_packets` API.

### 4.7 Recommended encoder configurations (Mode A)

- **HEVC Main10** (or AV1 Main10), P1 (try P2/P3 at 1080p if the encode budget allows; P3 HEVC is about 2 ms at
  1080p), `NV_ENC_TUNING_INFO_ULTRA_LOW_LATENCY`, CBR. Set the VBV to **exactly one frame**, then cap the
  per-frame size at the stripe's air-time budget. `gopLength=INFINITE`, `frameIntervalP=1`, `zeroReorderDelay=1`.
  AQ: spatial on, temporal off. No temporal filter, no lookahead. Multipass: quarter-resolution two-pass only if
  the encode budget allows (adds about 0.2-0.4 ms) [est].
- **Reference control**: LTR slots in rotation with ACK-based reference selection (§4.3). `maxNumRefFrames` ≥ 4.
- **No intra refresh** in steady state. Intra refresh is the fallback if explicit reference control turns out to
  be unreliable on Linux.
- **Stripes**: 4 vertical stripes at 1080p, aligned to multiples of 64 px for AV1 or 32 px for HEVC CTUs. Each
  stripe is its own session (or `splitEncodeMode` is off). Repeat VPS/SPS/PPS only on IDR. Spike: 1 vs 2 vs 4 vs
  8 stripes, measuring bitrate overhead and latency.
- **Bitrate**: start at 80-120 Mbit/s at 1080p120 (well inside the Wi-Fi budget), let the CC move it within
  limits, and measure decode time against bitrate on the `.low_latency` instance.
- **HDR**: PQ BT.2020 10-bit, with metadata matched to the panel's 420 nits (02 §6).
- **Vulkan Video vs direct NVENC**: start with direct NVENC (LTR, `nvEncInvalidateRefFrames`,
  `NvEncReconfigureEncoder`, possible subframe readback). Prototype Vulkan Video encode in parallel: it avoids
  CUDA and P2, fits a KMS dmabuf → Vulkan → encode chain, and gives full DPB control.

---

## 5. Transport

### 5.1 Packetisation and I/O

- **UDP payload up to 1472 B** (MTU 1500, IPv4). Do not use jumbo frames: the AP bridges at 1500. Larger packets
  mean fewer interrupts on Android. At 400 Mbit/s that is about 36 k packets/s, fine with `recvmmsg` batching
  (Nightjar receives 32 per syscall; Moonlight reads one at a time [bg]).
- **Header**, about 24 B: session/flags, frame ID, stripe/slice ID, unit index and count, FEC block info, send
  timestamp (host µs, for one-way-delay trend), sequence number (32-bit, no wrap issues). Encrypt with AES-GCM
  with a 16 B tag and a counter IV.
- **Host send.** Use UDP GSO (`UDP_SEGMENT`, up to 64 segments per `sendmsg`), `fq` qdisc with
  `SO_MAX_PACING_RATE` set per frame from the CC, or `SO_TXTIME` + `etf` for exact departure times. That gives
  sub-100 µs pacing precision without busy waiting. Mark DSCP AF41/CS4 (WMM video) for video.
- **Client receive.** Use a dedicated thread with SCHED_FIFO if allowed (otherwise ADPF hints), `recvmmsg`, and
  zero-copy into decoder input buffers or GPU-visible buffers.

### 5.2 FEC

| Scheme | Fit | Notes |
|---|---|---|
| RS over GF(2^8) (moonlight's `rs.c`, cm256, ISA-L) | **best for per-stripe blocks of ≤ 255 packets** | MDS (any k of n recover). SIMD encode and decode at several GB/s. A 100 KB frame in 4 stripes is about 18 packets per stripe |
| Leopard-RS (GF(2^16), O(n log n)) | when one block must cover a whole large frame (PyroWave 400 KB ≈ 290 packets) | removes the 255-shard and 4-block limits |
| Wirehair / RaptorQ (fountain) | not needed | Near-MDS, O(n). Shines for large blocks and broadcast. RaptorQ has IPR declarations and more CPU [bg] |
| Interleaving across frames | **no** | adds a frame of delay |
| Retransmission (NACK) | **yes, as a second chance** | With RTT 2-5 ms and stripes arriving over several ms, a NACK for an early stripe can be repaired before the frame's display deadline. Use time-based detection in the RACK style: report a hole once a later packet arrives more than about 0.5 ms after the expected time |

**Policy.**
- Systematic FEC per stripe: send data packets as soon as encoded, parity right after the stripe.
- Adaptive parity count from the measured loss pattern: start at about 5 %, at least 1 parity per stripe, and up
  to 20-30 % while losses are bursty.
- Send priority FEC on the critical units: the PyroWave LL band, and the slice/stripe headers of
  hardware-codec frames.
- With ACK-based references, FEC only needs to make *most* frames whole. Rare misses cost one repeated frame, not
  an IDR storm.
- Wi-Fi losses are mostly bursts: MAC retries exhausted under interference, or AP queue overflow from our own
  bursts. Pacing plus CC removes the second kind. FEC plus ACK-ref handles the first.

### 5.3 Congestion control for a frame source on Wi-Fi

Candidates:
- **GCC** (WebRTC): a trendline delay-gradient filter. Proven, but tuned for the internet with roughly 100 ms
  reaction times and queues of tens of ms.
- **SCReAM v2**: a self-clocked window, LEDBAT-style queue delay, L4S support. An IETF draft, aimed at XR and
  remote control.
- **L4S**: needs ECN marking at the bottleneck. Our AP almost certainly does not mark (no L4S in consumer Wi-Fi
  APs here [bg]), so there is nothing to gain on this LAN today. Keep the code path (ECT(1) plus scalable
  response) for internet streaming later.
- **BBR**: bulk-transfer oriented, probes by overshooting. Not suitable.
- **Pudica**: designed for exactly this (a paced periodic frame source, near-zero queue). **Base our CC on it.**

Proposed **swagstream frame-train CC (SFT-CC)**:

1. **Pace each frame or stripe** at rate R = α·C_est. Start α = 1.2 for probing, giving a send spread T_s.
2. **The receiver measures** the receive spread T_r (first to last packet of the train, ignoring parity-only
   tails), the one-way-delay *trend* of the last packet (host send timestamps, no absolute sync needed), losses
   and late packets. It sends feedback every frame (about 8 ms), piggybacked on ACKs.
3. **Capacity** C_est = bytes / T_r when T_r > T_s, meaning the bottleneck stretched the train. The utilisation
   ratio is BUR = T_r / (frame interval).
4. **Rate update per frame** (encoder target and pacing rate together):
   - When BUR is low and the delay trend is flat: multiplicative increase of about 5 % per frame up to the user
     cap.
   - When the delay trend is rising or queue delay exceeds 1 ms: multiplicative decrease toward 0.85·C_est.
   - On loss with a rising delay (congestion): cut to 0.7·C_est.
   - On loss with a flat delay (interference): do **not** cut. Raise FEC instead.
5. **Decoder and encoder limiters** (ALVR idea): if the client's decode time or host encode time rises above
   budget, cap the bitrate even if the network could carry more.
6. **Frame-size cap**: the next frame's size limit is C_est × (air-time budget). The budget is about 40-50 % of
   the frame interval, so a frame never needs more than about half a frame period of air time.

PyroWave's exact per-frame rate control makes the cap trivial. NVENC gets it through `NvEncReconfigureEncoder`
(bitrate change without IDR) plus the one-frame VBV.

### 5.4 Wi-Fi realities for this link

- **Downlink air time.** Each AP transmission is an A-MPDU (HE: up to 256 MPDUs, about 5.4 ms PPDU max). A 100 KB
  frame fits in 1-2 TXOPs. Bursting is efficient on air but builds AP queue. Pacing at about the link rate gives
  the **same last-packet time** as a burst while keeping the queue near empty [est].
- **Uplink input contention.** The Odin's tiny input packets must win channel access while the AP is sending our
  big video A-MPDUs. That can add 0.5-3 ms of input jitter [est]. Fixes:
  - Mark input DSCP EF/CS6 so it maps to WMM AC_VO, which has a shorter AIFS and CW.
  - Keep video TXOPs short by pacing, without burst-sending a 400 KB frame.
  - Send each input state twice, about 1 ms apart, so a lost packet costs at most about 1 ms.
- **Client power save.** Without the `WIFI_MODE_FULL_LOW_LATENCY` lock, the client sleeps between beacons, which
  adds up to about 100 ms on the uplink. The lock is honoured only in the foreground with the screen on, which
  is fine while streaming. The framework disables 802.11 power save and the driver may tune scan/roam. Also
  **disable background scanning** while streaming where the API allows. 02 §1.6 reports earlier 0.1-2.7 s stalls
  from AP hopping, so pin the BSSID if possible.
- **Band choice.** Measure both 5 GHz and 6 GHz at the play position:
  - 6 GHz has no legacy devices and less contention, but the signal was weaker here today (-67 to -82 dBm vs
    -55 dBm on 5 GHz).
  - Required link margin for Mode A: keep video at or under about 25 % of RX PHY, about 200 Mbit/s at 864 PHY.
  - For Mode B: at or under about 50 %.
- **Wi-Fi 7 / MLO**: not available (11ax AP; Android 13 has no MLO API). A Wi-Fi 7 AP later could cut tail
  latency through MLO and 320 MHz, but that is not a design dependency.
- **AP queue management.** Unknown for the TP-Link (airtime fairness and FQ-CoDel are not controllable). Our CC
  keeps our own queue small regardless.
- **Host side**: wired, so not the bottleneck. Do not run the host on Wi-Fi.

### 5.5 QUIC / WebRTC?

- **WebRTC.** We would inherit a jitter buffer (playout-delay 0 helps), frame-level assembly, NACK/RTX, FlexFEC,
  GCC and SDP. It is heavy, slow to adapt to our stripe/ACK-ref design, and needs libwebrtc on Android. **No.**
- **QUIC with datagrams** (RFC 9221) gives encryption, handshake, connection migration and a reliable control
  stream. But its CC applies to datagrams in most stacks, the packet overhead is about 30-40 B, and crypto runs
  per packet in user space. **Use QUIC (or a simple TLS/TCP channel) for the control plane only:** pairing,
  capabilities, settings, clipboard, file transfer. **The media plane is custom UDP with SFT-CC.**
- **Pairing and keys**: a PIN pairing like Moonlight's that derives a long-term key. Each session derives
  AES-GCM keys for media and input with HKDF. The GameStream PIN and certificate flow is not needed.

### 5.6 Clock synchronisation (host ↔ client)

- **NTP-style four-timestamp exchange** on the media socket, so it uses the same Wi-Fi path:
  - Run it about 20 times per second during streaming (it piggybacks on ACKs).
  - Keep samples whose RTT is within the lowest 10 %; the min-RTT filter removes queueing asymmetry.
  - Fit offset and drift with a linear regression over a sliding 10-30 s window.
  - Use `CLOCK_MONOTONIC_RAW`/`CLOCK_BOOTTIME` on the host and `SystemClock.elapsedRealtimeNanos` /
    `CLOCK_BOOTTIME` on the client.
  - Expected accuracy is about ±0.1-0.3 ms on a quiet Wi-Fi link [est]. The residual Wi-Fi uplink/downlink
    asymmetry is the error floor. Check it by swapping roles and with the single-clock loop in §7.
- **Uses**: per-stage latency breakdown, pacing phase alignment (host capture phase against the client's TE/vsync),
  and one-way delay for CC sanity checks. CC needs only the *trend*, not the offset.
- **Phase alignment** (the biggest win beyond codecs) [est]:
  - The client reports its panel TE/vsync timestamps.
  - The host knows its capture times.
  - The host then shifts *when it encodes and sends* so the frame (or stripe) lands just before the client's
    present deadline. One approach is a custom EDID timing tuned so the dummy-plug refresh matches the panel's
    measured 120.00001 Hz, with capture phase chosen from the client feedback.
  - This removes the random 0-8.3 ms wait for the client's vsync (4.2 ms on average). The pacing results from
    earlier sessions (balanced slot pacing) are the client side of the same problem.

### 5.7 Input path

- Gamepad: poll as fast as Android delivers. Call `View.requestUnbufferedDispatch(InputDevice.SOURCE_JOYSTICK |
  SOURCE_GAMEPAD)` to stop vsync batching of axis events [bg] (see 02 §8.2). Send **full state snapshots** on any
  change plus a 2-4 ms keepalive, unreliably, each packet carrying the last 2-3 states. On the host, inject
  through uinput with no reliable channel in the path.
- Haptics and rumble from host to client: unreliable, latest state wins.

---

## 6. Latency budget, 1080p120, Wi-Fi 5 GHz (today's link)

"Capture" is the KMS capture of the flipped frame on the dummy plug. Game render queue and compositor time before
the flip are *not* included; use Reflex or Anti-Lag in games and direct scanout on the host to minimise them.
Photon time is at the centre of the screen.

| Stage | Moonlight-class today (HEVC, Vibepollo/KMS) | swagstream Mode A (4 stripes, whole-frame present) | swagstream Mode A + front-buffer beam racing | Tag |
|---|---|---|---|---|
| Capture + CSC | ~0.5-1 ms (part of the 2.3-2.9 ms host time) | 0.3-0.5 ms (fused CSC) | same | [brief]/[est] |
| Encode (to first sendable unit) | ~1.5-2 ms (whole frame) | ~0.3-0.4 ms | same | [est] |
| FEC + packetise | 0.1-0.3 ms (whole frame) | ~0.05 ms per stripe | same | [est] |
| Air time + AP queue | ~1.8 ms (100 KB × 1.2 FEC at 550 Mbit/s, burst) + 0.5-1.5 ms access | ~1.5 ms, overlapping encode; 0.5-1 ms access | same | [est] |
| Reassembly wait | entire frame + all FEC blocks | per stripe | per stripe | [src]/[est] |
| Decode | 0.8-1.9 ms (whole frame) | ~0.4-0.5 ms tail (last stripe) | same | 02/[est] |
| Wait for present/latch | 0-8.3 ms (avg ~4.2) + SF pipeline ≥ 1.24 refreshes (~10.3 ms latch-to-present, 02) | phase-aligned: ~1-2 ms margin + SF pipeline (~10 ms) | **front buffer: no SF latch**; ~0.5-1 ms margin before the scan reaches the stripe | 02/[est] |
| Scanout to screen centre | ~3.3 ms (half of the 6.5 ms transfer) | same | **hidden** (the stripe is written just ahead of the scan) | 02 |
| **Total, p50** | **≈ 17-22 ms** | **≈ 11-13 ms** (wins are capture/encode/decode pipelining and phase alignment; the SF pipeline remains) | **≈ 6-8 ms** | [est] |
| p99 driver | IDR after loss, Wi-Fi retries, vsync beat | ACK-ref (one repeated frame), CC | same | [est] |

Notes:
- The SurfaceFlinger pipeline (02 §1.3: app duration 13.67 ms, SF duration 10.33 ms at 120 Hz) is the **single
  largest remaining term** for the normal Android present path. That is why 02's front-buffer spike is the
  experiment with the most upside. Transport and codec work can win about 5-8 ms; the display path can win about
  another 5-10 ms.
- Input direction, client to host: about 1-3 ms over Wi-Fi with the low-latency lock and WMM voice, plus up to one
  game frame of sampling delay on the host [est]. Report this separately from the video path.

---

## 7. Measuring end-to-end latency (the harness that proves we win)

### 7.1 Principles

- **Main metric: input-to-photon (click-to-pixel)**, the same one GFN quotes. Secondary: capture-to-photon
  (video only) and the per-stage breakdown.
- Report p50/p95/p99, late or dropped frames per minute, and bitrate, with ≥ 200 trials per configuration. Use
  the same game scene or probe app, and the same network conditions: idle, iperf3 cross-traffic from another
  Wi-Fi client, and 1 % / 5 % injected loss via `tc netem` on the host egress (or a Linux bridge).
- **OLED rule** (BRIEF): the probe pattern always moves, for example a slowly scrolling gradient behind the
  markers, which also exercises the codec. Run at reduced brightness when panel timing is not the subject. Keep
  each run under 2-3 minutes, put the screen to sleep (`input keyevent KEYCODE_SLEEP`) afterwards, and never
  leave a static test card up.

### 7.2 Tier 1: white-box, our stack (built into host and client)

- **Frame identity in the pixels.** The host probe app (Vulkan, fullscreen on the dummy plug) draws:
  - a 32-bit frame counter as a 2 x 16 grid of 16x16 px black/white cells in one corner (survives any codec at
    sane bitrates);
  - an input marker cell that toggles when the app *reads* the input;
  - moving background content.
- **Stage timestamps**, logged per frame ID and stripe and joined later:

| Side | Timestamps |
|---|---|
| Host | DRM page-flip event (`drmHandleEvent` timestamp) · capture done · encode start and end per stripe · first and last packet sent · input packet received · uinput injected |
| Client | first and last packet received per stripe · decode queued and done (`OnFrameRenderedListener`/fences) · present submitted · **actual present** (present fence / `ASurfaceTransaction_OnComplete` / `VK_GOOGLE_display_timing` / `dumpsys SurfaceFlinger --latency` as a fallback) · panel TE |

- **Clock sync** as in §5.6 maps everything onto one time base, with offset uncertainty reported next to each
  result.
- **Single-clock loop (sync-free check).**
  1. The client injects a synthetic input at client time T0 through the same input path the real gamepad uses.
  2. The probe app toggles the marker on the next frame.
  3. The client checks the marker cell in each decoded frame with a tiny GPU readback (a 32x32 region, which
     costs microseconds) and timestamps the first frame showing it (T_dec).
  4. That frame's present fence gives T_present. Add the panel scan offset for the marker's position
     (≈ 6.5 ms × x/width for landscape column scan) to get T_photon.
  5. T_photon − T0 is input-to-photon on **one clock**. The clock-synced stage breakdown must add up to it; if it
     does not, the sync is wrong.

### 7.3 Tier 2: black-box, for comparing other clients (Moonlight, Artemis, Nightjar, Steam Link, GFN)

- **Button box with an LED.** A Raspberry Pi Pico (or any RP2040) acts as a USB HID gamepad plugged into the
  Odin. Every 400-700 ms (random) it "presses A" and lights an LED in the camera's field of view in the same
  microsecond.
- **The host probe app** (or any game with an instant flash on A) toggles a large high-contrast area.
- **A 240 fps camera** (any modern phone's slow-motion mode) films the LED and the Odin screen together.
  Analysis: an OpenCV script finds the LED-on frame and the first frame where the flash region changes. Each
  sample has a resolution of ±2 ms, but with 200+ samples at random phase the *mean* is accurate to sub-ms, and
  the distribution shows the jitter. This measures true glass-to-glass for **any** client with no cooperation
  from it.
- **Optional upgrade**: a photodiode on the Pico ADC, positioned over the flash area (LDAT-style), gives µs
  resolution. Not needed for the comparison, but useful to calibrate the camera method once.
- **Video-only cross-check**: put the host's reference monitor (DP-2) running the same probe app in the camera
  frame too. Video latency is then Odin flash minus monitor flash, plus the monitor's own known latency.
- **Software-only proxies** when no camera is available, such as `dumpsys SurfaceFlinger --latency` on the
  client app's layer correlated with host flip times through clock sync. Only good for our own app or with
  care, and not black-box-grade.

### 7.4 Quality measurement (the other half of "beat them")

- Record the decoded output on the client (GPU readback of full frames into a ring buffer during short test runs,
  or the encoder's reconstructed frames on the host, which equal the decoder output when there is no loss) and
  compare against the captured source frames, aligned by frame counter. Metrics: **VMAF (NEG mode)**, PSNR-Y,
  SSIM, plus PyroWave's **PSNR-HVS-M-H** with H set to the handheld viewing distance (about 4-5). Compare at
  *equal air-time budget* (same Mbit/s), not equal settings.
- Under loss: count frames with visible corruption, IDR count, and freeze duration (repeated frames).

### 7.5 Acceptance targets (proposed)

Mode A at 1080p120, on today's Wi-Fi with no cross-traffic, must beat the best competitor client measured with
the same harness on **both**:
1. input-to-photon p50 **and** p99;
2. VMAF at equal bitrate.

Also: zero IDRs during a 5-minute run with 1 % random loss, and fewer than 1 repeated frame per 1000.

---

## 8. Ranked recommendations for the architecture

| Rank | Recommendation | Expected gain | Effort | Confidence |
|---|---|---|---|---|
| 1 | **Own UDP media protocol** with per-stripe units, AES-GCM, 32-bit sequence numbers, a send timestamp per packet, versioned capability negotiation | enables everything below | M | high |
| 2 | **Direct NVENC (later also Vulkan Video) with ACK-based reference selection**; no FFmpeg on the host; no IDR on loss | removes IDR storms; p99 drops sharply; better quality after loss | M | high (needs a Linux LTR test) |
| 3 | **SFT-CC (Pudica-style) + kernel pacing + adaptive per-stripe FEC + RACK-style NACK** | no queueing, no hand-tuned bitrate, about 20 % airtime back from fixed FEC | M-L | medium-high |
| 4 | **Phase alignment** of host capture/send to client TE/vsync, via clock sync and an EDID tuned to 120.00001 Hz | up to −4 ms average, less jitter | M | medium |
| 5 | **Vertical stripe pipelining (S2)**, 4 stripes, N decoder instances | −1.5 to −2.5 ms; prerequisite for beam racing | M | medium (seam bitrate to measure) |
| 6 | **Front-buffer beam racing** on the client (02 §7.3), fed by stripes | −5 to −10 ms (the largest single term) | L, risky | low-medium (HWC behaviour unknown) |
| 7 | **Unreliable redundant input with DSCP EF + low-latency Wi-Fi lock + no scans/roams** | lower input p99 | S | high |
| 8 | **Mode B: PyroWave** (Android decoder in fragment path, early block decode, LL-band priority FEC), selected automatically when the measured capacity is ≥ 2.5x the PyroWave rate (Ethernet adapter, strong 6 GHz) | best loss behaviour; lowest latency on fast links; 4:4:4/HDR | M (library exists) | high that it works; low that it beats Mode A on today's Wi-Fi |
| 9 | Subframe readback spike (S1/S3) on Linux | −0.5 to −1 ms if it works; simpler than S2 | S (one-day spike) | unknown |
| 10 | 4:4:4 via AVC444-style packing (Mode A) | text and UI clarity | M | medium |
| 11 | Research: PyroWave skip-block replenishment, HTJ2K-style entropy coding | bitrate −20 to −50 % in Mode B (static content gains most) | L | low-medium |
| Not | VVC, LCEVC, JPEG XS, WebRTC media plane, BBR, a from-scratch codec | — | — | — |

---

## 9. Risks and open questions (with the first experiment for each)

| Risk / unknown | Why it matters | First experiment |
|---|---|---|
| NVENC LTR / explicit reference control on Linux (sync mode) behaves as documented | §4.3 depends on it | Small CLI: encode 300 frames with simulated loss and ACK-ref, decode on the Odin, check for zero corruption |
| `NV_ENC_CAPS_SUPPORT_SUBFRAME_READBACK` on Linux | decides S1/S3 vs S2 | Query the cap; poll `nvEncLockBitstream(doNotWait)` and log slice arrival times |
| Qualcomm `.low_latency` decoder above 70 Mbit/s | the decode-time cliff | Bitrate sweep 40-200 Mbit/s, decode-time histogram |
| Seam overhead and decode cost of 4-8 stripe instances | S2 viability | Encode a test clip as 1/2/4/8 column stripes at equal quality; measure size and parallel decode time |
| Real Wi-Fi goodput and its variance at the play position, on 5 vs 6 GHz | every budget in §4.6/§6 | iperf3 UDP at 200/400/600 Mbit/s for 60 s each; record loss bursts and one-way-delay histograms |
| Uplink input jitter under a heavy downlink | input p99 | Ping-like input echo test with and without 300 Mbit/s video, with DSCP EF on and off |
| PyroWave decode cost and power on Adreno 740 at 1080p120 (fragment vs compute path) | Mode B viability and thermals | Build pyrowave-viewer for Android; bench 1080p 4:2:0 at 120 fps for 2 min with moving content, then screen off |
| Front-buffer / shared presentable image keeping a DEVICE overlay on this SF/HWC | the largest latency win | 02 §7.3 spike |
| AP buffer size and drop behaviour with 1 Gbit/s bursts | pacing parameters | Send bursts of 50-400 KB at line rate vs paced; record loss and arrival spread |
| Clock-sync accuracy over Wi-Fi | breakdown validity | Compare the single-clock loop against the sum of synced stages over 1000 trials |

---

## 10. Sources

Source code (read at the snapshots listed at the top):
- moonlight-common-c: `src/Video.h`, `src/RtpVideoQueue.c`, `src/VideoDepacketizer.c`, `src/SdpGenerator.c`,
  `src/Connection.c`, `src/ControlStream.c`, `src/InputStream.c`, `src/Limelight.h`, `src/Limelight-internal.h`,
  `src/RtpAudioQueue.h`, `src/RtspConnection.c`. https://github.com/moonlight-stream/moonlight-common-c
- Sunshine: `src/stream.cpp` (FEC, pacing, control handlers), `src/video.cpp` (encoder tables, Linux NVENC flags,
  RFI fallback), `src/nvenc/nvenc_base.cpp`, `src/rtsp.cpp`, `src/config.cpp`.
  https://github.com/LizardByte/Sunshine
- PyroWave: `README.md`, `bitstream/bitstream.md`, `pyrowave.h`, `eval-results/bitrate-evaluation.md`,
  `eval-results/objective-bitrate-evaluation.md`, `LICENSE` (MIT). https://github.com/Themaister/pyrowave
- WiVRn: `docs/configuration.md`, `docs/nvenc.md`, `server/encoder/video_encoder*.cpp`, `idr_handler.h`.
  https://github.com/WiVRn/WiVRn
- ALVR: `alvr/session/src/settings.rs`, `alvr/sockets/src/tcp.rs`. https://github.com/alvr-org/ALVR
- chiaki-ng: `lib/src/congestioncontrol.c`, `lib/src/fec.c`, `lib/src/frameprocessor.c`,
  `lib/src/streamconnection.c`. https://github.com/streetpea/chiaki-ng
- NVENC header `nvEncodeAPI.h` 13.1 (ffnvcodec): `enableSubFrameWrite`, `reportSliceOffsets`,
  `NV_ENC_LOCK_BITSTREAM`, `splitEncodeMode`.

Documentation and papers:
- [NVENC Video Encoder API Programming Guide 13.0](https://docs.nvidia.com/video-technologies/video-codec-sdk/13.0/nvenc-video-encoder-api-prog-guide/index.html)
- [NVENC Application Note 13.0 (performance tables)](https://docs.nvidia.com/video-technologies/video-codec-sdk/13.0/nvenc-application-note/index.html)
- [Pudica: Toward Near-Zero Queuing Delay in Congestion Control for Cloud Gaming, NSDI'24](https://www.usenix.org/system/files/nsdi24-wang-shibo.pdf)
- [From Source to Solution: Tackling Packet Losses in Large-scale Cloud Gaming (LADR), NSDI'26](https://www.usenix.org/system/files/nsdi26-wang-jing.pdf)
- [SCReAMv2 Internet-Draft](https://datatracker.ietf.org/doc/draft-ietf-ccwg-rfc8298bis-screamv2/)
- [BBR Internet-Draft](https://www.ietf.org/archive/id/draft-ietf-ccwg-bbr-07.html)
- [Android Wi-Fi low-latency mode (AOSP)](https://source.android.com/docs/core/connect/wifi-low-latency)
- [Split-frame encoding evaluation (arXiv 2511.18687)](https://arxiv.org/pdf/2511.18687v1)

Competitors and secondary coverage:
- [Parsec: A networking protocol built for the lowest latency interactive game streaming](https://parsec.app/blog/a-networking-protocol-built-for-the-lowest-latency-interactive-game-streaming-1fd5a03a6007)
- [Parsec support: Overview (BUD)](https://support.parsec.app/hc/en-us/articles/32361354307348-Overview)
- [PyroWave blog post (Themaister, June 2025)](https://themaister.net/blog/2025/06/)
- [GamingOnLinux: Steam beta adds experimental PyroWave codec](https://www.gamingonlinux.com/2026/09/steam-beta-adds-experimental-new-pyrowave-video-codec-for-remote-play/page=1/)
- [Phoronix: Valve introduces PyroWave in Steam beta](https://www.phoronix.com/news/valve-steam-beta-pyrowave)
- [Tom's Hardware: Steam adds low-latency PyroWave codec](https://www.tomshardware.com/video-games/pc-gaming/steam-adds-low-latency-pyrowave-codec-to-remote-play-new-codec-offers-better-game-streaming-on-local-networks-but-costs-5-10-times-more-bandwidth)
- [PCGH: PyroWave beta update (bitrate cap doubled)](https://www.pcgameshardware.de/Steam-Software-69900/News/Remote-Play-Pyrowave-Codec-Beta-Bitrate-Latenz-1555690/)
- [Nightjar v3.0.0 release notes](https://newreleases.io/project/github/RamazanKara/nightjar/release/v3.0.0) and [v4.2.0](https://newreleases.io/project/github/RamazanKara/nightjar/release/v4.2.0)
- [Vibepollo 2.0.0 release notes](https://newreleases.io/project/github/Nonary/Vibepollo/release/2.0.0)
- [NVIDIA: Reflex + GeForce NOW, CES 2023](https://www.nvidia.com/en-us/geforce/news/ces-2023-reflex-games-1440p-360hz-monitors/)
- [NVIDIA: Blackwell comes to GeForce NOW](https://nvidianews.nvidia.com/news/nvidia-blackwell-architecture-comes-to-geforce-now)
- [Wccftech: GeForce NOW Blackwell latency and L4S](https://wccftech.com/geforce-now-rtx-blackwell-upgrade-cloud-experience-closer-ever-local/amp/)
- [NVIDIA cloud-gaming latency slides (L4S, DOCSIS)](https://www.slideshare.net/slideshow/111223extcloudgaminglatencygfnperspectivepdf/266026877)
- [Steam Remote Play ports (Steam Support)](https://help.steampowered.com/en/faqs/view/3E3D-BE6B-787D-A5D2)
- [Meta forum: Quest 3 PCVR latency breakdowns (Virtual Desktop)](https://communityforums.atmeta.com/discussions/PairingConnection/meta-quest-3-bitrate-and-latency-for-pcvr-over-wi-fi-6e-air-link-and-usb-c/1086684)
- [intoPIX JPEG XS / FastTicoXS](https://www.intopix.com/jpeg-xs) and [Fraunhofer JPEG XS](https://www.iis.fraunhofer.de/jpegxs)
- [Qualcomm: VVC software decoder with Adreno offload](https://www.qualcomm.com/developer/blog/2024/04/offload-tough-workloads-to-adreno-gpus--acceleration-of-the-adap)
- [Snapdragon 8 Gen 2 AV1 decode (Android Authority)](https://androidauthority.com/qualcomm-snapdragon-8-gen-2-av1-3111579)
