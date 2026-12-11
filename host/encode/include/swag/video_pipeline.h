// SPDX-License-Identifier: MIT
// swagstream host video pipeline: capture (KMS scan-out of the dummy plug, or a synthetic test pattern)
// -> GPU colour conversion -> NVENC. The API host-session-net calls. Owned by host-capture-encode.
//
// Threading: start() spawns one pipeline thread (poll/capture/convert/encode). The SliceCallback runs on
// that thread: keep it short (packetise + hand to the sender, don't block). Control calls (ack_frame,
// lost_frames, set_bitrate, request_keyframe, set_marker) are thread-safe and take effect on the next frame.
//
// Frame ids are dense: 1, 2, 3, ... in encode order (one id per encoded frame, never reused in a session).
#pragma once

#include <cstdint>
#include <functional>
#include <memory>
#include <string>

namespace swag {

enum class VideoCodec : uint8_t { HEVC = 1, AV1 = 2, H264 = 3 };
enum class VideoSource : uint8_t { Kms = 1, TestPattern = 2 };

// How the encoder picks its reference after a loss (03 §4.3, ARCHITECTURE decision 3).
enum class RefPolicy : uint8_t {
    Optimistic = 1,  // predict from the previous frame; on lost_frames() switch to the newest acked one
    AckedOnly = 2,   // always predict from the newest frame the client acknowledged (needs LTR support)
};

// Colour: Auto follows what KWin sends to the plug (HDR_OUTPUT_METADATA PQ/HLG -> BT.2020 PQ/HLG Main10 with
// mastering-display + CLL metadata on key frames; otherwise BT.709 SDR). Changes mid-stream -> new IDR.
enum class ColorMode : uint8_t { Auto = 0, Sdr = 1, Hdr = 2 };

// Client display colour volume (Android Display.getHdrCapabilities). 0 = unknown -> no host tone mapping.
struct DisplayVolume {
    float max_nits = 0;      // peak
    float max_avg_nits = 0;  // max frame-average
    float min_nits = 0;
    // PQ level (nits) that looks like the user's SDR white on the client right now (0 = no anchor): the content's
    // reference white (KMS: VideoConfig::sdr_white_nits = KWin's SDR brightness; else 203) is scaled there before
    // tone-mapping to max_nits (DISPLAY_LUMINANCE).
    float sdr_white_nits = 0;
    bool operator==(const DisplayVolume&) const = default;
};

struct VideoConfig {
    VideoSource source = VideoSource::Kms;
    std::string connector = "HDMI-A-1";  // Kms source
    uint32_t width = 1920, height = 1080;  // encode size; Kms source scales the fb if it differs
    uint32_t fps = 120;                    // max stream rate (credit limiter if the plug runs faster)
    double poll_hz = 4000;                 // Kms: fb-id poll rate (capture trigger)
    VideoCodec codec = VideoCodec::HEVC;
    bool ten_bit = true;                   // Main10 / P010 (SDR content is still BT.709)
    uint32_t bitrate_kbps = 80000;
    float vbv_frames = 1.0f;               // VBV size in frames of average size
    int preset = 1;                        // NVENC P1..P7
    int split_mode = 2;                    // NV_ENC_SPLIT_*: 0 auto, 1 auto-forced, 2 two-forced, 15 disabled
    int slices = 4;                        // slices per frame (HEVC/H264) / tile columns (AV1)
    bool subframe_readback = false;        // deliver slices as each finishes (forces split_mode = disabled)
    RefPolicy ref_policy = RefPolicy::Optimistic;
    bool spatial_aq = false;
    ColorMode color = ColorMode::Auto;      // HDR needs ten_bit
    // HDR tone mapping on the host (BT.2390 EETF in the CSC pass) from the content's max luminance to the
    // client's display. content_max_nits 0 = max(KWin's HDR_OUTPUT_METADATA max, the plug's EDID peak), 10000
    // if neither is known.
    DisplayVolume display;
    bool tone_map = true;
    float content_max_nits = 0;
    // HDR source (KWin plug in HDR, or pattern_hdr) streamed as SDR: tone-map in the CSC pass with this many nits
    // as SDR white (KWin's SDR reference luminance; 0 = 203). sdr_knee < 1 keeps highlight detail by rolling off
    // from knee * white instead of clipping (SDR white then lands below 1.0).
    float sdr_white_nits = 0;
    float sdr_knee = 1.0f;
    // HDR->SDR inverse: 0 auto (KMS: PQ-relative, matching KWin; test pattern: nits), 1 nits (PQ -> nits /
    // white -> BT.709 gamma 2.2), 2 PQ-relative (value = PQ code / PQ(white), what KWin does to SDR content).
    int sdr_inverse = 0;
    // Test pattern only:
    float pattern_noise = 0.0f;            // 0..1 per-pixel noise amplitude (encoder load)
    bool pattern_cursor = false;
    bool pattern_hdr = false;
    // KMS static screens: the current scan-out is encoded at start (IDR) even if nothing changes, and re-encoded
    // at idle_refresh_fps while nothing changes for idle_after_ms (0 = off). A loss report or IDR request while
    // idle is answered at once with a refresh, so a lost frame never leaves a stale picture.
    double idle_refresh_fps = 5.0;
    int idle_after_ms = 100;              // PQ layout whatever the stream colour (HDR -> SDR test); needs ten_bit           // composite a synthetic 64x64 cursor plane (overlay path test)
};

struct FrameTimes {
    // CLOCK_MONOTONIC nanoseconds. 0 = not applicable.
    int64_t detect_ns = 0;       // capture trigger: poll saw the new fb (Kms) / pattern frame start (test)
    int64_t acquire_ns = 0;      // dma-buf fds in hand (helper/GETFB2 done)
    int64_t csc_done_ns = 0;     // colour conversion finished (CPU saw the fence)
    int64_t encode_start_ns = 0; // nvEncEncodePicture called
    int64_t encode_done_ns = 0;  // bitstream locked (whole frame) / slice available (subframe)
};

struct EncodedSlice {
    uint64_t frame_id = 0;
    uint32_t slice_index = 0;
    uint32_t slice_count = 0;  // 0 if unknown until the last slice
    bool last_in_frame = false;
    bool keyframe = false;     // IDR / AV1 key frame
    uint64_t ref_frame_id = 0; // frame this one predicts from (0 = intra / unknown)
    const uint8_t* data = nullptr;  // Annex-B (HEVC/H264) or AV1 OBUs (low-overhead format)
    size_t size = 0;
    FrameTimes times;
    uint64_t source_frame_number = 0;  // test pattern frame counter (0 for Kms)
    bool hdr = false;                  // BT.2020 + PQ/HLG (metadata in-band on key frames)
    uint8_t transfer = 1;              // VUI transfer_characteristics: 1 BT.709, 16 PQ, 18 HLG
};

using SliceCallback = std::function<void(const EncodedSlice&)>;

struct VideoStats {
    uint64_t frames_encoded = 0, frames_dropped = 0, keyframes = 0, recoveries = 0;
    uint64_t implicit_fence_waits = 0;
    uint64_t overlay_frames = 0;  // frames with >= 1 cursor/overlay plane composited
    uint64_t refresh_frames = 0;  // KMS: re-encodes of an unchanged scan-out (session start, idle refresh, loss repair)
    int64_t phase_shift_ns = 0;   // test pattern: total frame-clock shift applied by shift_phase()  // captured fb still had an unsignalled write fence (GPU waited on it)
    uint64_t import_misses = 0, import_hits = 0;
    double fps = 0;
    // per-stage ms over the last ~2 s: p50 / p99
    double detect_to_acquire_p50 = 0, detect_to_acquire_p99 = 0;
    double csc_p50 = 0, csc_p99 = 0;          // fds -> CSC done (CPU wall: import lookup, submit, fence)
    double csc_gpu_p50 = 0, csc_gpu_p99 = 0;  // GPU timestamp delta of the compute pass alone
    double encode_p50 = 0, encode_p99 = 0;
    double total_p50 = 0, total_p99 = 0;  // detect -> encode done
    std::string describe;                 // capture path, GPU queue, encoder caps
};

class VideoPipeline {
public:
    static std::unique_ptr<VideoPipeline> create(const VideoConfig& cfg, std::string* err);
    virtual ~VideoPipeline() = default;

    virtual bool start(SliceCallback cb, std::string* err) = 0;
    virtual void stop() = 0;

    // Client feedback. ack: frame fully received (all slices). lost: frames [first, last] will never be
    // complete -> next frame references the newest acked frame older than `first` (no IDR unless that
    // frame has left the encoder's reference window).
    virtual void ack_frame(uint64_t frame_id) = 0;
    virtual void lost_frames(uint64_t first, uint64_t last) = 0;
    virtual void request_keyframe() = 0;
    virtual void set_bitrate(uint32_t kbps) = 0;
    // Test pattern marker square on/off (latency harness: host flips it when the injected input arrives).
    virtual void set_marker(bool on) = 0;
    // Switch SDR/HDR/Auto live (client toggled HDR): next frame is an IDR with the new colour config.
    virtual void set_color(ColorMode m) = 0;
    // Client display volume changed (or arrived after create): new tone-map target + metadata, next frame is an IDR.
    virtual void set_display(const DisplayVolume& d) = 0;
    // Same target change, but only the CSC tone-map parameters move: no encoder reconfigure, no IDR, SEI
    // mastering data unchanged (the client asked for this volume). For live brightness changes.
    virtual void set_display_live(const DisplayVolume& d) = 0;

    // Phase alignment: move the frame timing by ns (positive = future frames come later). Test pattern: shifts its
    // frame clock, applied at most half a frame period per frame (the rest carries over), so no burst or gap.
    // KMS: no-op (frame timing follows the plug/game), returns false.
    virtual bool shift_phase(int64_t ns) = 0;

    virtual VideoStats stats() const = 0;
};

}  // namespace swag
