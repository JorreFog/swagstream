// SPDX-License-Identifier: MIT
#include "swag/video_pipeline.h"

#include <pthread.h>
#include <sched.h>
#include <time.h>

#include <algorithm>
#include <cstdlib>
#include <cstring>
#include <atomic>
#include <cmath>
#include <deque>
#include <limits>
#include <mutex>
#include <thread>
#include <vector>

#include "nvenc_encoder.h"
#include "swag/capture/kms_capture.h"
#include "swag/gpu/gpu.h"

namespace swag {

namespace {
using capture::mono_ns;

double pct(std::vector<double> v, double p) {
    if (v.empty()) return 0;
    std::sort(v.begin(), v.end());
    size_t i = std::min(v.size() - 1, size_t(p * double(v.size() - 1) + 0.5));
    return v[i];
}

struct StageSample {
    int64_t t;  // encode done time
    double acq, csc, enc, total, csc_gpu;
};

class PipelineImpl final : public VideoPipeline {
public:
    VideoConfig cfg;
    std::unique_ptr<gpu::GpuContext> gpu;
    std::unique_ptr<gpu::FrameImporter> importer;
    std::unique_ptr<gpu::CscPass> csc;
    std::unique_ptr<encode::NvencEncoder> enc;
    std::unique_ptr<capture::KmsCapture> kms;
    std::unique_ptr<gpu::TestPattern> pattern;

    std::thread th;
    std::atomic<bool> running{false};
    SliceCallback cb;

    // control (guarded by mu)
    mutable std::mutex mu;
    uint64_t newest_acked = 0;
    uint64_t lost_first = 0, lost_last = 0;  // pending loss report (0 = none)
    bool want_idr = false;
    uint32_t want_bitrate = 0;
    uint32_t cur_bitrate = 0;
    DisplayVolume want_display;
    bool display_changed = false;
    DisplayVolume want_live;
    bool live_changed = false;
    uint64_t live_updates = 0;
    ColorMode want_color = ColorMode::Auto;
    bool color_changed = false;
    gpu::CscOptions csc_opt;
    std::atomic<bool> marker{false};

    // stats (guarded by mu)
    std::deque<StageSample> samples;
    uint64_t frames = 0, dropped = 0, keyframes = 0, recoveries = 0, fence_waits = 0, overlay_frames = 0;
    uint64_t refresh_frames = 0;
    std::string desc;

    // encoder-thread state
    uint64_t next_frame_id = 1;
    std::atomic<int64_t> phase_pending{0};  // shift_phase() not yet applied to the pattern clock
    std::atomic<int64_t> phase_applied{0};
    int surface = 0;
    bool need_idr = true;
    uint64_t hdr_check = 0;

    ~PipelineImpl() override { stop(); }

    bool init(std::string* err) {
        gpu = gpu::GpuContext::create(err, true);
        if (!gpu) return false;
        importer = std::make_unique<gpu::FrameImporter>(*gpu, 12);
        csc = gpu::CscPass::create(*gpu, cfg.width, cfg.height,
                                   cfg.ten_bit && cfg.codec != VideoCodec::H264 ? gpu::YuvFormat::P010
                                                                               : gpu::YuvFormat::NV12,
                                   3, err);
        if (!csc) return false;
        if (cfg.source == VideoSource::Kms) {
            capture::KmsCaptureOptions ko;
            ko.connector = cfg.connector;
            kms = capture::KmsCapture::open(ko, err);
            if (!kms) return false;
            hdr_state = kms->hdr();
        } else {
            pattern = gpu::TestPattern::create(*gpu, cfg.width, cfg.height, cfg.ten_bit, 3, err);
            if (!pattern) return false;
            pattern_color();
        }
        display = cfg.display;
        if (!make_encoder(err)) return false;
        make_desc();
        return true;
    }

    capture::HdrInfo hdr_state;

    DisplayVolume display;

    // Test pattern: HDR layout + its metadata when ColorMode::Hdr (PQ, mastered 1000 nits BT.2020), else SDR.
    void pattern_color() {
        bool on = (cfg.color == ColorMode::Hdr || cfg.pattern_hdr) && cfg.ten_bit;
        pattern->set_hdr(on);
        hdr_state = capture::HdrInfo{};
        if (!on) return;
        hdr_state.hdr = true;
        hdr_state.eotf = 2;
        hdr_state.bt2020 = true;
        const uint16_t prim[3][2] = {{35400, 14600}, {8500, 39850}, {6550, 2300}};
        memcpy(hdr_state.primaries, prim, sizeof prim);
        hdr_state.white[0] = 15635;
        hdr_state.white[1] = 16450;
        hdr_state.max_lum = 1000;
        hdr_state.min_lum = 50;  // 0.005 nits
        hdr_state.max_cll = 1000;
        hdr_state.max_fall = 203;
    }

    float content_max(const capture::HdrInfo& h) const {
        if (cfg.content_max_nits > 0) return cfg.content_max_nits;
        // KWin tone-maps to the sink's EDID peak and its HDR_OUTPUT_METADATA max can be lower than what it
        // actually scans out (measured: metadata 400, pixels up to ~800 on a 993-nit EDID), so take the larger.
        float m = std::max(float(h.max_lum), h.edid_max_lum);
        return m > 0 ? m : 10000.0f;
    }
    // Client SDR-white anchor (DISPLAY_LUMINANCE): linear gain from the content's reference white to the client's.
    float hdr_gain() const {
        const float ref_white = kms && cfg.sdr_white_nits > 0 ? cfg.sdr_white_nits : 203.0f;
        return display.sdr_white_nits > 0 ? display.sdr_white_nits / ref_white : 1.0f;
    }
    bool tone_mapping(const capture::HdrInfo& h) const {
        return cfg.tone_map && display.max_nits > 0 && display.max_nits < content_max(h) * hdr_gain();
    }

    encode::ColorInfo color_for(const capture::HdrInfo& h) const {
        encode::ColorInfo c;
        bool want_hdr = cfg.color == ColorMode::Hdr || (cfg.color == ColorMode::Auto && h.hdr);
        if (cfg.color == ColorMode::Sdr) want_hdr = false;
        if (!want_hdr || !cfg.ten_bit) return c;
        c.hdr = true;
        c.transfer = h.eotf == 3 ? 18 : 16;
        if (h.max_lum) {
            c.has_mastering = true;
            memcpy(c.primaries, h.primaries, sizeof c.primaries);
            memcpy(c.white, h.white, sizeof c.white);
            c.max_lum_cd = h.max_lum;
            c.min_lum_1e4 = h.min_lum;
            c.max_cll = h.max_cll;
            c.max_fall = h.max_fall;
        }
        float src = content_max(h);
        if (c.has_mastering && src < 65535.0f && c.max_lum_cd < uint32_t(src)) {
            // KWin's metadata under-reports what it scans out (see content_max): advertise the real bound.
            c.max_lum_cd = uint32_t(src + 0.5f);
            c.max_cll = uint16_t(std::max<float>(c.max_cll, src + 0.5f));
        }
        if (tone_mapping(h)) {  // the stream now holds content mastered for the client display
            const DisplayVolume& d = display;
            uint32_t peak = uint32_t(d.max_nits + 0.5f);
            if (!c.has_mastering) {  // no source metadata: BT.2020 primaries, D65
                const uint16_t prim[3][2] = {{35400, 14600}, {8500, 39850}, {6550, 2300}};
                memcpy(c.primaries, prim, sizeof prim);
                c.white[0] = 15635;
                c.white[1] = 16450;
                c.max_cll = uint16_t(std::min(src, 65535.0f));
                c.max_fall = 0;
            }
            c.has_mastering = true;
            c.max_lum_cd = peak;
            c.min_lum_1e4 = std::max<uint32_t>(c.min_lum_1e4, uint32_t(d.min_nits * 10000.0f + 0.5f));
            c.max_cll = uint16_t(peak);  // the EETF output reaches the display peak
            uint32_t avg = d.max_avg_nits > 0 ? uint32_t(d.max_avg_nits + 0.5f) : peak;
            c.max_fall = uint16_t(std::min<uint32_t>(c.max_fall ? c.max_fall : avg, avg));
        } else if (hdr_gain() != 1.0f && c.has_mastering) {
            // Anchor without tone-mapping: every pixel is scaled by the gain, so are the light levels (a 1000-nit
            // source at gain 0.54 peaks at ~542, not 1000). Mastering display volume stays the source's.
            const float g = hdr_gain();
            const float peak = std::min(src * g, 10000.0f);
            c.max_cll = uint16_t(std::min(c.max_cll ? float(c.max_cll) * g : peak, peak) + 0.5f);
            c.max_fall = uint16_t(std::min(float(c.max_fall) * g, peak) + 0.5f);
        }
        return c;
    }

    bool make_encoder(std::string* err) {
        std::vector<gpu::EncoderSurface> surfs;
        for (int i = 0; i < csc->num_surfaces(); i++) surfs.push_back(csc->surface(i));
        encode::NvencConfig ec;
        ec.codec = cfg.codec;
        ec.width = cfg.width;
        ec.height = cfg.height;
        ec.fps = cfg.fps;
        ec.ten_bit = cfg.ten_bit;
        ec.bitrate_kbps = cur_bitrate ? cur_bitrate : cfg.bitrate_kbps;
        ec.vbv_frames = cfg.vbv_frames;
        ec.preset = cfg.preset;
        ec.split_mode = cfg.split_mode;
        ec.slices = cfg.slices;
        ec.subframe = cfg.subframe_readback;
        ec.spatial_aq = cfg.spatial_aq;
        ec.cuda_stream_priority = getenv("SWAG_NO_CUDA_PRIO") == nullptr;
        ec.use_ltr = cfg.ref_policy == RefPolicy::AckedOnly;
        if (ec.use_ltr) {
            ec.ltr_frames = 4;  // LTR slots in rotation; DPB must hold them plus short-term refs
            ec.dpb_frames = 6;
        }
        ec.color = color_for(hdr_state);
        enc.reset();
        enc = encode::NvencEncoder::create(*gpu, ec, surfs, err);
        if (!enc) return false;
        update_csc(ec.color);
        need_idr = true;
        return true;
    }

    void update_csc(const encode::ColorInfo& c) {
        csc_opt = gpu::CscOptions{};
        if (!c.hdr && hdr_state.hdr && hdr_state.eotf == 2) {  // PQ pixels, SDR stream: convert, don't relabel
            csc_opt.hdr_to_sdr = true;
            csc_opt.sdr_white_nits = cfg.sdr_white_nits > 0 ? cfg.sdr_white_nits : 203.0f;
            csc_opt.sdr_knee = cfg.sdr_knee;
            csc_opt.sdr_pq_relative = cfg.sdr_inverse == 2 || (cfg.sdr_inverse == 0 && kms);
            csc_opt.src_max_nits = content_max(hdr_state);
            return;
        }
        if (c.hdr) {  // BT.2020 non-constant-luminance matrix; PQ passes through (FP16 scRGB -> PQ)
            csc_opt.kr = 0.2627f;
            csc_opt.kb = 0.0593f;
            csc_opt.hdr_pq = c.transfer == 16;
            // Brightness anchor: the content's reference white -> the client's current SDR-white level. Reference =
            // KWin's SDR brightness for KMS capture (where KWin draws SDR white), 203 nits (BT.2408) otherwise.
            csc_opt.hdr_gain = hdr_gain();
            csc_opt.src_max_nits = content_max(hdr_state);
            csc_opt.tone_map = csc_opt.hdr_pq && tone_mapping(hdr_state);
            csc_opt.dst_max_nits = display.max_nits;
            csc_opt.dst_min_nits = display.min_nits;
        }
    }

    // Colour state or client display changed: reconfigure the live encoder (reset + IDR, ~ms); fall back to a
    // new encoder session if the driver refuses.
    bool recolor(std::string* err) {
        encode::ColorInfo c = color_for(hdr_state);
        if (enc->set_color(c, err)) {
            update_csc(c);
            need_idr = true;
        } else {
            fprintf(stderr, "swag video: %s -> re-creating the encoder\n", err->c_str());
            if (!make_encoder(err)) return false;
        }
        std::lock_guard<std::mutex> l(mu);
        make_desc();
        return true;
    }

    void make_desc() {
        desc = "source=" + (kms ? "kms " + kms->describe() : std::string("test-pattern dma-buf")) + " | gpu=" +
               gpu->device_name + " queue=" + (gpu->async_compute ? "async-compute" : "compute") + "/" +
               gpu->queue_priority + " | enc=" + enc->describe() + " | " + enc->caps().describe();
        if (csc_opt.hdr_to_sdr) {
            char b[160];
            snprintf(b, sizeof b, " | hdr->sdr: %s, SDR white %.0f nits, knee %.2f, content max %.0f",
                     csc_opt.sdr_pq_relative ? "PQ-relative (KWin inverse)" : "PQ BT.2020 -> BT.709 g2.2",
                     csc_opt.sdr_white_nits, csc_opt.sdr_knee, csc_opt.src_max_nits);
            desc += b;
        }
        if (csc_opt.hdr_pq) {
            char b[160];
            snprintf(b, sizeof b, " | hdr: content max %.0f nits, display %.0f/%.0f/%.4f nits, sdr white %.0f (gain %.2f), tone-map %s",
                     csc_opt.src_max_nits, display.max_nits, display.max_avg_nits, display.min_nits,
                     display.sdr_white_nits, csc_opt.hdr_gain, csc_opt.tone_map ? "BT.2390" : "off");
            desc += b;
        }
    }


    bool start(SliceCallback c, std::string* err) override {
        if (running) {
            *err = "already running";
            return false;
        }
        cb = std::move(c);
        running = true;
        th = std::thread([this] { run(); });
        return true;
    }

    void stop() override {
        running = false;
        if (th.joinable()) th.join();
    }

    void ack_frame(uint64_t id) override {
        std::lock_guard<std::mutex> l(mu);
        newest_acked = std::max(newest_acked, id);
    }
    void lost_frames(uint64_t first, uint64_t last) override {
        std::lock_guard<std::mutex> l(mu);
        if (!lost_first || first < lost_first) lost_first = first;
        lost_last = std::max(lost_last, last);
    }
    void request_keyframe() override {
        std::lock_guard<std::mutex> l(mu);
        want_idr = true;
    }
    void set_bitrate(uint32_t kbps) override {
        std::lock_guard<std::mutex> l(mu);
        want_bitrate = kbps;
    }
    void set_marker(bool on) override { marker = on; }
    bool shift_phase(int64_t ns) override {
        if (!pattern) return false;
        phase_pending.fetch_add(ns);
        return true;
    }
    void set_color(ColorMode m) override {
        std::lock_guard<std::mutex> l(mu);
        want_color = m;
        color_changed = true;
    }
    void set_display(const DisplayVolume& d) override {
        std::lock_guard<std::mutex> l(mu);
        want_display = d;
        display_changed = true;
    }
    void set_display_live(const DisplayVolume& d) override {
        std::lock_guard<std::mutex> l(mu);
        want_live = d;
        live_changed = true;
    }

    VideoStats stats() const override {
        std::lock_guard<std::mutex> l(mu);
        VideoStats s;
        s.frames_encoded = frames;
        s.frames_dropped = dropped;
        s.keyframes = keyframes;
        s.recoveries = recoveries;
        s.implicit_fence_waits = fence_waits;
        s.overlay_frames = overlay_frames;
        s.refresh_frames = refresh_frames;
        s.phase_shift_ns = phase_applied.load();
        s.import_misses = importer ? importer->misses : 0;
        s.import_hits = importer ? importer->hits : 0;
        s.describe = desc;
        std::vector<double> a, c, e, t, g;
        for (auto& x : samples) {
            g.push_back(x.csc_gpu);
            a.push_back(x.acq);
            c.push_back(x.csc);
            e.push_back(x.enc);
            t.push_back(x.total);
        }
        if (samples.size() > 1)
            s.fps = double(samples.size() - 1) * 1e9 / double(samples.back().t - samples.front().t);
        s.detect_to_acquire_p50 = pct(a, 0.5);
        s.detect_to_acquire_p99 = pct(a, 0.99);
        s.csc_p50 = pct(c, 0.5);
        s.csc_p99 = pct(c, 0.99);
        s.csc_gpu_p50 = pct(g, 0.5);
        s.csc_gpu_p99 = pct(g, 0.99);
        s.encode_p50 = pct(e, 0.5);
        s.encode_p99 = pct(e, 0.99);
        s.total_p50 = pct(t, 0.5);
        s.total_p99 = pct(t, 0.99);
        return s;
    }

    // Returns false on a fatal error.
    bool encode_frame(capture::FrameDesc& f, int64_t detect_ns) {
        std::string err;
        {
            std::unique_lock<std::mutex> l(mu);
            if (display_changed || color_changed) {
                bool same = !((display_changed && !(want_display == display)) ||
                              (color_changed && want_color != cfg.color));
                if (display_changed) display = want_display;
                if (color_changed) cfg.color = want_color;
                display_changed = color_changed = false;
                l.unlock();
                if (!same && pattern) pattern_color();
                if (!same && kms) hdr_state = kms->hdr();
                if (!same && !recolor(&err)) {
                    fprintf(stderr, "swag video: colour change: %s\n", err.c_str());
                    return false;
                }
            }
        }
        {
            std::unique_lock<std::mutex> l(mu);
            if (live_changed) {  // tone-map target only: CSC parameters, no encoder reset / IDR
                live_changed = false;
                display = want_live;
                live_updates++;
                l.unlock();
                update_csc(enc->config().color);
                std::lock_guard<std::mutex> l2(mu);
                make_desc();
            }
        }
        gpu::ImportedImage* im = importer->get(f, &err);
        if (!im) {
            fprintf(stderr, "swag video: import: %s\n", err.c_str());
            std::lock_guard<std::mutex> l(mu);
            dropped++;
            return true;
        }
        // Cursor/overlay planes (std::list LRU: pointers stay valid; the primary is most-recent so it is never
        // the one evicted while importing these).
        gpu::CscOverlay ovl[2];
        int n_ovl = 0;
        for (auto& o : f.overlays) {
            if (n_ovl == 2 || !o.buf) break;
            gpu::ImportedImage* oi = importer->get(*o.buf, &err);
            if (!oi) {
                fprintf(stderr, "swag video: overlay import: %s\n", err.c_str());
                continue;
            }
            ovl[n_ovl++] = {oi, o.dst_x, o.dst_y, o.dst_w, o.dst_h, o.src_x, o.src_y, o.src_w, o.src_h};
        }
        if (n_ovl) {
            std::lock_guard<std::mutex> l(mu);
            overlay_frames++;
        }
        gpu::CscTiming ct;
        if (!csc->convert(*im, ovl, n_ovl, surface, csc_opt, &ct, &err)) {
            fprintf(stderr, "swag video: csc: %s\n", err.c_str());
            return false;
        }
        int64_t csc_done = mono_ns();

        // Apply control requests.
        encode::EncodeRequest rq;
        rq.surface = surface;
        rq.frame_id = next_frame_id;
        uint64_t ref = next_frame_id - 1;
        {
            std::lock_guard<std::mutex> l(mu);
            if (want_bitrate) {
                if (!enc->set_bitrate(want_bitrate, &err)) fprintf(stderr, "swag video: %s\n", err.c_str());
                else cur_bitrate = want_bitrate;
                want_bitrate = 0;
            }
            if (want_idr) {
                need_idr = true;
                want_idr = false;
            }
            const int window = enc->config().dpb_frames;
            if (lost_first && !need_idr) {
                // Newest frame the client can have: acked and older than the first lost one.
                // Optimistic: everything before the loss is assumed received. AckedOnly: newest acked before it.
                uint64_t good = cfg.ref_policy == RefPolicy::AckedOnly ? std::min(newest_acked, lost_first - 1)
                                                                        : lost_first - 1;
                if (good == 0 || int64_t(next_frame_id - 1 - good) >= window) {
                    need_idr = true;  // reference left the DPB window
                } else {
                    // Invalidate everything from the first lost frame on: removes them from the reference
                    // set (and the HEVC RPS, so decoders don't see refs they never got).
                    for (uint64_t id = lost_first; id < next_frame_id; id++) enc->invalidate(id, &err);
                    ref = good;
                    recoveries++;
                }
                lost_first = lost_last = 0;
                if (cfg.ref_policy == RefPolicy::AckedOnly) newest_acked = std::min(newest_acked, good);
            }
            if (cfg.ref_policy == RefPolicy::AckedOnly && !need_idr) {
                // Predict only from the newest acked frame, if it is still in an LTR slot.
                const int nltr = enc->config().ltr_frames;
                uint64_t a = newest_acked;
                if (a == 0 || int64_t(next_frame_id - a) > nltr) {  // slot of a not yet overwritten
                    need_idr = true;
                } else {
                    rq.ltr_use_bitmap = 1u << (a % uint64_t(nltr));
                    ref = a;
                }
            }
            if (cfg.ref_policy == RefPolicy::AckedOnly)
                rq.ltr_mark_slot = int(next_frame_id % uint64_t(std::max(1, enc->config().ltr_frames)));
        }
        rq.force_idr = need_idr;
        if (need_idr) rq.ltr_use_bitmap = 0;

        FrameTimes times;
        times.detect_ns = detect_ns;
        times.acquire_ns = f.acquire_ns ? f.acquire_ns : detect_ns;
        times.csc_done_ns = csc_done;
        times.encode_start_ns = mono_ns();
        const uint64_t fid = next_frame_id;
        uint32_t slice_counter = 0;
        encode::SubframeSink sink;
        if (cfg.subframe_readback) {
            sink = [&](const uint8_t* d, size_t n, uint32_t s0, uint32_t s1, bool done) {
                EncodedSlice es;
                es.frame_id = fid;
                es.slice_index = slice_counter++;
                es.slice_count = done ? slice_counter : 0;
                es.last_in_frame = done;
                es.keyframe = rq.force_idr;
                es.ref_frame_id = rq.force_idr ? 0 : ref;
                es.data = d;
                es.size = n;
                es.times = times;
                es.times.encode_done_ns = mono_ns();
                es.source_frame_number = f.frame_number;
                es.hdr = enc->config().color.hdr;
                es.transfer = enc->config().color.transfer;
                (void)s0;
                (void)s1;
                if (cb) cb(es);
            };
        }
        encode::EncodeResult er;
        if (!enc->encode(rq, er, sink, &err)) {
            fprintf(stderr, "swag video: encode: %s\n", err.c_str());
            return false;
        }
        times.encode_done_ns = mono_ns();
        if (!cfg.subframe_readback && cb) {
            // One callback per slice (offsets reported) or per frame.
            size_t ns = er.slice_offsets.size();
            if (ns <= 1) {
                EncodedSlice es;
                es.frame_id = fid;
                es.slice_count = 1;
                es.last_in_frame = true;
                es.keyframe = er.keyframe;
                es.ref_frame_id = er.keyframe ? 0 : ref;
                es.data = er.bitstream.data();
                es.size = er.bitstream.size();
                es.times = times;
                es.source_frame_number = f.frame_number;
                es.hdr = enc->config().color.hdr;
                es.transfer = enc->config().color.transfer;
                cb(es);
            } else {
                for (size_t i = 0; i < ns; i++) {
                    size_t b = er.slice_offsets[i];
                    size_t e = i + 1 < ns ? er.slice_offsets[i + 1] : er.bitstream.size();
                    if (i == 0) b = 0;  // include parameter sets / AUD before slice 0
                    EncodedSlice es;
                    es.frame_id = fid;
                    es.slice_index = uint32_t(i);
                    es.slice_count = uint32_t(ns);
                    es.last_in_frame = i + 1 == ns;
                    es.keyframe = er.keyframe;
                    es.ref_frame_id = er.keyframe ? 0 : ref;
                    es.data = er.bitstream.data() + b;
                    es.size = e - b;
                    es.times = times;
                    es.source_frame_number = f.frame_number;
                    es.hdr = enc->config().color.hdr;
                    es.transfer = enc->config().color.transfer;
                    cb(es);
                }
            }
        }
        {
            std::lock_guard<std::mutex> l(mu);
            frames++;
            if (er.keyframe) keyframes++;
            if (ct.fence_pending) fence_waits++;
            samples.push_back({times.encode_done_ns, (times.acquire_ns - detect_ns) / 1e6,
                               (csc_done - times.acquire_ns) / 1e6,
                               (times.encode_done_ns - times.encode_start_ns) / 1e6,
                               (times.encode_done_ns - detect_ns) / 1e6, ct.gpu_ms});
            while (samples.size() > 1 && samples.back().t - samples.front().t > 2000000000ll) samples.pop_front();
        }
        need_idr = false;
        next_frame_id++;
        surface = (surface + 1) % csc->num_surfaces();
        return true;
    }

    void run() {
        pthread_setname_np(pthread_self(), "swag-video");
        sched_param sp{};
        sp.sched_priority = 10;
        pthread_setschedparam(pthread_self(), SCHED_FIFO, &sp);  // best effort (needs rtkit/CAP_SYS_NICE)
        const int64_t period = int64_t(1e9 / cfg.fps);
        if (pattern) {
            uint64_t n = 0;
            int64_t next = mono_ns();
            while (running) {
                timespec ts{time_t(next / 1000000000ll), long(next % 1000000000ll)};
                clock_nanosleep(CLOCK_MONOTONIC, TIMER_ABSTIME, &ts, nullptr);
                int64_t t0 = mono_ns();
                capture::FrameDesc f;
                std::string err;
                if (!pattern->render(n, marker.load(), cfg.pattern_noise, f, &err)) {
                    fprintf(stderr, "swag video: pattern: %s\n", err.c_str());
                    break;
                }
                if (cfg.pattern_cursor) {  // synthetic cursor plane; path contract: tools/cursor_check.py
                    auto cb = std::make_shared<capture::FrameDesc>();
                    if (pattern->cursor(*cb, &err)) {
                        capture::OverlayDesc o;
                        o.buf = std::move(cb);
                        o.plane_type = 2;
                        o.dst_x = float(200 + (n * 7) % 1400);
                        o.dst_y = float(300 + (n * 3) % 600);
                        o.dst_w = o.dst_h = 64;
                        o.src_w = o.src_h = 64;
                        f.overlays.push_back(std::move(o));
                    }
                }
                // The pattern render stands in for the game+compositor; the capture clock starts after it.
                int64_t t_ready = mono_ns();
                f.acquire_ns = t_ready;
                (void)t0;
                if (!encode_frame(f, t_ready)) break;
                n++;
                next += period;
                if (int64_t want = phase_pending.load()) {  // at most half a period per frame: no burst, no gap
                    int64_t step = std::clamp(want, -period / 2, period / 2);
                    phase_pending.fetch_sub(step);
                    phase_applied.fetch_add(step);
                    next += step;
                }
                if (next < mono_ns() - period) next = mono_ns();
            }
            running = false;
            return;
        }
        // KMS: poll the plane's fb id; a change = a new composited frame. Credit limiter caps at cfg.fps.
        int64_t last_fb = kms->poll_fb_id();
        double credit = 1.0;
        int64_t last_t = mono_ns();
        const bool limit = kms->mode().refresh_hz > double(cfg.fps) * 1.05;
        const int64_t refresh_period =
            cfg.idle_refresh_fps > 0 ? int64_t(1e9 / cfg.idle_refresh_fps) : std::numeric_limits<int64_t>::max();
        const int64_t idle_after = int64_t(cfg.idle_after_ms) * 1000000;
        int64_t last_encode = 0;
        // Re-encode the current scan-out (unchanged fb): start of stream, idle refresh, loss repair.
        auto refresh = [&](const char* why) -> bool {
            capture::FrameDesc f;
            std::string err;
            if (!kms->acquire(f, &err)) {
                fprintf(stderr, "swag video: refresh acquire (%s): %s\n", why, err.c_str());
                return true;
            }
            last_fb = f.fb_id;
            {
                std::lock_guard<std::mutex> l(mu);
                refresh_frames++;
            }
            int64_t now = mono_ns();
            last_encode = now;
            return encode_frame(f, now);
        };
        if (!refresh("start")) {  // the client gets the current picture at once, even on a still screen
            running = false;
            return;
        }
        while (running) {
            int64_t detect = 0;
            // Wake at least every 50 ms when idle, so loss repair and the refresh timer are served.
            const int64_t wake = idle_after > 0 ? std::min<int64_t>(idle_after, 50000000ll) : 50000000ll;
            int64_t fb = kms->wait_fb_change(last_fb, cfg.poll_hz, wake, &detect);
            if (fb < 0) {
                fprintf(stderr, "swag video: kms poll error %lld\n", (long long)fb);
                break;
            }
            if (fb == 0) {  // idle: nothing changed on screen
                bool repair;
                {
                    std::lock_guard<std::mutex> l(mu);
                    repair = lost_first != 0 || want_idr;
                }
                int64_t now = mono_ns();
                bool due = cfg.idle_refresh_fps > 0 && now - last_encode >= idle_after &&
                           now - last_encode >= refresh_period;
                if ((repair || due) && !refresh(repair ? "repair" : "idle")) break;
                continue;
            }
            last_fb = fb;
            // Credit limiter: steady state passes at most cfg.fps, but keeps up to half a frame of phase
            // so jittery commits (e.g. a late frame followed by an early one) are not dropped.
            credit = std::min(1.5, credit + double(detect - last_t) / double(period));
            last_t = detect;
            // Only rate-limit when the plug refreshes faster than the stream (e.g. 240 Hz plug, 120 fps
            // stream); at equal rates commit jitter must not cost frames.
            if (limit && credit < 0.5) {
                std::lock_guard<std::mutex> l(mu);
                dropped++;
                continue;
            }
            credit -= 1.0;
            if (++hdr_check % 60 == 0 && cfg.color != ColorMode::Hdr) {  // Sdr too: HDR->SDR conversion on/off
                capture::HdrInfo h = kms->hdr();
                if (!(h == hdr_state)) {  // compositor switched SDR<->HDR or changed metadata: new encoder + IDR
                    hdr_state = h;
                    std::string e2;
                    if (!recolor(&e2)) {
                        fprintf(stderr, "swag video: colour change: %s\n", e2.c_str());
                        break;
                    }
                }
            }
            capture::FrameDesc f;
            std::string err;
            if (!kms->acquire(f, &err)) {
                fprintf(stderr, "swag video: acquire: %s\n", err.c_str());
                continue;
            }
            last_fb = f.fb_id;
            last_encode = mono_ns();
            if (!encode_frame(f, detect)) break;
        }
        running = false;
    }
};
}  // namespace

std::unique_ptr<VideoPipeline> VideoPipeline::create(const VideoConfig& cfg, std::string* err) {
    auto p = std::make_unique<PipelineImpl>();
    p->cfg = cfg;
    if (!p->init(err)) return nullptr;
    return p;
}

}  // namespace swag
