#include "audio_out.h"

#include <android/log.h>
#include <opus.h>

#include <algorithm>
#include <cstring>

#include "input_sender.h"   // mono_ns

#define LOG_TAG "swagaudio"
#define LOGI(...) __android_log_print(ANDROID_LOG_INFO, LOG_TAG, __VA_ARGS__)
#define LOGW(...) __android_log_print(ANDROID_LOG_WARN, LOG_TAG, __VA_ARGS__)

namespace swag::android {

namespace {
constexpr size_t kRingFrames = 48000 / 4;   // 250 ms capacity
constexpr int kTargetMs = 10;               // steady-state queue target (2 Opus frames + 2 bursts in Oboe)
constexpr int kTrimAboveMs = 20;            // sustained above this -> drop one 5 ms frame
constexpr int64_t kTrimHoldUs = 500'000;
template <typename T> T rd(const uint8_t* p) { T v; std::memcpy(&v, p, sizeof v); return v; }
}  // namespace

AudioOut::AudioOut(int channels, int frame_samples) : channels_(channels), frame_samples_(frame_samples) {
    ring_.assign(kRingFrames * channels_, 0);
    pcm_.resize(size_t(frame_samples_) * channels_ * 6);   // room for 30 ms (largest Opus frame decoded at once)
}

AudioOut::~AudioOut() { close(); }

bool AudioOut::open() {
    int err = 0;
    dec_ = opus_decoder_create(48000, channels_, &err);
    if (!dec_ || err != OPUS_OK) { LOGW("opus_decoder_create: %d", err); return false; }
    oboe::AudioStreamBuilder b;
    b.setDirection(oboe::Direction::Output)
        ->setPerformanceMode(oboe::PerformanceMode::LowLatency)
        ->setSharingMode(oboe::SharingMode::Exclusive)
        ->setFormat(oboe::AudioFormat::I16)
        ->setChannelCount(channels_)
        ->setSampleRate(48000)
        ->setSampleRateConversionQuality(oboe::SampleRateConversionQuality::Fastest)
        ->setUsage(oboe::Usage::Game)
        ->setContentType(oboe::ContentType::Music)
        ->setDataCallback(this)
        ->setErrorCallback(this);
    oboe::Result r = b.openStream(stream_);
    if (r != oboe::Result::OK) { LOGW("openStream: %s", oboe::convertToText(r)); return false; }
    // smallest safe buffer: 2 bursts
    stream_->setBufferSizeInFrames(stream_->getFramesPerBurst() * 2);
    st_.burst_frames = stream_->getFramesPerBurst();
    st_.buffer_capacity = stream_->getBufferCapacityInFrames();
    st_.exclusive = stream_->getSharingMode() == oboe::SharingMode::Exclusive;
    st_.low_latency = stream_->getPerformanceMode() == oboe::PerformanceMode::LowLatency;
    st_.aaudio = stream_->getAudioApi() == oboe::AudioApi::AAudio;
    LOGI("audio: api=%s sharing=%s perf=%s burst=%d bufsize=%d rate=%d", st_.aaudio ? "AAudio" : "OpenSL",
         st_.exclusive ? "exclusive" : "shared", st_.low_latency ? "low-latency" : "other", st_.burst_frames,
         stream_->getBufferSizeInFrames(), stream_->getSampleRate());
    r = stream_->requestStart();
    return r == oboe::Result::OK;
}

void AudioOut::close() {
    if (stream_) { stream_->stop(); stream_->close(); stream_.reset(); }
    if (dec_) { opus_decoder_destroy(dec_); dec_ = nullptr; }
}

size_t AudioOut::ring_frames() const { return (wr_ - rd_) / size_t(channels_); }

void AudioOut::decode_into_ring(const uint8_t* opus, int len) {
    const int n = opus_decode(dec_, len ? opus : nullptr, len, pcm_.data(), frame_samples_, 0);
    if (n <= 0) return;
    const size_t samples = size_t(n) * channels_;
    if ((wr_ - rd_) + samples > ring_.size()) { rd_ = wr_ + samples - ring_.size(); }   // overflow: drop oldest
    for (size_t i = 0; i < samples; ++i) ring_[(wr_ + i) % ring_.size()] = pcm_[i];
    wr_ += samples;
}

void AudioOut::on_packet(const uint8_t* p, size_t n) {
    if (n < 16 || !dec_) return;
    const uint32_t seq = rd<uint32_t>(p);
    const uint8_t red = p[12];
    // collect (seq - i) frames
    const uint8_t* frames[3]{};
    int lens[3]{};
    size_t off = 14;
    for (int i = 0; i <= red && i < 3; ++i) {
        if (off + 2 > n) break;
        const uint16_t l = rd<uint16_t>(p + off);
        off += 2;
        if (off + l > n) break;
        frames[i] = p + off;
        lens[i] = l;
        off += l;
    }
    on_frames(seq, frames, lens, std::min<int>(red + 1, 3));
}

void AudioOut::on_frames(uint32_t seq, const uint8_t* const* frames, const int* lens, int count) {
    const int red = count - 1;
    std::lock_guard lk(mu_);
    ++st_.frames_rx;
    if (!have_seq_) { have_seq_ = true; next_seq_ = seq; }
    const int32_t ahead = int32_t(seq - next_seq_);
    if (ahead < 0) { ++st_.frames_dropped_late; return; }
    if (ahead > 20) { next_seq_ = seq; }   // long gap: resync, no PLC storm
    while (int32_t(seq - next_seq_) > 0) {
        const int back = int(seq - next_seq_);   // redundant copy index
        if (back <= red && back < 3 && frames[back]) {
            decode_into_ring(frames[back], lens[back]);
            ++st_.frames_redundant_used;
        } else {
            decode_into_ring(nullptr, 0);
            ++st_.frames_plc;
        }
        ++next_seq_;
    }
    if (frames[0]) decode_into_ring(frames[0], lens[0]);
    ++next_seq_;

    // drift trimming: sustained queue above kTrimAboveMs -> drop one 5 ms frame from the head
    const int64_t now = mono_ns() / 1000;
    const float q_ms = ring_frames() / 48.0f;
    if (q_ms > kTrimAboveMs) {
        if (!over_since_us_) over_since_us_ = now;
        else if (now - over_since_us_ > kTrimHoldUs) {
            rd_ += size_t(frame_samples_) * channels_;
            ++st_.trims;
            over_since_us_ = 0;
        }
    } else {
        over_since_us_ = 0;
    }
}

oboe::DataCallbackResult AudioOut::onAudioReady(oboe::AudioStream* s, void* data, int32_t frames) {
    auto* out = static_cast<int16_t*>(data);
    const size_t want = size_t(frames) * channels_;
    std::lock_guard lk(mu_);
    if (!primed_ && ring_frames() * 1000 / 48000 >= size_t(kTargetMs)) primed_ = true;
    size_t got = 0;
    if (primed_) {
        got = std::min(want, wr_ - rd_);
        for (size_t i = 0; i < got; ++i) out[i] = ring_[(rd_ + i) % ring_.size()];
        rd_ += got;
        st_.frames_played += uint32_t(got / channels_);
    }
    if (got < want) {
        std::memset(out + got, 0, (want - got) * sizeof(int16_t));
        if (primed_) { ++st_.underruns; primed_ = false; }   // re-prime to the target after an underrun
    }
    st_.buffer_ms = ring_frames() / 48.0f;
    (void)s;
    return oboe::DataCallbackResult::Continue;
}

void AudioOut::onErrorAfterClose(oboe::AudioStream*, oboe::Result r) {
    LOGW("audio stream closed: %s; reopening", oboe::convertToText(r));
    stream_.reset();
    if (dec_) { opus_decoder_destroy(dec_); dec_ = nullptr; }
    open();
}

AudioStats AudioOut::stats() {
    std::lock_guard lk(mu_);
    AudioStats s = st_;
    if (stream_) {
        auto x = stream_->getXRunCount();
        if (x) s.xruns = uint32_t(x.value());
    }
    return s;
}

}  // namespace swag::android
