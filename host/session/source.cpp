#include "source.h"

#include <atomic>
#include <cstring>
#include <mutex>
#include <thread>
#include <vector>

#include "../net/udp_linux.h"
#include "swag/clock.h"
#include "swag/wire.h"

#ifdef SWAG_HAVE_ENCODE
#include "swag/video_pipeline.h"
#endif

namespace swag::host {

uint32_t crc32(const uint8_t* p, size_t n) {
    static uint32_t table[256];
    static std::once_flag once;
    std::call_once(once, [] {
        for (uint32_t i = 0; i < 256; ++i) {
            uint32_t c = i;
            for (int k = 0; k < 8; ++k) c = (c & 1) ? 0xEDB88320u ^ (c >> 1) : c >> 1;
            table[i] = c;
        }
    });
    uint32_t c = 0xFFFFFFFFu;
    for (size_t i = 0; i < n; ++i) c = table[(c ^ p[i]) & 0xFF] ^ (c >> 8);
    return c ^ 0xFFFFFFFFu;
}

bool verify_synthetic(const uint8_t* p, size_t n, uint32_t* fid) {
    if (n < 16 || std::memcmp(p, "SYNT", 4) != 0) return false;
    if (fid) *fid = ld32(p + 4);
    if (ld32(p + 8) != n) return false;
    return crc32(p + 16, n - 16) == ld32(p + 12);
}

namespace {

class SyntheticSource final : public FrameSource {
public:
    explicit SyntheticSource(const SourceConfig& c) : c_(c), kbps_(c.bitrate_kbps) {}
    ~SyntheticSource() override { stop(); }
    bool start(SliceFn fn, std::string*) override {
        fn_ = std::move(fn);
        run_ = true;
        th_ = std::thread([this] { loop(); });
        return true;
    }
    void stop() override {
        run_ = false;
        if (th_.joinable()) th_.join();
    }
    void ack(uint32_t f) override {
        std::lock_guard<std::mutex> lk(mu_);
        if (!have_ack_ || int32_t(f - acked_) > 0) acked_ = f;
        have_ack_ = true;
    }
    void lost(uint32_t, uint32_t) override {}
    void request_keyframe() override { force_idr_ = true; }
    void set_bitrate(uint32_t kbps) override { kbps_ = kbps; }
    void set_marker(bool) override {}
    bool hdr_supported() const override { return true; }  // payload is opaque; signalling only
    std::string describe() const override {
        return std::string(c_.hdr ? "HDR10 " : "") + "synthetic " + std::to_string(c_.fps) + " fps, " + std::to_string(c_.slices) + " slices";
    }

private:
    void loop() {
        uint64_t period = 1000000000ull / std::max<uint32_t>(1, c_.fps);
        uint64_t next = now_ns();
        uint64_t rng = 0x9E3779B97F4A7C15ull;
        std::vector<uint8_t> buf;
        uint32_t fid = 0;
        while (run_) {
            wait_until_ns(next);
            next += period;
            uint64_t t0 = now_us();
            ++fid;
            uint32_t ref = 0;
            {
                std::lock_guard<std::mutex> lk(mu_);
                if (have_ack_ && !force_idr_ && fid - acked_ <= 16) ref = acked_;
            }
            force_idr_ = false;
            rng ^= rng << 13, rng ^= rng >> 7, rng ^= rng << 17;
            double jitter = 0.8 + 0.4 * double(rng % 1000) / 1000.0;
            size_t total = size_t(double(kbps_) * 1000.0 / 8.0 / c_.fps * jitter);
            if (ref == 0) total *= 4;
            int ns = std::max(1, c_.slices);
            total = std::max<size_t>(total, size_t(ns) * 64);
            buf.resize(total);
            for (size_t i = 0; i + 8 <= total; i += 8) {
                rng ^= rng << 13, rng ^= rng >> 7, rng ^= rng << 17;
                std::memcpy(&buf[i], &rng, 8);
            }
            size_t off = 0;
            for (int s = 0; s < ns; ++s) {
                size_t len = total / size_t(ns) + (s == ns - 1 ? total % size_t(ns) : 0);
                uint8_t* p = buf.data() + off;
                std::memcpy(p, "SYNT", 4);
                st32(p + 4, fid);
                st32(p + 8, uint32_t(len));
                st32(p + 12, crc32(p + 16, len - 16));
                SourceSlice sl;
                sl.frame_id = fid;
                sl.index = uint8_t(s);
                sl.count = uint8_t(ns);
                sl.last = s == ns - 1;
                sl.keyframe = ref == 0;
                sl.ref_frame_id = ref;
                sl.data = p;
                sl.size = len;
                sl.detect_us = sl.capture_done_us = sl.encode_start_us = t0;
                sl.encode_done_us = now_us();
                fn_(sl);
                off += len;
            }
        }
    }
    SourceConfig c_;
    SliceFn fn_;
    std::atomic<bool> run_{false}, force_idr_{false};
    std::atomic<uint32_t> kbps_;
    std::thread th_;
    std::mutex mu_;
    bool have_ack_ = false;
    uint32_t acked_ = 0;
};

#ifdef SWAG_HAVE_ENCODE
// VideoConfig HDR fields are added by host-capture-encode (names proposed in BOARD 2026-12-11). Set them only when
// they exist so both trees build in either order.
template <class VC>
bool apply_hdr(VC& vc, const SourceConfig& c) {
    if constexpr (requires { vc.hdr; vc.hdr_target_max_nits; }) {
        vc.hdr = c.hdr;
        vc.hdr_target_max_nits = c.target_max_nits;
        if constexpr (requires { vc.hdr_target_avg_nits; }) vc.hdr_target_avg_nits = c.target_avg_nits;
        if constexpr (requires { vc.hdr_target_min_nits; }) vc.hdr_target_min_nits = c.target_min_nits;
        if constexpr (requires { vc.hdr_target_primaries; })
            for (size_t i = 0; i < 8; ++i) vc.hdr_target_primaries[i] = c.target_primaries[i];
        return true;
    } else {
        (void)vc;
        (void)c;
        return false;
    }
}

class PipelineSource final : public FrameSource {
public:
    bool init(const SourceConfig& c, std::string* err) {
        VideoConfig vc;
        vc.source = c.kind == 0 ? VideoSource::Kms : VideoSource::TestPattern;
        vc.connector = c.connector;
        vc.width = c.width;
        vc.height = c.height;
        vc.fps = c.fps;
        vc.codec = VideoCodec::HEVC;
        vc.ten_bit = c.ten_bit;
        vc.bitrate_kbps = c.bitrate_kbps;
        vc.preset = c.preset;
        vc.slices = c.slices;
        vc.subframe_readback = c.subframe;
        hdr_ok_ = apply_hdr(vc, c);
        p_ = VideoPipeline::create(vc, err);
        return p_ != nullptr;
    }
    ~PipelineSource() override { stop(); }
    bool start(SliceFn fn, std::string* err) override {
        fn_ = std::move(fn);
        return p_->start(
            [this](const EncodedSlice& es) {
                SourceSlice s;
                s.frame_id = uint32_t(es.frame_id);
                s.index = uint8_t(es.slice_index);
                s.count = uint8_t(es.slice_count);
                s.last = es.last_in_frame;
                s.keyframe = es.keyframe;
                s.ref_frame_id = uint32_t(es.ref_frame_id);
                s.data = es.data;
                s.size = es.size;
                s.detect_us = uint64_t(es.times.detect_ns / 1000);
                s.capture_done_us = uint64_t(es.times.csc_done_ns / 1000);
                s.encode_start_us = uint64_t(es.times.encode_start_ns / 1000);
                s.encode_done_us = uint64_t(es.times.encode_done_ns / 1000);
                fn_(s);
            },
            err);
    }
    void stop() override {
        if (p_ && !stopped_) {
            p_->stop();
            stopped_ = true;
        }
    }
    void ack(uint32_t f) override { p_->ack_frame(f); }
    void lost(uint32_t a, uint32_t b) override { p_->lost_frames(a, b); }
    void request_keyframe() override { p_->request_keyframe(); }
    void set_bitrate(uint32_t kbps) override { p_->set_bitrate(kbps); }
    void set_marker(bool on) override { p_->set_marker(on); }
    std::string describe() const override { return p_->stats().describe; }
    double encode_p50_ms() const override { return p_->stats().encode_p50; }
    double encode_p99_ms() const override { return p_->stats().encode_p99; }
    double capture_p50_ms() const override { return p_->stats().detect_to_acquire_p50 + p_->stats().csc_p50; }
    bool hdr_supported() const override { return hdr_ok_; }

private:
    bool hdr_ok_ = false;
    std::unique_ptr<VideoPipeline> p_;
    SliceFn fn_;
    bool stopped_ = false;
};
#endif

}  // namespace

bool source_hdr_capable(int kind) {
    if (kind == 2) return true;
#ifdef SWAG_HAVE_ENCODE
    VideoConfig vc;
    return apply_hdr(vc, SourceConfig{});
#else
    return false;
#endif
}

std::unique_ptr<FrameSource> make_source(const SourceConfig& c, std::string* err) {
    if (c.kind == 2) return std::make_unique<SyntheticSource>(c);
#ifdef SWAG_HAVE_ENCODE
    auto p = std::make_unique<PipelineSource>();
    if (!p->init(c, err)) return nullptr;
    return p;
#else
    if (err) *err = "built without host/encode (VideoPipeline); use --source synthetic";
    return nullptr;
#endif
}

}  // namespace swag::host
