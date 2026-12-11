# 01: Host-side research. Sunshine, its forks, PyroWave, and the fastest capture and encode path on our host

Phase 1 research, agent 1 of 3 (host side), 2026-12-11.

**Scope:** capture, encode, pacing, HDR, audio, input, FEC/network and virtual displays in Sunshine
(LizardByte, now `SunshineStream/Sunshine`), Apollo, Vibeshine/Vibepollo, Polaris, Foundation Sunshine,
Hermes, Zenith and smaller forks, plus PyroWave/PyroFling as the non-GameStream reference. Then the
question that matters for us: **the lowest-latency, highest-quality capture+encode path on CachyOS + KWin 6.8.3
Wayland + RTX 4080 SUPER (driver 620.85.02) streaming from the HDMI dummy plug.**

**Evidence tags** used throughout:

- **[src]**: read in the source at the commit listed in §0.
- **[measured]**: measured on our host today, read-only or with a synthetic encode (see §7.2, §5.3).
- **[log]**: from the installed Vibepollo 2.18.9 journal on this host.
- **[prior]**: from earlier sessions on this host (brief / previous research notes), not re-measured today.
- **[doc]**: the project's own docs or release notes claim it. Not verified.
- **[web]**: third-party article or blog.
- **[inferred]**: my conclusion, **untested**.

Nothing on the host was reconfigured. No stream was started. The only GPU work was short offline `ffmpeg`
encodes of synthetic frames, plus two tiny read-only DRM probes (no master, no modeset).

---

## 0. Sources and versions

| Project | Repo (at commit) | Last commit | Base | Stars |
|---|---|---|---|---|
| Sunshine | [SunshineStream/Sunshine @ aa15109](https://github.com/SunshineStream/Sunshine/tree/aa1510907ffddef57a7675cb51d6d2d24e1151a9) (the old `LizardByte/Sunshine` URL redirects) | 2026-12-11 | - | 44.7k |
| Apollo | [ClassicOldSong/Apollo @ adc5c5a](https://github.com/ClassicOldSong/Apollo/tree/adc5c5a0bd80831ce495434bb16aee2cd4175fb8) | 2026-05-21 (stalled) | Sunshine | 12.0k |
| Vibepollo | [Nonary/Vibepollo @ 227cd5e](https://github.com/Nonary/Vibepollo/tree/227cd5ef792e80fdbaf23a281bd705a392ad67be) | 2026-12-04 (pushes 12-11) | Apollo | 1.8k |
| Vibeshine | [Nonary/vibeshine @ 9a05afe](https://github.com/Nonary/vibeshine/tree/9a05afeb90d1b4b6dfde15d996fbdb84aa870180) | 2026-12-04 | Sunshine (same Linux tree as Vibepollo) | 0.6k |
| Polaris | [papi-ux/polaris @ 7fc6a30](https://github.com/papi-ux/polaris/tree/7fc6a3024774d3742d559072283952a527539cd8) | 2026-12-03 | Apollo/Sunshine | 0.5k |
| Foundation Sunshine | [AlkaidLab/foundation-sunshine @ c4fbcef](https://github.com/AlkaidLab/foundation-sunshine/tree/c4fbcef47d53eb0a8213a10eee2032db27ac2545) | 2026-12-12 | Sunshine (Windows-first) | 9.1k |
| Hermes | [Open-Pantheon/Hermes](https://github.com/Open-Pantheon/Hermes) (docs only, not cloned) | 2026-12-11 | Apollo | 0.2k |
| Zenith | [jacksonpate/zenith](https://github.com/jacksonpate/zenith) (HEAD 2026-07-30) | 2026-07-30 | Sunshine | 18 |
| PyroWave | [Themaister/pyrowave @ a32b05e](https://github.com/Themaister/pyrowave/tree/a32b05e03d70826b19d4d11ff74fe166ed74371b) | 2026-11-11 | - | 0.9k |

Other forks checked and skipped: Axixi2233/Sunshine (106★, no distinct host-side tech visible), Solar-Flare
(archived, EOL), Helios (Apollo fork, Linux VD work in progress), sunshine-ds (DS controller fork).

Local host facts [measured]: KWin 6.8.3, kernel 7.3.7-2-cachyos, nvidia-utils 620.85.02,
`nvidia_drm` params `modeset=Y fbdev=Y color_pipeline=Y` **`vblank=N`**. The plug (HDMI-A-1, "PVD Dummy" EDID)
is currently disabled at idle, with `vrr_capable=0`. DP-2 has `vrr_capable=1`. The 4080 SUPER has **2 NVENC engines**
(Vibepollo log: `engines=2`).

---

## 1. Summary of findings

1. **Every Sunshine-family host samples the screen on a timer, not on the flip.** Sunshine `kmsgrab`, Polaris and
   Vibepollo-on-a-physical-connector all call `drmModeGetPlane`/`GetFB2` on a `sleep_until(next_frame)` clock
   ([Sunshine `capture_loop.h`](https://github.com/SunshineStream/Sunshine/blob/aa1510907ffddef57a7675cb51d6d2d24e1151a9/src/platform/linux/capture_loop.h),
   [Polaris `kmsgrab.cpp` L1380-1400](https://github.com/papi-ux/polaris/blob/7fc6a3024774d3742d559072283952a527539cd8/src/platform/linux/kmsgrab.cpp#L1380-L1400)).
   On average that adds **half a stream frame** (4.2 ms at 120 fps), and up to a full frame (8.3 ms), between the
   flip and the capture. That delay is **not** part of Moonlight's "host processing latency", which starts at the
   capture timestamp (§12). Event-driven capture exists in only two places:
   - Vibepollo, only for its own `vibeshine_drm` virtual output (private ioctl `WAIT_PRESENT`);
   - Zenith, through `drmCrtcQueueSequence` vblank events. Zenith reports ~16 → 6-9 ms host latency on AMD, but
     "NVIDIA falls back to timer pacing".
2. **The reason NVIDIA can't use vblank events: `nvidia_drm.vblank=N` (the driver default in 620).** I measured
   `drmWaitVBlank`, `drmCrtcGetSequence` and `drmCrtcQueueSequence` on our card. All three return `EOPNOTSUPP`.
   `drmModeGetPlane` is allowed without DRM master and costs **1.4 µs** per call. So a host can **poll the primary
   plane's `fb_id`** at 2-4 kHz for <0.5% of one core and catch each KWin commit within ~0.25 ms. The atomic state is
   swapped at commit time, so polling can see the new fb *before* the scanout vblank [measured cost; timing
   relative to the flip is inferred]. Setting `nvidia_drm.vblank=1` would enable real vblank events. That is a
   module-parameter change and needs owner approval before anyone tests it.
3. **The KMS dummy-plug path is the right base on NVIDIA. The portal/KWin screencast path is catching up.**
   - KMS on the plug already gives 120 fps at 2.3-2.9 ms host processing [prior].
   - Upstream Sunshine merged, in Nov-Dec 2026:
     - zero-copy PipeWire DMA-BUF into CUDA on pure-NVIDIA systems;
     - explicit-sync timelines, which fix NVIDIA's missing implicit sync (stale frames)
       ([#6228](https://github.com/SunshineStream/Sunshine/pull/6228));
     - a GL→CUDA path without per-frame map/unmap ([#6010](https://github.com/SunshineStream/Sunshine/pull/6010)).

   These fixes are in pre-releases only (v2026.1209/1210). Polaris and Vibepollo still copy through the CPU on
   NVIDIA + KWin portal. The "70 fps cap" is therefore a property of those implementations, not a hard platform
   limit.
4. **NVENC split-frame encoding is the biggest cheap encode win on our 2-engine card** [measured, §7.2]. Per-frame
   encode times below include ~0.4 ms of upload (1080p, serial, P1/ULL/CBR):

   | Codec | No split | Split forced |
   |---|---|---|
   | HEVC 1080p P1 | 1.28 ms | **0.87 ms** |
   | AV1 1080p P1 | 1.42 ms | **0.93 ms** |
   | HEVC 4K P1 | 4.8 ms | **3.1 ms** |
   | HEVC 4K P4 | 10.4 ms | **5.9 ms** |

   H.264 has no split mode. Vibepollo already forces split on this host [log]. Sunshine's FFmpeg path does not set it.
5. **Ada limits.**
   - HEVC 4:4:4 8/10-bit and H.264 4:4:4 8-bit are supported.
   - **AV1 4:4:4 is not.** `av1_nvenc` returns "No capable devices" for `yuv444p` [measured].
   - AV1/HEVC Main10 4:2:0 and intra-refresh work for HEVC and AV1.
6. **PyroWave is the latency floor for wired or very fast links.**
   - Speed: intra-only CDF 9/7 wavelet in Vulkan compute, 0.08-0.13 ms encode at 1080p and ~0.25 ms at 4K on an
     RX 9070 XT [web/README].
   - Bitrate: needs ~125-300 Mbit/s for "transparent", and +15-20% for 4:4:4.
   - Latency: Themaister measured a local 1440p60 PyroWave loop at **+1 ms** over the no-streaming baseline, versus
     **+8.4 ms** for NVENC HEVC 4:4:4 10-bit on an RTX 4070.
   - Adoption: Vibepollo ships it on Linux, KMS/DMA-BUF only (NvFBC can't feed it). Steam Remote Play added it in
     beta (2026-09). The Snapdragon 8 Gen 2 must decode it in Vulkan compute. That is agent 2's problem, but it decides
     whether PyroWave is viable for us.
7. **No host streams sub-frame slices.** All of them encode a whole frame, `nvEncLockBitstream` it, then FEC
   and send it. NVENC's `enableSubFrameWrite`/`reportSliceOffsets` (send slices as they finish) is unused across
   the family. This is an untapped source of ~0.5-1 ms at 1080p, more at 4K [inferred].
8. **Network send is paced at a fixed ~800 Mbit/s** in every Sunshine descendant
   ([`stream.cpp` L1810-1821](https://github.com/SunshineStream/Sunshine/blob/aa1510907ffddef57a7675cb51d6d2d24e1151a9/src/stream.cpp#L1810-L1821)).
   FEC is a fixed 20% Reed-Solomon by default. Foundation is the only fork with **adaptive FEC**: it uses client
   loss feedback with a binomial tail target ([docs/dynamic-fec.zh-CN.md](https://github.com/AlkaidLab/foundation-sunshine/blob/c4fbcef47d53eb0a8213a10eee2032db27ac2545/docs/dynamic-fec.zh-CN.md)).
9. **What we should build:**
   - **Capture:** plug at the highest refresh the EDID allows (240 Hz at 1080p, or VRR if NVIDIA accepts a VRR
     range on the plug), plane-commit-triggered KMS capture, and cached dma-buf imports.
   - **Encode:** one Vulkan compute pass for CSC/HDR, then NVENC through CUDA external memory, or Vulkan Video
     directly. Use split-frame encoding, sub-frame slice output, and RFI rather than IDR.
   - **Wired or fast links:** a PyroWave mode.

   The host-side budget would drop from **~12 ms average (present → last packet out) today to ~3-4 ms** (§12).

---

## 2. Landscape table

| | Sunshine (upstream) | Apollo | Vibepollo / Vibeshine | Polaris | Foundation | Hermes | Zenith |
|---|---|---|---|---|---|---|---|
| Primary OS | Win + Linux + macOS | Windows | Windows + Linux (2.0 "native host") | **Linux-first** | Windows | Linux | Linux-first |
| Linux capture | KMS, wlr-screencopy, portal/PipeWire, **kwingrab** (zkde_screencast), X11, NvFBC (X11) | inherited Sunshine (old) | KMS (+ `vibeshine_drm` event mode), portal, kwingrab, gamescope, wlr, X11 | KMS (`polaris-kms` helper), portal, KWin VO, cage/labwc, gamescope, EVDI, wlr | n/a (Win) | Hermes-KMS virtual DRM, EVDI | KMS (vblank-paced on AMD), PipeWire |
| NVIDIA zero-copy on KWin | KMS: yes. Portal/kwingrab: **yes since #6228/#6010 (pre-release)** | n/a | KMS: yes. Portal: CPU copy on NVIDIA [prior] | KMS: yes. KWin VO/portal: **CPU (SHM)** [prior, src] | n/a | NVIDIA = CPU fallback [doc] | KMS yes, timer-paced on NVIDIA |
| Capture trigger | timer | timer (Win: DDA/WGC) | timer; **present events only on `vibeshine_drm`** | timer | Win | frame wait ioctl (Hermes-KMS) | **vblank (AMD)**, timer (NVIDIA) |
| NVENC on Linux | FFmpeg `*_nvenc` (CUDA hwframes) | n/a | **native NVENC SDK 13 on CUDA**, async event wait | native NVENC on CUDA (`nvenc_cuda.cpp`) | native (Win) | ? | FFmpeg |
| Split-frame | Win native only | Win | **yes, forced** [log] | config | yes + frame-budget guard | ? | no |
| Vulkan Video encode | **yes** (DMA-BUF → VK compute → `*_vulkan`) | no | yes | yes (`vulkan_encode.cpp`) | no | ? | no |
| PyroWave | no | no | **yes** (Linux + Win, KMS/DMA-BUF only) | no | yes (Win, experimental, own `PYRF` envelope) | no | no |
| Virtual display (Linux) | none (portal/headless compositor) | none (Win SudoVDA) | `vibeshine_drm` DKMS + KWin LD_PRELOAD bridge | KWin virtual output, EVDI, labwc/cage headless, dummy-plug "dongle" mode | Win VDD | **Hermes-KMS** | **debugfs `edid_override` on a spare connector**, EVDI |
| HDR on Linux | KMS HDR metadata, P010/AV1 10-bit | - | KMS HDR + CRTC GAMMA_LUT, "TrueHDR"/RTX HDR | portal SDR only on KWin VO; KMS HDR | Win HDR10/Vivid/DV | HDR10 | ? |
| FEC | RS 20% fixed | same | same + "critical FEC" for PyroWave | same | **adaptive RS** | "adaptive FEC" [doc] | same |

---

## 3. Per-project notes

### 3.1 Sunshine (upstream)

**Linux capture paths** (`src/platform/linux/`):

- **`kmsgrab.cpp`**. Enumerates planes, finds the CRTC's primary plane plus its cursor plane, then:
  `drmModeGetFB2` (needs `CAP_SYS_ADMIN`, raised only around the call by a `privileged_drm_worker`) →
  `drmPrimeHandleToFD` → EGLImage → GL. There is **no cache**: every frame re-runs `GetFB2`, PrimeHandleToFD and
  `eglCreateImage` [src].
  - The cursor plane is read separately and blended. This needs atomic modesetting.
  - Only the **primary + cursor** planes are captured. KWin ≥6.7 can put content on **overlay planes** (default on
    Intel, under "Prefer efficiency"), and KMS capture then misses content or crashes
    ([#5373](https://github.com/SunshineStream/Sunshine/issues/5373)). HDR metadata blob-ID churn causes
    reinit storms ([#5894](https://github.com/SunshineStream/Sunshine/issues/5894)).
- **`pipewire.cpp` / `portalgrab.cpp` / `kwingrab.cpp`**. Portal or direct `zkde_screencast_unstable_v1`
  (`stream_output`, pointer embedded). Negotiates DMA-BUF with the modifier list for CUDA when the display GPU is NVIDIA.
  - Since [#6228](https://github.com/SunshineStream/Sunshine/pull/6228) it requests `SPA_META_SyncTimeline`.
    It waits on the acquire point (max 100 ms) and signals release with an `EGL_ANDROID_native_fence_sync` fence.
    The PR text explains the bug: *"The compositor queues a buffer as soon as it has submitted the rendering, not
    when the rendering has finished. Drivers with implicit sync make the reader wait, the NVIDIA driver does not"*.
    The result was periodic one-frame jumps back.
  - [#6248](https://github.com/SunshineStream/Sunshine/pull/6248) does the same for wlroots screencopy by polling
    the dma-buf fd (implicit-fence readiness).
  - Cross-GPU DMA-BUF is refused and goes through RAM instead
    ([#5873](https://github.com/SunshineStream/Sunshine/pull/5873)), because *"NVIDIA GL cannot sample DMA-BUFs
    allocated on another device"*.
- **`cuda.cpp`**. The NVIDIA encode device for all DMA-BUF sources is `gl_cuda_vram_t`:
  - EGLImage → GL shader RGB→NV12/P010/444 into GL textures → CUDA → FFmpeg NVENC hwframe.
  - Before [#6010](https://github.com/SunshineStream/Sunshine/pull/6010), each frame did
    `cuGraphicsMapResources`/`Unmap`, which serialises GL and CUDA and slowed the game. #6010 allocates the planes
    as exportable Vulkan memory, imported into GL (`GL_EXT_memory_object_fd`) and CUDA (`cuImportExternalMemory`),
    with CPU-side fence handoff. Measured on an RTX 5070 Ti with Arma Reforger at 3024x1898@120: **game GPU
    utilisation 83-85% → 100%, 189 W → 214 W**, i.e. the game got its GPU back.
  - NvFBC (`NVFBC_CAPTURE_SHARED_CUDA`, `dwSamplingRateMs = 1000/fps`) is X11-only.
- **`vulkan_encode.cpp`**: *"DMA-BUF → Vulkan compute (RGB→YUV) → Vulkan Video encode. No EGL/GL dependency, all
  GPU work stays in a single Vulkan queue"*. Driven through FFmpeg `*_vulkan` with `tune=ll`, `rc_mode=cbr`,
  `usage=stream`, `content=rendered`, `async_depth=1`, `idr_interval=INT_MAX`
  ([`video.cpp` L1480-1540](https://github.com/SunshineStream/Sunshine/blob/aa1510907ffddef57a7675cb51d6d2d24e1151a9/src/video.cpp#L1480-L1540)).

**NVENC on Linux** is FFmpeg ([`video.cpp` L890-960](https://github.com/SunshineStream/Sunshine/blob/aa1510907ffddef57a7675cb51d6d2d24e1151a9/src/video.cpp#L890-L960)):

- `delay=0`, `forced-idr=1`, `zerolatency=1`, `surfaces=1`, `tune=ull`, `rc=cbr`;
- preset from `nvenc_preset` (default 1 = P1), `multipass` from `nvenc_twopass`;
- `max_b_frames=0`, `rc_buffer_size = bitrate/framerate` (**1-frame VBV**, plus optional `nvenc_vbv_increase`);
- `gop_size` effectively infinite;
- slices = client `slicesPerFrame`.

The native NVENC SDK path ([`src/nvenc/nvenc_base.cpp`](https://github.com/SunshineStream/Sunshine/blob/aa1510907ffddef57a7675cb51d6d2d24e1151a9/src/nvenc/nvenc_base.cpp))
is Windows-only and is the better-tuned one:

- `NV_ENC_TUNING_INFO_ULTRA_LOW_LATENCY`, infinite GOP, `frameIntervalP=1`, CBR, `zeroReorderDelay=1`,
  `enableLookahead=0`, `lowDelayKeyFrameScale=1`;
- 1-frame VBV; intra refresh (period 300) only on client request; `repeatSPSPPS`;
- **`splitEncodeMode`** (disabled / auto / auto-forced);
- **RFI** via `nvEncInvalidateRefFrames`.

**Good:**
- The biggest and most active project. Upstream Linux work is now NVIDIA-aware (sync timelines, external-memory
  interop, Vulkan encode).
- Proper fence handling.
- Clean tests.

**Bad, for latency:**
- Timer-paced capture everywhere.
- Linux NVENC goes through FFmpeg (no split-frame forcing, no sub-frame output, no async).
- No import cache.
- Fixed 800 Mbit/s pacing.
- KMS capture "will soon be phased out in favour of portal" per its docs, which is the wrong direction for us.

### 3.2 Apollo (ClassicOldSong)

- **Windows-only** innovations:
  - SudoVDA virtual display (IddCx) that matches client resolution/refresh, with a fixed EDID identity per client;
  - HDR virtual display;
  - `double_refreshrate` option (virtual display at 2× client fps so DWM latches sooner);
  - headless mode;
  - permission system, clipboard sync.
- Linux virtual display is "planned"; no Linux capture changes.
- Development stalled in May 2026.
- Relevant to us only as the source of the **"run the display faster than the stream" trick** (§10) and of
  Vibepollo.

### 3.3 Vibepollo / Vibeshine (Nonary)

Vibeshine = Sunshine base and Vibepollo = Apollo base. Both share the same Linux tree, the most advanced Linux
host in the family.

- **Native NVENC SDK 13 on CUDA on Linux** (`src/nvenc/nvenc_cuda.cpp`, `nvenc_event_wait.cpp`).
  - Log on this host [log]: `NvEnc: created encoder AV1 P1 api=13.0 10-bit two-pass rfi engines=2
    split-frame=forced` and `CUDA input/output stream synchronization enabled`.
  - Also: `enableTemporalAQ` when supported; dynamic bitrate reconfigure that rescales VBV
    ([`nvenc_base.cpp` L1150-1180](https://github.com/Nonary/Vibepollo/blob/227cd5ef792e80fdbaf23a281bd705a392ad67be/src/nvenc/nvenc_base.cpp#L1150-L1180));
    async encode with completion event + `doNotWait` lock (L987-1052).
- **KMS capture with two modes** ([`kmsgrab.cpp` L1040-1080, L1590-1615](https://github.com/Nonary/Vibepollo/blob/227cd5ef792e80fdbaf23a281bd705a392ad67be/src/platform/linux/kmsgrab.cpp#L1040-L1080)):
  - *event-driven* on `vibeshine_drm` CRTCs, through `DRM_IOCTL_VIBESHINE_WAIT_PRESENT` / `GET_FRAME` (newest
    completed fb + **per-plane sync_file**). Includes a credit-based rate limiter that keeps uneven VRR phase
    (`kmsgrab_pacing.h`);
  - *fixed-rate* (timer) everywhere else, i.e. on our dummy plug.
  - It applies the CRTC `GAMMA_LUT` during capture so night-colour/ICC show up in the stream [src, log].
- **`vibeshine_drm`** is a vkms-v7.2 fork (faux bus) with:
  - NVIDIA block-linear modifiers advertised;
  - PRIME-import-only framebuffers (no vmap);
  - exact mHz modes, VRR (one synthetic vblank per flip), HDR props;
  - a reboot quiesce path.

  KWin only renders into it zero-copy through an **LD_PRELOAD "GPU bridge"** that hooks GBM and a private KWin C++
  symbol. The bridge must be set-uid in `/usr/lib` because `kwin_wayland` has `cap_sys_nice`
  ([docs/linux/LEARNINGS.md](https://github.com/Nonary/Vibepollo/blob/227cd5ef792e80fdbaf23a281bd705a392ad67be/docs/linux/LEARNINGS.md)).
  It is fragile on KWin updates and was disabled on this host after version-skew problems [prior].
- **PyroWave on Linux** ([docs/linux/pyrowave.md](https://github.com/Nonary/Vibepollo/blob/227cd5ef792e80fdbaf23a281bd705a392ad67be/docs/linux/pyrowave.md)):
  - imports RGB DMA-BUF with explicit modifiers into Vulkan and waits for producer completion;
  - scaling, CSC, cursor and wavelet encode all on GPU; 4:2:0/4:4:4, 8/10-bit, SDR→PQ;
  - NvFBC is unsupported;
  - needs Nonary's moonlight-qt fork. It was used on this host at 4K120 HDR 800 Mbit/s over 1 GbE [prior].
- Windows side [doc]:
  - virtual display at **4× the requested refresh** (later a fixed **1000 Hz** mode for the VRR pacing request),
    so DWM flips as soon as the game presents;
  - automatic frame cap + Reflex;
  - frame-gen capture through the virtual display. Release notes say physical displays add "50 ms or more".
- Linux frame limiter: caps Proton games at the stream rate through DXVK/VKD3D env, so game GPU queues don't grow.
- **Good:**
  - the only family host with native Linux NVENC, forced split-frame, async event wait, RFI and PyroWave;
  - presentation-driven capture designed in;
  - careful privilege split.
- **Bad:**
  - Linux event capture needs an out-of-tree DKMS driver plus a set-uid KWin preload (reboot on every module
    update; KWin ABI coupling);
  - physical-connector capture is timer-paced;
  - the codebase is huge (hundreds of policy headers) and churns fast; 2.24 nightly vs 2.18.9 mismatches bit us
    before [prior].

### 3.4 Polaris (papi-ux)

- Linux-first. It is the client-plus-host ecosystem for Nova (Android).
- Paths: KMS (through the `polaris-kms` capability package), KWin virtual output (zkde_screencast
  `stream_virtual_output_with_description`) captured by portal, labwc/cage headless sessions, gamescope, EVDI,
  Hyprland, and a "headless dongle" mode that borrows the dummy plug.
- **KWin virtual output on NVIDIA = SHM/CPU**, for two reasons [prior, src]:
  - it can't pick the NVENC render node when two render nodes exist;
  - the CUDA importer only accepts `DRM_FORMAT_MOD_LINEAR`, which KWin never hands out on NVIDIA.

  This is the 70 fps cap in the brief.
- **Dongle/KMS on this host: 120.0 fps, host processing 2.30-2.86 ms, Thor decode 0.77 ms** [prior].
- Native NVENC on CUDA. Its UI shows encode time (screenshot: "2.4 ms encode", 4090 HEVC 1080p120).
- Timer-paced KMS loop. Rounds refresh to whole Hz (`process.cpp` L10176), so KWin VO runs at 119.877 Hz for a
  120 Hz request [prior].
- **Good:**
  - Linux UX, doctor/diagnostics, per-client Nova integration;
  - "headless dongle" is a first-class mode.
- **Bad:**
  - NVIDIA portal path CPU-bound;
  - whole-Hz refresh;
  - no PyroWave;
  - Hyprland-centric desktop takeover;
  - large surface area (AI assistant, Spaces).

### 3.5 Foundation Sunshine (AlkaidLab / qiin2333)

- Windows-first, very popular in China, paired with "Moonlight V+".
- Host-side ideas worth taking:
  - **adaptive RS FEC** driven by per-second client loss summaries. A 10 × 1 s bucket history, highest-bucket
    estimate, release back-off of 10-160 s, and a binomial-tail model that picks the minimum redundancy so
    P(frame unrecoverable) ≤ 0.1%. The encoder budget is then `video_budget × 100 / (100 + F)`.
  - **NVENC frame-budget guard** ([`src/nvenc/frame_budget.cpp`](https://github.com/AlkaidLab/foundation-sunshine/blob/c4fbcef47d53eb0a8213a10eee2032db27ac2545/src/nvenc/frame_budget.cpp)):
    it lowers the preset when the estimated encode exceeds 65% of the frame interval. Calibration table: ms per
    megapixel P1..P7 = 0.7…1.4, ×1/1.75 with 2 engines ("4K60: P1 ≈ 5.3 ms, P7 ≈ 10.4 ms", RTX 50-series
    community data).
  - PyroWave research with its own `PYRF` frame envelope, block-aware FEC and per-frame dynamic HDR metadata (TLV).
- Not applicable on Linux.

### 3.6 Hermes (Open-Pantheon) and Zenith

- **Hermes**: Apollo-derived, Linux. **Hermes-KMS** is a from-scratch virtual DRM driver with:
  - a render-node ioctl API (`WAIT_FRAME`, `ACQUIRE_FRAME2` returning dma-buf + sync_file + damage + colour/HDR
    state in one snapshot);
  - owner-fd lifecycle (output vanishes when the host crashes);
  - a cursor stream; frame export ~8 µs [doc].

  NVIDIA zero-copy is **not** working ("CPU-copy fallback") [doc]. KWin still needs a preload; theirs hooks only
  public C symbols (`drmGetDevices2`, `gbm_create_device`), a cleaner design than Vibeshine's [prior].
- **Zenith**:
  - *present-paced capture* (`capture_pacing=auto`) wakes on `drmCrtcQueueSequence` vblank events, waking every
    `round(refresh/fps)` vblanks;
  - claims **~16 ms → 6-9 ms host latency at high res on AMD**; NVIDIA falls back to timer (§1.2 explains why);
  - **borrows a free connector** by writing a generated EDID into debugfs `edid_override` and forcing the
    connector's `status`: no plug, no DKMS. Whether nvidia-drm honours debugfs EDID overrides is untested (§15).

### 3.7 PyroFling / Steam Remote Play (reference, not forks)

- PyroFling (Themaister) is the original PyroWave host: Vulkan layer + capture, raw/PyroWave/H.26x through
  pyroenc.
- Steam Remote Play added PyroWave in beta on 2026-09-21: 100-500 Mbit/s, HDR + 4:4:4, Linux through the SteamRT3
  client [web].
- No host-side latency breakdown has been published.

---

## 4. Capture paths on Linux: what each costs on NVIDIA + KWin

| Path | How it gets pixels | Copies on NVIDIA | Who triggers the frame | Delay vs the flip | Notes for us |
|---|---|---|---|---|---|
| **KMS plane grab** (Sunshine/Polaris/Vibepollo/Zenith) | `GetPlane` → `GetFB2` (CAP_SYS_ADMIN) → PRIME fd → EGL/Vulkan import | **0 CPU**; 1 GPU CSC pass (+1 GPU copy into CUDA unless external memory) | host timer (all), vblank (Zenith, AMD only) | +0…1 stream frame (timer) | Works today on the plug; captures composited frame or direct-scanout game buffer; must handle overlay planes, cursor plane, src/dst rects, CRTC GAMMA/CTM |
| KMS with commit polling (proposed) | poll `GetPlane.fb_id` at 2-4 kHz (1.4 µs per call [measured]) | same | **compositor commit** | ~+0.25 ms after commit; *before* scanout | Needs a render-completion guarantee (§5.3) |
| KMS + `nvidia_drm.vblank=1` (needs owner approval) | `drmCrtcQueueSequence` events | same | vblank | ~0 after scanout start (one vblank later than commit polling) | Driver param, reboot/reload; unknown side effects on KWin |
| Virtual DRM with present events (`vibeshine_drm`, Hermes-KMS, the owner's pvd_drm work) | private ioctl returns newest completed fb + fences | 0 CPU on NVIDIA only with the KWin GBM preload | flip in the virtual driver | ~0 | Exact mHz modes, VRR; costs DKMS + KWin preload fragility |
| KWin screencast (portal or direct `zkde_screencast`) | KWin blits output into PipeWire DMA-BUF | upstream Sunshine: 0 CPU (DMA-BUF + sync timeline). Polaris/Vibepollo: **CPU SHM** | KWin, when it repaints | ~composite time (≈ commit); plus PipeWire hop | Extra GPU blit inside KWin. Explicit sync needed on NVIDIA. Rate negotiation: 119.877 vs 120 [prior] |
| NvFBC | NVIDIA private grab | 0 | `dwSamplingRateMs` timer | timer | **X11 only. Not on Wayland, not through Xwayland** ([NVIDIA README](https://download.nvidia.com/XFree86/Linux-x86_64/560.35.03/README/wayland-issues.html)) |
| gamescope (nested/headless) PipeWire | gamescope's Vulkan composite exported | 0 | game present | ~0 (gamescope composites on present) | Separate session per stream; good for "game mode" streams. Vibepollo/Polaris have it |
| KMS writeback connector | CRTC output written to a buffer | - | - | - | **nvidia-drm has no writeback connectors** (no `drm_writeback_connector_init` in open-gpu-kernel-modules) |

### 4.1 Why the KMS path is still the base for us

- It sees exactly what goes to the plug, with no compositor-side copy.
- It works with the plug we already have (custom EDID: 1080p120 preferred, 119.880, 144, 240, 1440p120/144,
  4K60, HDR10).
- It already proved 120 fps / 2.3-2.9 ms host processing [prior].
- Zero-copy needs only `CAP_SYS_ADMIN` on a small helper (GetFB2 handles), as `polaris-kms` / the Vibepollo
  private host inode do.

### 4.2 KMS traps to design around (all seen in issues or source)

1. **Overlay planes** (Sunshine #5373). Composite all planes on the CRTC (primary + overlays + cursor), honouring
   `SRC_*`/`CRTC_*` rects, `zpos`, alpha and rotation. Simplest alternative: tell KWin not to use overlays on the
   streaming output ("Prefer color accuracy", or `KWIN_DRM_NO_*` env), at a small power cost.
2. **Direct scanout**: a fullscreen game's own swapchain buffer is the primary fb. It may be a different
   format/modifier/size, scaled by the plane, with 10-bit or FP16 formats.
3. **Colour state outside the fb**: CRTC `GAMMA_LUT`/`DEGAMMA_LUT`/`CTM`, and in future plane `COLOR_PIPELINE`
   (nvidia-drm 620 has `color_pipeline=Y`, but no plane exposes the property today [measured]). Vibepollo applies
   `GAMMA_LUT`. KWin "efficiency" mode can offload colour ops to the display pipe, and the fb is then not what the
   panel shows.
4. **HDR metadata blob churn** (#5894). Key the HDR state on the blob *contents*, not the blob ID.
5. **Sync**: NVIDIA does not do implicit sync for readers (#6228). A KMS fb that is the *current scanout* has
   necessarily finished rendering (the flip waited for it). A fb seen right after commit may not have, unless KWin
   waited before committing (§5.3).
6. **Buffer reuse/tearing**: the timer path can read a buffer while KWin is already re-rendering it (rare with 3+
   buffers, but real at 240 Hz). Holding a reference does not stop reuse. Finish the CSC quickly, or copy it first.
7. **`GetFB2` needs `CAP_SYS_ADMIN`.** `GetPlane` does not (verified, `is_master=0`). Keep the capability in a tiny
   helper and pass fds over a socket.
8. **No re-import per frame**: cache EGLImage/VkImage per (fb_id, modifier, BO). KWin cycles 2-4 buffers. None of
   the hosts cache today [src].

---

## 5. Frame timing: when the host captures relative to game vsync

### 5.1 What everyone does today

- **Timer pacing.** `run_paced_capture_loop` → `handle_pacing(next_frame, delay)` → snapshot. That is
  Sunshine KMS/X11/wlr/PipeWire/NvFBC, Polaris KMS, and Vibepollo fixed-rate.
- The timer is not phase-locked to the plug's vblank or to the game. The capture phase drifts relative to the flips:
  - average **+0.5 stream frame**, worst **+1 frame** of latency;
  - with a small frequency mismatch (120.000 vs 119.88), a **periodic duplicate/skip every few seconds**: judder.
- Duplicate frames are re-encoded (as P-frames with ~no residual) to keep a constant rate.
- PipeWire paths are also timer-sampled on top of PipeWire's own callbacks (`pipewire.cpp` L1655 `delay`).

### 5.2 Event-driven designs that exist

| Design | Event source | Rate limiting | Notes |
|---|---|---|---|
| Vibepollo `vibeshine_drm` | `WAIT_PRESENT` (per-CRTC present sequence, CLOCK_MONOTONIC timestamp), `GET_FRAME` (newest *completed* fb + sync_file) | credit limiter: ≤1 frame of saved phase, 2-frame gap = stall, no catch-up burst | Publication happens after `wait_for_flip_done` in the commit tail |
| Hermes-KMS | `WAIT_FRAME(last_seq)` → `ACQUIRE_FRAME2` | - | Damage rect + colour state in the same snapshot |
| Zenith | `drmCrtcQueueSequence(RELATIVE, round(refresh/fps))` | vblank divider | **EOPNOTSUPP on nvidia-drm with `vblank=N`** |
| Windows Vibepollo | DWM present on a 4×/1000 Hz virtual display | frame cap | Display runs far above stream fps, so DWM flips immediately |

### 5.3 What is possible on our NVIDIA host [measured + inferred]

Two read-only probes (`kmsprobe.c`, `seq.c`; no master, no modeset) on card1:

```
waitvblank: Operation not supported        (drmWaitVBlank, DRM_VBLANK_RELATIVE)
get_sequence r=-1 errno=Operation not supported
queue_sequence r=-1 errno=Operation not supported
is_master=0  crtc 378 (DP-2) 3840x2160 240 Hz  primary plane 242
getplane_avg_us=1.4    fb_changes=11 in 3 s (idle desktop)
/sys/module/nvidia_drm/parameters/vblank = N   ("Enable drm vblank notification support ... 0 = disable (default)")
```

Consequences:

- **Option A: commit polling** (no system change).
  - Poll `drmModeGetPlane(primary).fb_id` every 250-500 µs from a `SCHED_FIFO` thread. 1.4 µs × 4 kHz ≈
    0.6% of one core.
  - A change means KWin committed a new frame. Atomic `swap_state` runs inside the commit ioctl, so this is
    *at or before* the hardware latch.
  - Open point: is the fb's rendering complete at that moment?
    - KWin 6.x has a commit thread that can wait for buffer readiness before committing [inferred; verify in the
      KWin source].
    - If it doesn't wait, poll the dma-buf fd for `POLLIN` (implicit write-fence readiness, Sunshine #6248's method).
    - Or wait for the *next* fb change. That adds a frame, so it's the fallback only.
  - Must be validated with a test pattern carrying a frame counter. See open question Q1.
- **Option B: `nvidia_drm.vblank=1`** (module param; **owner approval required**; reboot or module reload).
  - Real vblank/sequence events. Capture "at flip".
  - That is ~one refresh *later* than commit polling, but sync-safe by construction.
  - Unknown: why NVIDIA defaults it off (possibly the cost of vblank IRQs/KMS interaction), and whether KWin
    changes behaviour when vblank events exist.
- **Option C: virtual DRM with present events** (vibeshine_drm / pvd_drm). Best timing information (exact present
  sequence and timestamps), but brings back DKMS + KWin preload.
- **Raise the plug refresh** in every option:
  - At 240 Hz KWin composites/flips every 4.17 ms. A game frame waits on average ~2 ms (worst ~4 ms) for the latch,
    instead of ~4/8 ms at 120 Hz.
  - Capture at most `stream_fps` frames with Vibepollo-style credit limiting, so the encoder still sees 120 fps.
  - This is the Linux equivalent of Apollo's `double_refreshrate` and Vibepollo's 4×/1000 Hz virtual display.
  - The EDID already lists 1080p240 and 1440p144.
- **VRR on the plug** (Q2):
  - `vrr_capable` on HDMI-A-1 is 0 today. If the EDID advertised an HDMI 2.1 VRR range (or the AMD FreeSync VSDB)
    and nvidia-drm accepted it, KWin's "adaptive sync: automatic" would flip the fullscreen game *on present*.
  - The compositor delay would drop to ~0, and frame times would pass through untouched.
  - A dummy plug does not care about the signal timing. NVIDIA may still refuse VRR on unvalidated sinks.
- **Tearing / async flips** (KWin `wp_tearing_control`, fullscreen + direct scanout): an immediate flip on present.
  Torn frames are not a problem for capture if we capture whole fbs. Unknown whether NVIDIA + KWin 6.8 allow async
  atomic flips on this path (Q3).

---

## 6. Colour conversion and the GPU hop into the encoder

All NVIDIA hosts today do: dma-buf → EGLImage → GL texture → GL shader (RGB→YUV, HDR handling, cursor blend,
scaling) → GL texture registered with CUDA (`cuGraphicsGLRegisterImage`) → `cuMemcpy2DAsync` into an NVENC input
→ NVENC (FFmpeg or native).

Costs and pitfalls:

- Per-frame `cuGraphicsMapResources`/`Unmap` **synchronises GL↔CUDA and stalls the game's GPU work** (#6010 table:
  the game lost ~15% GPU utilisation). Fix: Vulkan-allocated exportable memory imported into both APIs, with CPU
  fences (#6010). Better: one API.
- Recommended pipeline: **Vulkan end-to-end for CSC**:
  - import the dma-buf with `VK_EXT_image_drm_format_modifier` (NVIDIA supports block-linear modifiers
    `0x0300000000606010…15`, the ones KWin uses [prior]);
  - one compute pass: RGB → NV12/P010/YUV444, optional PQ/HLG handling, cursor and overlay-plane composition,
    optional downscale with a good filter;
  - write into memory exported to CUDA (`cuImportExternalMemory`, `OPAQUE_FD`) registered as NVENC input
    (`NV_ENC_INPUT_RESOURCE_TYPE_CUDADEVICEPTR`), or straight into Vulkan Video encode.

  PyroWave is also Vulkan, so one capture/CSC stage feeds every codec.
- NVENC can also take **ARGB/ABGR10 input and convert internally**. That saves the CSC pass but gives up control
  of the matrix and chroma siting/filter. Worth an A/B for quality (Q6).
- **GPU contention**: CSC/PyroWave run on the SMs and compete with a GPU-bound game; NVENC is a separate engine.
  Use a high-priority queue: `VK_EXT_global_priority` (REALTIME needs CAP_SYS_NICE) or a CUDA stream with the
  greatest priority. Then the CSC isn't stuck behind a 10 ms game submission (Q7). Sunshine on Windows raises GPU
  scheduling priority. No Linux host does the equivalent [src search].

---

## 7. Encoder setup

### 7.1 Parameters across the family

| Setting | Sunshine Linux (FFmpeg) | Sunshine Win / Vibepollo Linux (native SDK) | Polaris | Comment for us |
|---|---|---|---|---|
| Tuning | `tune=ull` | `NV_ENC_TUNING_INFO_ULTRA_LOW_LATENCY` | ULL | keep |
| Preset | P1 default (1-7) | P1 default; Vibepollo log P1 | configurable | P1-P4 at 1080p120 fits easily with split (§7.2) |
| Rate control | CBR | CBR, `zeroReorderDelay`, no lookahead | CBR | CBR with a small VBV; consider capped-VBR for static scenes (quality) |
| VBV | 1 frame (`bitrate/fps`), +`vbv_increase`% | same; rescaled on bitrate change (Vibepollo) | same | 1 frame keeps frame size ≈ send time; 1.5-2 frames buys quality at a latency-spike cost |
| B-frames / GOP | 0 / infinite | `frameIntervalP=1` / infinite | same | keep |
| Recovery | IDR on request | **RFI** (`nvEncInvalidateRefFrames`); intra refresh 300 frames only on client request | RFI | RFI first, IDR fallback; intra refresh for lossy Wi-Fi (no I-frame spikes; "crawl" artefact) |
| Multipass | off/quarter/full | Vibepollo: **two-pass** (quarter-res) | config | quarter-res costs encode time; measure |
| AQ | spatial optional | spatial + **temporal AQ** (Vibepollo) | ? | spatial AQ on; temporal AQ only if encode time allows |
| Split-frame | n/a | **auto/forced** (Vibepollo: forced) | ? | **forced**: −30…45% encode time (§7.2) |
| Slices | client `slicesPerFrame` | `sliceMode=3` | same | needed for sub-frame output |
| Sub-frame output | **no** | **no** | no | `enableSubFrameWrite` + `reportSliceOffsets`: unused by everyone |
| Bit depth | 8 or 10 for HDR | **10-bit always** in Vibepollo log | ? | 10-bit SDR encode removes banding at small cost (Main10 AV1/HEVC) |
| 4:4:4 | HEVC/H.264 when requested | same | same | Ada: HEVC 4:4:4 yes, **AV1 4:4:4 no** [measured]; the Odin's HW decoder probably can't do 4:4:4 (agent 2) |
| Async | sync FFmpeg | async event + `doNotWait` | ? | async lets capture of N+1 overlap encode of N |

### 7.2 NVENC and Vulkan Video encode on our RTX 4080 SUPER [measured]

**Method.**
- `ffmpeg` (system build) encodes 720 frames (1080p) or 300 frames (4K) of `testsrc2` + temporal noise, raw NV12
  from page cache.
- Settings: `-tune ull -rc cbr -bf 0 -delay 0 -zerolatency 1 -surfaces 1 -g 100000`, 50 Mbit/s (1080p) or
  150 Mbit/s (4K), VBV = 1 frame.
- `surfaces=1` + `delay=0` serialises the pipeline, so wall-time per frame is an **upper bound of per-frame encode
  latency including the CPU→GPU upload**. Baselines: raw read + `hwupload_cuda` = **0.38 ms/frame at 1080p** and
  **1.11 ms at 4K**; read alone 0.17 ms.
- In a real zero-copy host the upload disappears: subtract ≈0.4 ms (1080p) or ≈1.1 ms (4K) for encode-only.

Per-frame wall time (ms), **including upload**:

| Codec / preset | 1080p, split off | 1080p, **split forced** | 4K, split off | 4K, **split forced** |
|---|---|---|---|---|
| H.264 P1 | 1.71 | n/a (no split) | 4.07 | 3.97 (no effect) |
| H.264 P4 | 2.19 | - | 5.01 | 5.02 |
| H.264 P7 | 3.80 | - | - | - |
| HEVC P1 | 1.28 | **0.87** | 4.76 | **3.10** |
| HEVC P4 | 2.72 | **1.57** | 10.35 | **5.87** |
| HEVC P7 | 3.18 | - | - | - |
| AV1 P1 | 1.42 | **0.93** | 4.85 | **3.39** |
| AV1 P4 | 1.81 | **1.13** | 7.06 | **4.28** |
| AV1 P7 | 2.95 | - | - | - |
| `h264_vulkan` / `hevc_vulkan` / `av1_vulkan` (default quality, `tune=ll`, CBR, `async_depth=1`) | 1.52 / 1.53 / 1.48 (upload baseline 0.23) | - | - | - |

**Takeaways.**
- **1080p120 (8.33 ms budget)**: any codec at P1-P4 with split fits in ~0.5-1.2 ms net. AV1 P4 split ≈ 0.75 ms net
  is a good quality/latency point for the Odin's AV1 low-latency decoder.
- **4K120** needs split. HEVC/AV1 P1 split ≈ 2-2.3 ms net, P4 split ≈ 3.2-4.8 ms net.
- Vulkan Video on NVIDIA ≈ NVENC P1 non-split here (same silicon; FFmpeg's Vulkan path does not expose split
  encoding). It removes CUDA from the pipeline but not latency.
- The NVENC session counters (`nvidia-smi -q` "Encoder Stats") are available for live measurement during a stream.

### 7.3 PyroWave

- **What it is**: an intra-only wavelet still-image codec for game streaming.
  - Transform: CDF 9/7 DWT (as JPEG2000), 5 decomposition levels, 32×32 coefficient blocks (64×64 in the README's
    robustness section) coded independently.
  - Coding: trivial bit-plane coding instead of entropy coding, so everything is parallel.
  - Rate control: single-pass exact, "usually ~10-20 bytes under the target".
  - Formats: YCbCr 4:2:0 and 4:4:4, 8/10-bit.
  - Implementation: entirely Vulkan compute.
  - Packet loss: a lost block decodes as zero coefficients, which shows as a small local blur. No reference
    chain, so no error propagation and no IDR/RFI needed.

  Sources: [README](https://github.com/Themaister/pyrowave/blob/a32b05e03d70826b19d4d11ff74fe166ed74371b/README.md),
  [blog](https://themaister.net/blog/2025/06/16/i-designed-my-own-ridiculously-fast-game-streaming-video-codec-pyrowave/).
- **Speed** (RX 9070 XT, RADV):
  - 1080p 4:2:0: **0.08 ms** typical, **0.13 ms** on hard content (Expedition 33);
  - 4K: **0.25 ms**;
  - decode < 0.1 ms at 1080p.
  - Copying a raw 4K RGBA frame over PCIe is slower than encoding it.
- **Bitrate** ([objective evaluation](https://github.com/Themaister/pyrowave/blob/a32b05e03d70826b19d4d11ff74fe166ed74371b/eval-results/objective-bitrate-evaluation.md)):
  - A PSNR-HVS-M variant weighted by viewing distance H. At H=2 the "good" curve is **~125 Mbit/s (720p) → ~300
    Mbit/s (≥1440p)** at 60 fps, flattening above 1440p.
  - 4:4:4 costs **+15-20%**.
  - At 120 fps, scale the per-frame size: ~250-600 Mbit/s for 1080p-1440p (Steam exposes 100-500 Mbit/s).
  - Intra refresh in hardware codecs shows "crawl" at 20-30 Mbit/s. PyroWave has no temporal artefacts at all.
- **End-to-end** ([VK_EXT_present_timing post, 2026-07](https://themaister.net/blog/2026/07/)), input-to-GPU-idle,
  1440p60 VRR:

  | Setup | Input → GPU idle |
  |---|---|
  | Local, no streaming | 11.8 ms |
  | PyroWave 250 Mbit/s 4:4:4 | **12.8 ms (+1 ms, mostly `sendmsg`/`recvmsg`)** |
  | NVENC HEVC 10-bit 4:4:4, 50 Mbit/s, RTX 4070 | **20.2 ms** (encode alone >6 ms) |
  | RADV HEVC 4:2:0 | 14.9 ms |

  He also shows the compositor/present mode can add tens of ms, e.g. FIFO 32.3 ms vs present-wait 15.5 ms on 60 Hz
  FRR.
- **For us**: wired GbE carries ≤~900 Mbit/s. The Odin on Wi-Fi 6E (2.4 Gbit/s link, but airtime jitter and
  stalls [prior]) probably can't hold 300-600 Mbit/s reliably.
  - PyroWave is a "**wired/very-close-AP mode**".
  - Hybrid idea [inferred]: PyroWave for 1080p at 120 Hz when the measured link allows ≥400 Mbit/s with headroom,
    else NVENC AV1.
  - Host side it is trivial: it reuses the same Vulkan import/CSC stage.
  - The client must run the Vulkan decoder on Adreno 740 within <1 ms (agent 2).

---

## 8. HDR handling

- **KMS HDR**:
  - read the connector `HDR_OUTPUT_METADATA` blob and the fb format (XB30/AB30 = 10-bit PQ when KWin outputs HDR,
    or FP16 scRGB on direct scanout);
  - encode Main10 with BT.2020/PQ VUI, and send static metadata out of band.
  - Vibepollo log: `NvEnc: HDR metadata set (mastering peak 265 nits, MaxCLL 265 nits, MaxFALL 265 nits)`. KWin
    takes those values from the client-driven output brightness.
  - Sunshine #5894: key on blob contents, not blob ID.
- **KWin HDR on the plug**: the EDID must have the HDR static metadata block, BT.2020 colorimetry, and the
  `Colorspace` + `HDR_OUTPUT_METADATA` properties; all are needed or KWin keeps HDR off [prior, Hermes docs]. Our
  "PVD Dummy" EDID advertises HDR10 PQ/HLG + BT.2020. The plug currently shows "HDR: disabled" in KWin because it is
  off at idle.
- **Target luminance**: KWin tonemaps the desktop/game to the output's reported max luminance. The plug's EDID
  luminance should match the **client panel** (Odin: ~420 nits) so KWin, not the client, does the tonemapping.
  EDID rewrites need a replug, so per-client EDIDs on one plug are impractical. A virtual DRM output or debugfs
  override could do it per stream.
- Vibepollo extras: "TrueHDR"/RTX HDR on Linux (SDR→HDR inverse tonemap on GPU, `truehdr_peak.cu`), SDR→PQ for
  PyroWave.
- Foundation: HDR Vivid, HDR10+/Dolby Vision application mappings with per-frame dynamic metadata (Windows).
- 10-bit SDR encode is worth enabling regardless (banding).

## 9. Audio pipeline

- Sunshine family:
  - capture from a PulseAudio/PipeWire sink monitor (a dedicated virtual sink so host speakers can be muted),
    `fragsize = frame_size` (one Opus packet);
  - **Opus multistream** `OPUS_APPLICATION_RESTRICTED_LOWDELAY`, **CBR** (`OPUS_SET_VBR(0)`), 48 kHz;
  - packet duration from the client (`packetDuration`, normally 5 ms; 10 ms on weak links);
  - stereo/5.1/7.1, with a "high quality" option at higher bitrate; audio FEC (RS on audio packets);
  - [src: `src/audio.cpp` L120-160, `platform/linux/audio.cpp` L150-160].
- Polaris/Vibepollo add sink management (auto-create, restore default, PipeWire node routing).
- Latency floor: Opus 5 ms frame + 2.5 ms lookahead (RESTRICTED_LOWDELAY) + the PipeWire quantum.
- Ideas for us:
  - capture with a PipeWire stream at quantum 128-256 @48 kHz (2.7-5.3 ms);
  - Opus 2.5 ms or 5 ms frames on a good LAN;
  - timestamp audio against the same clock as video so the client can do A/V sync without buffering video.

## 10. Input

- Sunshine Linux: `inputtino` (uinput/uhid). Keyboard, mouse (relative + absolute), pen, touch. Gamepads: Xbox
  (uinput), DualSense/DS4 (uhid, with motion, touchpad, rumble, LED), Switch Pro.
- Fixes in Nov-Dec 2026 (#6241, #6055, #6020) map absolute input to the captured output on multi-monitor and
  rotated setups. That bug exists on this host too (DP-1 is rotated).
- Vibepollo:
  - ships a **DualSense kernel module** (`vibeshine-ds5` DKMS) for full DS5 emulation incl. haptics
    (`tools/dualsense_haptics`);
  - `libvirtualgamepad`;
  - per-app focus management.
- Polaris: input routing of touch/pen to the stream screen (KWin virtual output only).
- Latency notes:
  - input arrives on the ENet control channel (reliable, ordered). A lost packet stalls later input behind it.
  - For our protocol: send input on its own UDP flow, with redundancy (each packet repeats the last N states) and
    no head-of-line blocking. Inject with `uinput` from a `SCHED_FIFO` thread.
  - Mouse: absolute coordinates mapped against the captured CRTC, not the KWin desktop.
- Gyro/motion: DS5 uhid carries motion; a generic "motion" stream for Android sensors needs a virtual device with
  `INPUT_PROP_ACCELEROMETER`.

## 11. Network, FEC and bitrate control

- **Packetization** (all GameStream hosts):
  - RTP-like video packets of client-chosen size (1392 bytes typical);
  - **Reed-Solomon (nanors) FEC, default 20%**, blocks of ≤255 shards, up to 4 FEC blocks per frame;
  - `minRequiredFecPackets`; optional AES-GCM;
  - [`stream.cpp` L1750-1980](https://github.com/SunshineStream/Sunshine/blob/aa1510907ffddef57a7675cb51d6d2d24e1151a9/src/stream.cpp#L1750-L1980).
- **Send pacing**:
  - `ratecontrol_packets_in_1ms` is fixed at **80% of 1 Gbit/s**, batches ≤64 packets / ≤64 KB;
  - Linux uses **UDP GSO** (`UDP_SEGMENT`) or `sendmmsg`, plus DSCP/`SO_PRIORITY` QoS (`platform/linux/misc.cpp`
    L800-1050).
  - A 150 KB frame therefore takes ≈1.5 ms to leave.
  - Too fast for Wi-Fi bursts (AP queue overflow), too slow for 2.5 GbE PyroWave.
  - **Our host should pace to a measured link rate** and spread a frame over ~25-50% of the frame interval.
- **Loss recovery**: RFI (invalidate the lost frame's refs and the encoder references an older frame) where
  supported, else IDR. Intra refresh (period 300) only when the client asks.
- **Adaptive FEC**: only Foundation (§3.5). The model: binomial tail on observed shard-loss rate, hold/back-off,
  FEC budget subtracted from the encoder bitrate.
- **Bitrate control**:
  - Sunshine: fixed client bitrate.
  - Vibepollo: dynamic NVENC reconfigure without IDR, VBV rescaled.
  - Polaris: "Live Tuning" ABR from client feedback.
  - Foundation: ABR + budget.
  - Nobody does delay-gradient congestion control (GCC/BBR-like). The ENet control channel is the only feedback path.
- **Our earlier client data**: the Odin's Wi-Fi stalls (114 ms-2.7 s every 20-30 s on one AP) dominated latency
  bursts, not the host [prior]. Host-side FEC/pacing must handle short bursts. Long stalls need fast recovery:
  RFI/intra-refresh, drop stale frames instead of queueing them.

## 12. Host latency budget

Definitions:
- **T0** = the game's GPU finishes the frame and presents.
- **T_out** = the last packet of that frame leaves the NIC.
- Moonlight's "host processing latency" = capture timestamp → start of send for that frame
  (`frame_processing_latency` in [`stream.cpp` L1743-1751](https://github.com/SunshineStream/Sunshine/blob/aa1510907ffddef57a7675cb51d6d2d24e1151a9/src/stream.cpp#L1743-L1751)).
  It **excludes** stages 1-2 below.

| Stage | Today: Vibepollo/Polaris KMS on plug @120 Hz, 1080p120 AV1 | Target design | How |
|---|---|---|---|
| 1. Present → compositor latch/flip | avg ~4 ms (half a 120 Hz refresh + KWin margin); worst ~8 ms | **~2 ms** at 240 Hz; **~0-0.5 ms** with VRR/tearing on the plug | plug at 240 Hz; VRR EDID (Q2); tearing (Q3) |
| 2. Flip/commit → capture | uniform 0-8.3 ms, **avg 4.2 ms** (timer) | **≤0.25 ms** | fb_id commit polling (or vblank=1 / virtual DRM events) |
| 3. Import + CSC | 0.2-0.5 ms (re-import + GL + map/unmap) [inferred] | **0.1-0.2 ms** | cached VkImage import, one compute pass, high-priority queue |
| 4. Encode | ~1-1.5 ms (AV1 P1 split, two-pass) [prior 2.3-2.9 ms total for 2+3+4+queueing] | **0.5-0.9 ms** NVENC split; **0.1 ms** PyroWave | split forced, single-pass, async |
| 5. Packetize + FEC | ~0.1-0.2 ms | ~0.1 ms, overlapped per slice | sub-frame slices |
| 6. Send (150 KB @ 800 Mbit/s pacing) | ~1.5 ms | ~0.5-1 ms, overlapped with encode | link-rate pacing; slices leave while later ones encode |
| **Sum (avg)** | **~11-13 ms** | **~3-4 ms (NVENC) / ~2.5-3 ms (PyroWave, 240 Hz)** | |

Polaris's measured 2.3-2.9 ms "host processing" is consistent with stages 3-5 above. Stages 1-2 are invisible in
every existing overlay. **Our host must timestamp T0** (from the commit or present event) and report the full
budget.

---

## 13. What the lowest-latency, highest-quality path looks like on our hardware

Ranked by expected gain per effort. All are host-side and need no GameStream compatibility.

1. **Commit-triggered KMS capture of the dummy plug.** Poll the primary plane `fb_id` from a SCHED_FIFO thread at
   2-4 kHz. Rate-limit to the stream fps with a credit limiter (Vibepollo's `presentation_rate_limiter_t` design).
   - The capability holder is a ~200-line helper with `CAP_SYS_ADMIN` that does `GetFB2` + PRIME export and
     passes fds. Cache per fb.
   - Gain: −4 ms average, −8 ms worst; removes timer-beat judder.
2. **Run the plug at 240 Hz while streaming 120** (1080p240 is in the EDID). Gain: −2 ms average compositor wait.
   Then test VRR (Q2) and tearing (Q3) for another −2 ms.
3. **Vulkan capture/CSC stage**:
   - dma-buf import with modifiers, a cached VkImage per BO;
   - one compute pass covering all planes + cursor + CRTC LUT/CTM + HDR → YUV, written to CUDA-exported memory;
   - high-priority queue.

   Gain: −0.2-0.4 ms, and the game keeps its GPU (#6010 data).
4. **Native NVENC SDK 13 (not FFmpeg)**:
   - ULL, P1-P4 by budget (Foundation-style guard), **split-frame forced**, async with completion events;
   - RFI, infinite GOP, 10-bit, spatial AQ, 1-frame VBV;
   - **sub-frame slice output** (`enableSubFrameWrite`, `reportSliceOffsets`, sliceMode=3 with 4-8 slices).

   Gain: −0.5 ms encode at 1080p, plus overlap of encode with send.
5. **Pacing to the measured link**, with adaptive FEC (Foundation model), ABR via NVENC reconfigure, RFI on loss,
   and dropping stale frames instead of queueing them.
6. **PyroWave mode** for wired/2.5 GbE or very strong 6 GHz links. It reuses stage 3. Gain: −0.5-1 ms encode
   versus NVENC, no reference chain, best quality per *latency*. Costs 5-10× the bandwidth.
7. **Event-driven capture without polling**, later. Either `nvidia_drm.vblank=1` (owner decision; Q4), or a pvd_drm /
   vibeshine_drm-style virtual output with a present ioctl + sync_file. The virtual-output route is only worth it if
   the dummy plug becomes a limit (per-client EDID/HDR luminance, exact mHz refresh like 119.880 vs 120.000, multiple
   concurrent streams).
8. **Full T0→T_out timestamps in-band.** Gives an honest host-latency stat and lets the client pace by true
   capture time. Note the earlier finding that "pace by host frame times" hurt on the client [prior]. The stat is
   for measurement, not necessarily for pacing.

What **not** to rely on:
- NvFBC (X11 only).
- KMS writeback (nvidia-drm has none).
- The current KWin VO/portal path in Polaris/Vibepollo on NVIDIA (CPU). Upstream Sunshine's new zero-copy portal
  path is worth a benchmark against KMS, mainly for windows/desktop streams without a plug.
- gamescope nested sessions work for "game mode", but on NVIDIA they add a session layer and the gamescope NVIDIA
  quirks.

---

## 14. Known bugs and traps that affect latency or quality

| Issue | Effect | Where |
|---|---|---|
| KWin overlay planes not captured by KMS grab | missing content / crash | [Sunshine #5373](https://github.com/SunshineStream/Sunshine/issues/5373) |
| HDR blob-ID churn → capture reinit | black / one-frame output | [Sunshine #5894](https://github.com/SunshineStream/Sunshine/issues/5894) |
| NVIDIA lacks implicit sync for readers | stale frame jumps (portal), black/partial frames (wlr) | [#6228](https://github.com/SunshineStream/Sunshine/pull/6228), [#6248](https://github.com/SunshineStream/Sunshine/pull/6248) |
| Per-frame GL↔CUDA map/unmap | game loses ~15% GPU | [#6010](https://github.com/SunshineStream/Sunshine/pull/6010) |
| Vulkan encoder on NVIDIA can't import an Intel-modifier KWin buffer | failure on hybrid | [#5846](https://github.com/SunshineStream/Sunshine/issues/5846) |
| Cross-GPU DMA-BUF not sampleable by NVIDIA GL | must copy through RAM | [#5873](https://github.com/SunshineStream/Sunshine/pull/5873) |
| Polaris KWin VO on NVIDIA = SHM CPU path | ~70 fps cap | [prior]; [Polaris #795](https://github.com/papi-ux/polaris/issues/795) |
| Polaris whole-Hz refresh | 119.877 Hz output for 120 request; beat with stream rate | [prior], `process.cpp` |
| Vibepollo module/host version skew after updates | latency bursts until reboot | [prior] |
| `nvidia_drm.vblank=N` default | no vblank/sequence events: every host falls back to timers on NVIDIA | [measured]; Zenith README |
| Timer capture vs 119.88/120 mismatch | periodic duplicate/skip (judder) | [inferred from all timer loops] |
| NVIDIA KWin idle-off/DPMS GPU wedges | host hang | Vibepollo LEARNINGS (Xid 109/119), and this host's own history |

---

## 15. Open questions and experiments (need a test or an owner decision)

- **Q1: Commit-polling correctness.**
  - When `fb_id` changes on the plug's primary plane, has KWin's rendering finished?
  - Test: a moving frame-counter pattern on the plug. Capture at the fb change (immediate vs +1 ms vs after the
    next change), and look for torn or stale frames.
  - Also measure the fb-change → flip offset, either with vblank events if Q4 is approved or with a photodiode on
    a real monitor in the same mode.
  - Read KWin 6.8.3 `drm_commit_thread.cpp` to see whether it waits for buffer fences before commit on NVIDIA.
- **Q2: VRR on the dummy plug.** Does nvidia-drm set `vrr_capable=1` on HDMI-A-1 if the EDID carries an HDMI 2.1
  VRR range (HF-VSDB VRRmin/VRRmax) or an AMD FreeSync VSDB? Does KWin then use adaptive sync on a fullscreen game?
  - Requires an EDID rewrite (the tool exists) + replug.
  - **Owner approval**: it touches the plug EEPROM.
- **Q3: Tearing/async flips** on NVIDIA + KWin 6.8 for a fullscreen direct-scanout game on the plug.
- **Q4: `nvidia_drm.vblank=1`.** Side effects on KWin/NVIDIA stability and power. **Owner approval required**
  (module parameter + reboot).
- **Q5: debugfs `edid_override` on nvidia-drm** (Zenith's trick, on the free HDMI-A-2/DP ports). If it works:
  per-stream EDID (client luminance, exact 119.880 mode) without touching the plug EEPROM or loading DKMS. Root-only
  test, **owner approval**.
- **Q6: NVENC internal ARGB→YUV** vs our compute CSC: quality (chroma filter, matrix) and time.
- **Q7: GPU priority.** Does a REALTIME-priority Vulkan queue or a max-priority CUDA stream keep CSC under 0.3 ms
  while a GPU-bound game runs (Cyberpunk-class)? Measure with a GPU-bound load and timestamps.
- **Q8: Sub-frame output.** Slice-level latency gain end-to-end, given the Odin's MediaCodec. Can it take partial
  frames? (Agent 2.) Otherwise the gain is limited to overlapping network send with encode.
- **Q9: Upstream Sunshine pre-release (v2026.1210) kwingrab/portal on NVIDIA.** Is it really zero-copy and 120 fps
  on this host? It would be the reference "no plug" path. Testing it means installing another host, which is a
  change: owner approval.
- **Q10: PyroWave over the Odin's Wi-Fi.** Sustained 300-500 Mbit/s with <1% loss at the play position? Needs
  agent 2/3's network data.

---

## 16. Sources

Code (commits in §0):
- Sunshine
  - [`src/platform/linux/kmsgrab.cpp`](https://github.com/SunshineStream/Sunshine/blob/aa1510907ffddef57a7675cb51d6d2d24e1151a9/src/platform/linux/kmsgrab.cpp)
  - [`capture_loop.h`](https://github.com/SunshineStream/Sunshine/blob/aa1510907ffddef57a7675cb51d6d2d24e1151a9/src/platform/linux/capture_loop.h)
  - [`cuda.cpp`](https://github.com/SunshineStream/Sunshine/blob/aa1510907ffddef57a7675cb51d6d2d24e1151a9/src/platform/linux/cuda.cpp)
  - [`pipewire.cpp`](https://github.com/SunshineStream/Sunshine/blob/aa1510907ffddef57a7675cb51d6d2d24e1151a9/src/platform/linux/pipewire.cpp)
  - [`kwingrab.cpp`](https://github.com/SunshineStream/Sunshine/blob/aa1510907ffddef57a7675cb51d6d2d24e1151a9/src/platform/linux/kwingrab.cpp)
  - [`vulkan_encode.cpp`](https://github.com/SunshineStream/Sunshine/blob/aa1510907ffddef57a7675cb51d6d2d24e1151a9/src/platform/linux/vulkan_encode.cpp)
  - [`src/video.cpp`](https://github.com/SunshineStream/Sunshine/blob/aa1510907ffddef57a7675cb51d6d2d24e1151a9/src/video.cpp)
  - [`src/nvenc/nvenc_base.cpp`](https://github.com/SunshineStream/Sunshine/blob/aa1510907ffddef57a7675cb51d6d2d24e1151a9/src/nvenc/nvenc_base.cpp)
  - [`src/stream.cpp`](https://github.com/SunshineStream/Sunshine/blob/aa1510907ffddef57a7675cb51d6d2d24e1151a9/src/stream.cpp)
  - [`src/audio.cpp`](https://github.com/SunshineStream/Sunshine/blob/aa1510907ffddef57a7675cb51d6d2d24e1151a9/src/audio.cpp)
- Vibepollo
  - [`kmsgrab.cpp`](https://github.com/Nonary/Vibepollo/blob/227cd5ef792e80fdbaf23a281bd705a392ad67be/src/platform/linux/kmsgrab.cpp)
  - [`kmsgrab_pacing.h`](https://github.com/Nonary/Vibepollo/blob/227cd5ef792e80fdbaf23a281bd705a392ad67be/src/platform/linux/kmsgrab_pacing.h)
  - [`nvenc_base.cpp`](https://github.com/Nonary/Vibepollo/blob/227cd5ef792e80fdbaf23a281bd705a392ad67be/src/nvenc/nvenc_base.cpp)
  - [`docs/linux/LEARNINGS.md`](https://github.com/Nonary/Vibepollo/blob/227cd5ef792e80fdbaf23a281bd705a392ad67be/docs/linux/LEARNINGS.md)
  - [`docs/linux/pyrowave.md`](https://github.com/Nonary/Vibepollo/blob/227cd5ef792e80fdbaf23a281bd705a392ad67be/docs/linux/pyrowave.md)
- Polaris
  - [`kmsgrab.cpp`](https://github.com/papi-ux/polaris/blob/7fc6a3024774d3742d559072283952a527539cd8/src/platform/linux/kmsgrab.cpp)
  - [README](https://github.com/papi-ux/polaris/blob/7fc6a3024774d3742d559072283952a527539cd8/README.md)
- Foundation
  - [`frame_budget.cpp`](https://github.com/AlkaidLab/foundation-sunshine/blob/c4fbcef47d53eb0a8213a10eee2032db27ac2545/src/nvenc/frame_budget.cpp)
  - [dynamic FEC](https://github.com/AlkaidLab/foundation-sunshine/blob/c4fbcef47d53eb0a8213a10eee2032db27ac2545/docs/dynamic-fec.zh-CN.md)
  - [PyroWave research](https://github.com/AlkaidLab/foundation-sunshine/blob/c4fbcef47d53eb0a8213a10eee2032db27ac2545/docs/pyrowave_sunshine_research.md)
- Apollo: [README](https://github.com/ClassicOldSong/Apollo/blob/adc5c5a0bd80831ce495434bb16aee2cd4175fb8/README.md)
- Zenith: [README + `kmsgrab.cpp` `wait_vblank()` + `providers/drm_debugfs.py`](https://github.com/jacksonpate/zenith)
- Hermes: [Open-Pantheon/Hermes wiki](https://github.com/Open-Pantheon/Hermes/wiki)
- PyroWave
  - [README](https://github.com/Themaister/pyrowave/blob/a32b05e03d70826b19d4d11ff74fe166ed74371b/README.md)
  - [subjective eval](https://github.com/Themaister/pyrowave/blob/a32b05e03d70826b19d4d11ff74fe166ed74371b/eval-results/bitrate-evaluation.md)
  - [objective eval](https://github.com/Themaister/pyrowave/blob/a32b05e03d70826b19d4d11ff74fe166ed74371b/eval-results/objective-bitrate-evaluation.md)
- NVIDIA open kernel modules ([nvidia-drm](https://github.com/NVIDIA/open-gpu-kernel-modules/tree/main/kernel-open/nvidia-drm)):
  `vrr_capable` from detect params, no writeback connector.

Articles:
- [Themaister: PyroWave (2025-06)](https://themaister.net/blog/2025/06/16/i-designed-my-own-ridiculously-fast-game-streaming-video-codec-pyrowave/)
- [Themaister: measuring input latency with VK_EXT_present_timing (2026-07)](https://themaister.net/blog/2026/07/)
- [Phoronix: Valve introduces PyroWave in Steam beta](https://www.phoronix.com/news/valve-steam-beta-pyrowave)
- [Tom's Hardware: Steam adds PyroWave](https://www.tomshardware.com/video-games/pc-gaming/steam-adds-low-latency-pyrowave-codec-to-remote-play-new-codec-offers-better-game-streaming-on-local-networks-but-costs-5-10-times-more-bandwidth)
- [Vibepollo 2.0.0 release notes](https://newreleases.io/project/github/Nonary/Vibepollo/release/2.0.0)
- [Vibepollo v1.18.0-beta.2 notes](https://newreleases.io/project/github/Nonary/Vibepollo/release/v1.18.0-beta.2)
- [NVIDIA driver README: Wayland issues (NvFBC)](https://download.nvidia.com/XFree86/Linux-x86_64/560.35.03/README/wayland-issues.html)
- [NVIDIA Capture SDK](https://developer.nvidia.com/capture-sdk)

Local measurements (reproducible; scripts not committed):
- `ffmpeg -benchmark` runs in §7.2.
- The read-only DRM probes in §5.3 (`drmModeGetPlane` polling + `drmWaitVBlank`/`drmCrtcGetSequence`/
  `drmCrtcQueueSequence` on card1).
- `nvidia-smi -q`; `modetest -M nvidia-drm -c/-p` (read-only property dump);
  `journalctl -u vibepollo.service` (Vibepollo 2.18.9 session lines).
