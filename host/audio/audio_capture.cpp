#include "audio_capture.h"

#include <opus/opus.h>
#include <pipewire/pipewire.h>
#include <spa/param/audio/format-utils.h>
#include <spa/utils/result.h>

#include <atomic>
#include <cstring>
#include <mutex>

#include "swag/clock.h"

namespace swag::host {

namespace {

class PwCapture final : public AudioCapture {
public:
    ~PwCapture() override { stop(); }
    bool init(const AudioConfig& c, FrameFn fn, std::string* err) {
        cfg_ = c;
        fn_ = std::move(fn);
        int oerr = 0;
        enc_ = opus_encoder_create(c.sample_rate, c.channels, OPUS_APPLICATION_RESTRICTED_LOWDELAY, &oerr);
        if (!enc_) {
            if (err) *err = std::string("opus_encoder_create: ") + opus_strerror(oerr);
            return false;
        }
        opus_encoder_ctl(enc_, OPUS_SET_BITRATE(c.bitrate));
        opus_encoder_ctl(enc_, OPUS_SET_VBR(0));
        opus_encoder_ctl(enc_, OPUS_SET_COMPLEXITY(6));
        opus_encoder_ctl(enc_, OPUS_SET_SIGNAL(OPUS_SIGNAL_MUSIC));
        pcm_.reserve(size_t(c.frame_samples * c.channels) * 4);

        static std::once_flag once;
        std::call_once(once, [] { pw_init(nullptr, nullptr); });
        loop_ = pw_thread_loop_new("swag-audio", nullptr);
        if (!loop_) {
            if (err) *err = "pw_thread_loop_new failed";
            return false;
        }
        char latency[32];
        std::snprintf(latency, sizeof latency, "%d/%d", c.frame_samples, c.sample_rate);
        pw_properties* props = pw_properties_new(PW_KEY_MEDIA_TYPE, "Audio", PW_KEY_MEDIA_CATEGORY, "Capture",
                                                 PW_KEY_MEDIA_ROLE, "Game", PW_KEY_NODE_LATENCY, latency,
                                                 PW_KEY_STREAM_CAPTURE_SINK, "true", PW_KEY_NODE_NAME,
                                                 "swagstream-capture", PW_KEY_APP_NAME, "swagstream", nullptr);
        if (!c.target.empty()) pw_properties_set(props, PW_KEY_TARGET_OBJECT, c.target.c_str());
        static const pw_stream_events ev = [] {
            pw_stream_events e{};
            e.version = PW_VERSION_STREAM_EVENTS;
            e.process = [](void* d) { static_cast<PwCapture*>(d)->on_process(); };
            return e;
        }();
        stream_ = pw_stream_new_simple(pw_thread_loop_get_loop(loop_), "swagstream audio", props, &ev, this);
        if (!stream_) {
            if (err) *err = "pw_stream_new_simple failed (is PipeWire running?)";
            return false;
        }
        uint8_t buf[1024];
        spa_pod_builder b = SPA_POD_BUILDER_INIT(buf, sizeof buf);
        spa_audio_info_raw info{};
        info.format = SPA_AUDIO_FORMAT_F32;
        info.rate = uint32_t(c.sample_rate);
        info.channels = uint32_t(c.channels);
        info.position[0] = SPA_AUDIO_CHANNEL_FL;
        info.position[1] = SPA_AUDIO_CHANNEL_FR;
        const spa_pod* params[1] = {spa_format_audio_raw_build(&b, SPA_PARAM_EnumFormat, &info)};
        int r = pw_stream_connect(stream_, PW_DIRECTION_INPUT, PW_ID_ANY,
                                  pw_stream_flags(PW_STREAM_FLAG_AUTOCONNECT | PW_STREAM_FLAG_MAP_BUFFERS |
                                                  PW_STREAM_FLAG_RT_PROCESS),
                                  params, 1);
        if (r < 0) {
            if (err) *err = std::string("pw_stream_connect: ") + spa_strerror(r);
            return false;
        }
        if (pw_thread_loop_start(loop_) < 0) {
            if (err) *err = "pw_thread_loop_start failed";
            return false;
        }
        return true;
    }

    void stop() override {
        if (loop_) {
            pw_thread_loop_stop(loop_);
            if (stream_) pw_stream_destroy(stream_);
            stream_ = nullptr;
            pw_thread_loop_destroy(loop_);
            loop_ = nullptr;
        }
        if (enc_) {
            opus_encoder_destroy(enc_);
            enc_ = nullptr;
        }
    }
    uint64_t frames() const override { return frames_; }
    uint64_t overruns() const override { return overruns_; }
    double quantum_ms() const override { return quantum_ms_; }

private:
    void on_process() {
        pw_buffer* b = pw_stream_dequeue_buffer(stream_);
        if (!b) return;
        spa_buffer* sb = b->buffer;
        uint64_t now = now_us();
        if (sb->datas[0].data && sb->datas[0].chunk) {
            const float* s = reinterpret_cast<const float*>(static_cast<uint8_t*>(sb->datas[0].data) +
                                                            sb->datas[0].chunk->offset);
            size_t n = sb->datas[0].chunk->size / sizeof(float);
            size_t frames_in = n / size_t(cfg_.channels);
            quantum_ms_ = double(frames_in) * 1000.0 / cfg_.sample_rate;
            // Timestamp of the first buffered sample: now minus what is buffered (approximation).
            uint64_t buffered_before = pcm_.size() / size_t(cfg_.channels);
            uint64_t t_first = now - uint64_t((double(buffered_before + frames_in) * 1e6) / cfg_.sample_rate);
            if (pcm_.empty()) pcm_t0_ = t_first;
            pcm_.insert(pcm_.end(), s, s + n);
            const size_t fs = size_t(cfg_.frame_samples * cfg_.channels);
            if (pcm_.size() > fs * 20) {  // > 100 ms backlog: drop oldest (consumer stalled)
                ++overruns_;
                pcm_.erase(pcm_.begin(), pcm_.end() - long(fs));
            }
            size_t off = 0;
            while (pcm_.size() - off >= fs) {
                uint8_t out[1500];
                int len = opus_encode_float(enc_, pcm_.data() + off, cfg_.frame_samples, out, sizeof out);
                if (len > 0) {
                    ++frames_;
                    fn_(out, size_t(len), pcm_t0_);
                }
                off += fs;
                pcm_t0_ += uint64_t(cfg_.frame_samples) * 1000000ull / uint64_t(cfg_.sample_rate);
            }
            pcm_.erase(pcm_.begin(), pcm_.begin() + long(off));
        }
        pw_stream_queue_buffer(stream_, b);
    }

    AudioConfig cfg_;
    FrameFn fn_;
    OpusEncoder* enc_ = nullptr;
    pw_thread_loop* loop_ = nullptr;
    pw_stream* stream_ = nullptr;
    std::vector<float> pcm_;
    uint64_t pcm_t0_ = 0;
    std::atomic<uint64_t> frames_{0}, overruns_{0};
    std::atomic<double> quantum_ms_{0};
};

}  // namespace

std::unique_ptr<AudioCapture> AudioCapture::create(const AudioConfig& c, FrameFn fn, std::string* err) {
    auto p = std::make_unique<PwCapture>();
    if (!p->init(c, std::move(fn), err)) return nullptr;
    return p;
}

}  // namespace swag::host
