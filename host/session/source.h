// Video sources the session can stream: host-capture-encode's VideoPipeline (KMS or GPU test pattern) or a
// GPU-free synthetic source (random payload with a verifiable header; network tests and CI).
#pragma once
#include <cstdint>
#include <functional>
#include <memory>
#include <string>

namespace swag::host {

struct SourceSlice {
    uint32_t frame_id = 0;
    uint8_t index = 0, count = 1;  // count 0 = unknown until `last`
    bool last = true, keyframe = false;
    uint32_t ref_frame_id = 0;     // 0 = intra
    const uint8_t* data = nullptr;
    size_t size = 0;
    uint64_t detect_us = 0, capture_done_us = 0, encode_start_us = 0, encode_done_us = 0;  // CLOCK_MONOTONIC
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
};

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
    virtual double encode_p50_ms() const { return 0; }
    virtual double encode_p99_ms() const { return 0; }
    virtual double capture_p50_ms() const { return 0; }
};

std::unique_ptr<FrameSource> make_source(const SourceConfig& c, std::string* err);

// Synthetic payload header: "SYNT" | u32 frame_id | u32 slice size | u32 crc32(rest) (verifiable by swag-recv).
bool verify_synthetic(const uint8_t* p, size_t n, uint32_t* frame_id_out);
uint32_t crc32(const uint8_t* p, size_t n);

}  // namespace swag::host
