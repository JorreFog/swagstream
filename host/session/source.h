// Video sources the session can stream: host-capture-encode's VideoPipeline (KMS or GPU test pattern) or a
// GPU-free synthetic source (random payload with a verifiable header; network tests and CI).
#pragma once
#include <array>
#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <vector>

namespace swag::host {

struct SourceSlice {
    uint32_t frame_id = 0;
    uint8_t index = 0, count = 1;  // count 0 = unknown until `last`
    bool last = true, keyframe = false;
    uint32_t ref_frame_id = 0;     // 0 = intra
    const uint8_t* data = nullptr;
    size_t size = 0;
    uint64_t detect_us = 0, capture_done_us = 0, encode_start_us = 0, encode_done_us = 0;  // CLOCK_MONOTONIC
    bool hdr = false;      // what this frame is actually coded as
    uint8_t transfer = 1;  // VUI transfer: 1 BT.709, 16 PQ, 18 HLG
};

struct SourceConfig {
    int kind = 0;  // SourceKind
    std::string connector;
    uint32_t width = 1920, height = 1080, fps = 120;
    bool ten_bit = true;
    int slices = 4;
    bool subframe = false;
    int preset = 1;
    uint32_t bitrate_kbps = 60000;
    // Colour: 0 auto (follow the compositor's HDR state), 1 SDR, 2 HDR (matches swag::ColorMode). HDR is BT.2020
    // PQ Main10 + mastering/CLL SEI, tone-mapped on the host to the client's display volume.
    int color = 1;
    bool rt = true;  // synthetic source thread: SCHED_FIFO 10 best effort (the VideoPipeline thread does its own)
    float target_max_nits = 0, target_avg_nits = 0, target_min_nits = 0;  // client panel (0 = unknown)
    // HDR scan-out streamed as SDR: nits that become SDR white (0 = KWin's sdr-brightness of the connector, else
    // 203) and the highlight knee (1 = clip).
    float sdr_white_nits = 0;
    float sdr_knee = 1.0f;
};

// KWin's SDR reference luminance ("sdr-brightness", nits) of a connector from `kscreen-doctor -j`; 0 if unknown.
float kwin_sdr_brightness(const std::string& connector);
// KWin HDR state of a connector from `kscreen-doctor -o` (1 on, 0 off, -1 unknown) and switching it.
int kwin_hdr_enabled(const std::string& connector);
bool kwin_set_hdr(const std::string& connector, bool on);
// `kscreen-doctor output.<connector>.<op> ...` (argv, no shell); ops like "enable", "disable", "mode.53".
bool kwin_apply(const std::string& connector, const std::vector<std::string>& ops);
struct KwinOutput;
bool kwin_output(const std::string& connector, KwinOutput& out);

class FrameSource {
public:
    using SliceFn = std::function<void(const SourceSlice&)>;
    virtual ~FrameSource() = default;
    virtual bool start(SliceFn fn, std::string* err) = 0;
    virtual void stop() = 0;
    virtual void ack(uint32_t frame_id) = 0;
    virtual void lost(uint32_t first, uint32_t last) = 0;
    virtual void request_keyframe() = 0;
    virtual void set_bitrate(uint32_t kbps) = 0;
    virtual void set_marker(bool on) = 0;
    virtual std::string describe() const = 0;
    // Phase alignment: move all future capture/frame times by `ns` (positive = later). false = source can't.
    virtual bool shift_phase_ns(int64_t ns) { (void)ns; return false; }
    // Live colour change (0 auto, 1 SDR, 2 HDR); next frame is an IDR. false = not supported -> restart the source.
    virtual bool set_color(int color) { (void)color; return false; }
    virtual void set_display(float max_nits, float avg_nits, float min_nits) { (void)max_nits, (void)avg_nits, (void)min_nits; }
    // DISPLAY_LUMINANCE: live tone-map target (CSC only, no IDR). 0 = keep the current value of that field.
    // Returns false if the source can't (synthetic, SDR-only).
    virtual bool set_display_live(float peak_nits, float sdr_white_nits, float min_nits) {
        (void)peak_nits, (void)sdr_white_nits, (void)min_nits;
        return false;
    }
    virtual double encode_p50_ms() const { return 0; }
    virtual double encode_p99_ms() const { return 0; }
    virtual double capture_p50_ms() const { return 0; }
};

// True when this build's source of that kind can produce HDR10.
bool source_hdr_capable(int kind);
std::unique_ptr<FrameSource> make_source(const SourceConfig& c, std::string* err);

// Synthetic payload header: "SYNT" | u32 frame_id | u32 slice size | u32 crc32(rest) (verifiable by swag-recv).
bool verify_synthetic(const uint8_t* p, size_t n, uint32_t* frame_id_out);
uint32_t crc32(const uint8_t* p, size_t n);

}  // namespace swag::host
