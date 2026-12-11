// PipeWire capture of the default sink's monitor -> Opus (48 kHz stereo, 5 ms frames, RESTRICTED_LOWDELAY, CBR).
#pragma once
#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <vector>

namespace swag::host {

struct AudioConfig {
    int sample_rate = 48000;
    int channels = 2;
    int frame_samples = 240;  // 5 ms
    int bitrate = 192000;
    std::string target;       // empty = default sink monitor
};

class AudioCapture {
public:
    // on_frame(opus bytes, capture time CLOCK_MONOTONIC µs of the frame's first sample)
    using FrameFn = std::function<void(const uint8_t*, size_t, uint64_t)>;
    static std::unique_ptr<AudioCapture> create(const AudioConfig& c, FrameFn fn, std::string* err);
    virtual ~AudioCapture() = default;
    virtual void stop() = 0;
    virtual uint64_t frames() const = 0;
    virtual uint64_t overruns() const = 0;
    virtual double quantum_ms() const = 0;  // last PipeWire buffer duration seen
};

}  // namespace swag::host
