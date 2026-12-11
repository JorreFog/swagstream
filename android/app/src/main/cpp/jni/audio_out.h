// Audio output (owner: android-app): Opus 48 kHz stereo 5 ms frames (PROTOCOL.md §9) -> jitter buffer -> Oboe
// (AAudio, LowLatency, Exclusive requested; the Odin has no MMAP output so it lands on the FastMixer path, 02 §1.5).
// Redundant copies fill gaps, Opus PLC covers the rest, drift trimming keeps the queue near its target.
#pragma once
#include <oboe/Oboe.h>

#include <atomic>
#include <cstdint>
#include <memory>
#include <mutex>
#include <vector>

struct OpusDecoder;

namespace swag::android {

struct AudioStats {
    uint32_t frames_rx = 0, frames_played = 0, frames_plc = 0, frames_redundant_used = 0, frames_dropped_late = 0;
    uint32_t trims = 0, underruns = 0, xruns = 0;
    float buffer_ms = 0;
    int32_t burst_frames = 0, buffer_capacity = 0;
    bool exclusive = false, low_latency = false, aaudio = false;
};

class AudioOut : public oboe::AudioStreamDataCallback, public oboe::AudioStreamErrorCallback {
public:
    AudioOut(int channels = 2, int frame_samples = 240);
    ~AudioOut() override;
    bool open();
    void close();

    // A decrypted AUDIO payload (PROTOCOL.md §9), whole.
    void on_packet(const uint8_t* p, size_t n);
    // frames[i] = Opus frame for seq - i (i = 0 newest; redundant copies after it)
    void on_frames(uint32_t seq, const uint8_t* const* frames, const int* lens, int count);

    AudioStats stats();

    oboe::DataCallbackResult onAudioReady(oboe::AudioStream* s, void* data, int32_t frames) override;
    void onErrorAfterClose(oboe::AudioStream* s, oboe::Result r) override;

private:
    void decode_into_ring(const uint8_t* opus, int len);   // len 0 = PLC
    size_t ring_frames() const;

    int channels_, frame_samples_;
    OpusDecoder* dec_ = nullptr;
    std::shared_ptr<oboe::AudioStream> stream_;
    std::mutex mu_;
    std::vector<int16_t> ring_;     // interleaved
    size_t rd_ = 0, wr_ = 0;        // in samples (interleaved), monotonically increasing
    bool have_seq_ = false;
    uint32_t next_seq_ = 0;         // next audio_seq to decode
    bool primed_ = false;
    int64_t over_since_us_ = 0;
    AudioStats st_{};
    std::vector<int16_t> pcm_;
};

}  // namespace swag::android
