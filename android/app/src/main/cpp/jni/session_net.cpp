#include <algorithm>
// Protocol session = common/'s swag::ClientSession (one implementation with swag-recv) + the Android video core
// (swag_video.h) + Oboe audio. Owner: android-app.
#include "session.h"

#ifndef SWAG_HAVE_COMMON
namespace swag::android {
std::unique_ptr<Session> make_protocol_session(const ConnectParams&, std::string* err) {
    if (err) *err = "this build has no protocol core (common/ not present yet)";
    return nullptr;
}
}  // namespace swag::android
#else

#include <android/log.h>
#include <sys/resource.h>

#include <cerrno>
#include <cmath>
#include <condition_variable>
#include <cstdio>
#include <cstring>

#include "swag/client_session.h"

#ifdef SWAG_HAVE_OPUS
#include "audio_out.h"
#endif
#ifdef SWAG_HAVE_VIDEO
#include "swag_video.h"
#endif

#define LOG_TAG "swagnet"
#define LOGI(...) __android_log_print(ANDROID_LOG_INFO, LOG_TAG, __VA_ARGS__)
#define LOGW(...) __android_log_print(ANDROID_LOG_WARN, LOG_TAG, __VA_ARGS__)

namespace swag::android {

void jni_rumble(int pad, int low, int high, int duration_ms);   // swag_jni.cpp

namespace {

int64_t now_us() { return mono_ns() / 1000; }

class NetSession final : public Session {
public:
    ~NetSession() override { teardown(); }

    bool connect_(const ConnectParams& p, std::string* err) {
        p_ = p;
        if (p.pair_key.size() != 32) { *err = "not paired with this host"; return false; }
        ClientSession::Options o;
        if (!SockAddr::parse(p.address, uint16_t(p.port), o.host)) { *err = "bad address " + p.address; return false; }
        std::copy(p.client_id, p.client_id + 16, o.me.client_id.begin());
        o.me.name = "android";
        std::copy(p.host_id, p.host_id + 16, o.paired.host_id.begin());
        std::copy(p.pair_key.begin(), p.pair_key.end(), o.paired.pair_key.begin());
        ClientCaps& c = o.caps;
        c.display_w = uint16_t(p.display_w); c.display_h = uint16_t(p.display_h);
        c.refresh_mhz = uint32_t(p.refresh_mhz);
        c.codec_mask = codecbit::kHevcMain | codecbit::kHevcMain10 | codecbit::kAv1Main | codecbit::kAv1Main10;
        c.max_decoders = 1;
        c.hdr = uint8_t(p.hdr & 0x3);   // bit0 HDR10 PQ, bit1 HLG (PROTOCOL caps)
        c.max_bitrate_kbps = uint32_t(p.bitrate_kbps);
        c.panel_max_nits = uint16_t(p.panel_max_nits);
        c.panel_min_millinits = uint16_t(p.panel_min_millinits);
        c.audio_channels = uint8_t(p.audio_channels ? p.audio_channels : 2);
        c.hdr_pref = HdrPref(std::clamp(p.hdr_pref, 0, 2));
        c.panel_max_avg_nits = uint16_t(p.panel_avg_nits);
        for (int i = 0; i < 8; ++i) c.panel_primaries[size_t(i)] = uint16_t(p.panel_primaries[i]);
        c.features = feat::kNack | feat::kFrameAckRef | feat::kTouch | feat::kAudioRedundancy | feat::kPhaseAlign;
        c.want_w = uint16_t(p.want_w); c.want_h = uint16_t(p.want_h); c.want_fps_mhz = uint32_t(p.want_fps_mhz);

        ClientSession::Callbacks cb;
        cb.on_config = [this](const StreamConfig& sc) { on_config(sc); };
        cb.on_frame = [this](const CompletedFrame& f) { on_frame(f); };
        cb.on_audio = [this](const AudioPacket& a, uint64_t) { on_audio(a); };
        cb.on_frame_timing = [this](const FrameTiming& ft) {
            std::lock_guard lk(h_mu_);
            if (host_timing_.size() < 200'000) host_timing_.push_back(ft);
        };
        cb.on_state = [this](ClientSession::State s, const std::string& msg) { on_cs_state(s, msg); };
        cb.client_stats = [this] { return client_stats(); };
        cb.on_hdr_metadata = [this](const HdrMetadataMsg& m) { on_hdr_metadata(m); };
        cb.on_rumble = [](const Rumble& r) { jni_rumble(r.pad_index, r.low, r.high, r.duration_ms); };
        caps_ = o.caps;
        cs_ = std::make_unique<ClientSession>(std::move(o), std::move(cb));
        run_thr_ = std::thread([this] {
            errno = 0;
            const int pr = setpriority(PRIO_PROCESS, 0, -16);
            LOGI("session thread nice -16: %s", pr == 0 ? "ok" : strerror(errno));
            const auto end = cs_->run();
            LOGI("ClientSession::run ended in state %d", int(end));
            state_ = SessionState::Ended;
            std::lock_guard lk(cmu_);
            done_ = true;
            ccv_.notify_all();
        });
        // wait for STREAM_CONFIG (or failure), at most 8 s (handshake retries for 5 s)
        std::unique_lock lk(cmu_);
        ccv_.wait_for(lk, std::chrono::seconds(8), [this] { return have_config_ || done_; });
        if (!have_config_) {
            *err = fail_msg_.empty() ? "no answer from the host (is swagstreamd running, UDP 9900 reachable?)" : fail_msg_;
            lk.unlock();
            teardown();
            return false;
        }
        return true;
    }

    void set_surface(ANativeWindow* win) override {
        Session::set_surface(win);
        std::lock_guard lk(video_mu_);
        recreate_video_locked();
    }

    bool start() override {
        started_ = true;
#ifdef SWAG_HAVE_OPUS
        if (p_.audio_channels > 0 && cfg_.audio_codec == 1) {
            auto a = std::make_unique<AudioOut>(cfg_.audio_channels ? cfg_.audio_channels : 2,
                                                cfg_.audio_frame_samples ? cfg_.audio_frame_samples : 240);
            if (a->open()) { std::lock_guard lk(audio_mu_); audio_ = std::move(a); }
            else LOGW("audio open failed");
        }
#endif
        return true;
    }

    void stop() override {
        teardown();
        state_ = SessionState::Ended;
    }

    bool harness_start(int period_ms, int count) override {
        harness_on_ = true;
        {
            std::lock_guard lk(video_mu_);
            arm_marker_locked();
        }
        return Session::harness_start(period_ms, count);
    }

    bool hdr_active() const override { return hdr_active_.load(); }

    // HDR blocker 1 (HDR.md 'OWNER EYE TEST'): the display volume the user actually sees changes with the brightness
    // slider. Re-send CLIENT_CAPS with the new values; the host re-tone-maps (set_display) without a restart.
    void set_display_volume(int max_nits, int avg_nits, int min_millinits) override {
        if (!cs_) return;
        ClientCaps c;
        {
            std::lock_guard lk(caps_mu_);
            if (caps_.panel_max_nits == max_nits && caps_.panel_max_avg_nits == avg_nits &&
                caps_.panel_min_millinits == min_millinits) return;
            caps_.panel_max_nits = uint16_t(std::clamp(max_nits, 0, 65535));
            caps_.panel_max_avg_nits = uint16_t(std::clamp(avg_nits, 0, 65535));
            caps_.panel_min_millinits = uint16_t(std::clamp(min_millinits, 0, 65535));
            c = caps_;
        }
        LOGI("CLIENT_CAPS update: display volume %d/%d/%.3f nits", max_nits, avg_nits, min_millinits / 1000.0);
        cs_->update_caps(c);
    }

    void set_display_luminance(int sdr_white_nits, int peak_nits, float slider) override {
        if (!cs_) return;
        DisplayLuminance d;
        d.sdr_white_nits = uint16_t(std::clamp(sdr_white_nits, 0, 65535));
        d.peak_nits = uint16_t(std::clamp(peak_nits, 0, 65535));
        {
            std::lock_guard lk(caps_mu_);
            d.min_millinits = caps_.panel_min_millinits;
        }
        d.brightness_1e4 = uint16_t(std::clamp(int(slider * 10000.f + 0.5f), 0, 10000));
        LOGI("DISPLAY_LUMINANCE: SDR white %d, peak %d PQ nits (slider %.3f)", sdr_white_nits, peak_nits, slider);
        cs_->send_display_luminance(d);
    }

    // HDR.md test 6: REQUEST_CONFIG with only the colour fields set (0 = no preference everywhere else)
    void request_hdr(bool on) override {
        if (!cs_) return;
        StreamConfig w;
        w.config_id = 0; w.codec = Codec::None; w.bit_depth = on ? 10 : 0; w.chroma = 0;
        w.width = 0; w.height = 0; w.fps_mhz = 0; w.bitrate_kbps = 0;
        w.stripe_mode = StripeMode::WholeFrame; w.stripe_count = 0;
        w.colour_primaries = on ? 9 : 1; w.transfer = on ? 16 : 1; w.matrix = on ? 9 : 1; w.full_range = 0;
        w.audio_codec = 0; w.audio_channels = 0; w.audio_frame_samples = 0; w.features = 0;
        LOGI("REQUEST_CONFIG hdr=%d", on);
        cs_->request_config(w);
    }

    // ---- input -> common/ ClientSession (which repeats + keeps alive) ----
    void gamepad(uint8_t index, uint8_t pad_type, uint32_t buttons, int16_t lx, int16_t ly, int16_t rx, int16_t ry,
                 uint16_t lt, uint16_t rt, int64_t) override {
        GamepadState g;
        g.type = PadType(pad_type);
        g.buttons = buttons;
        g.lx = lx; g.ly = ly; g.rx = rx; g.ry = ry; g.lt = lt; g.rt = rt;
        if (cs_) cs_->send_gamepad(index, g);
        ++input_events_;
    }
    void mouse(int32_t dx, int32_t dy, uint32_t buttons, int32_t wv, int32_t wh, bool abs_valid, uint16_t ax,
               uint16_t ay, int64_t) override {
        std::lock_guard lk(in_mu_);
        mouse_.acc_dx += dx; mouse_.acc_dy += dy; mouse_.acc_wheel_v += wv; mouse_.acc_wheel_h += wh;
        mouse_.buttons = buttons; mouse_.abs_valid = abs_valid; mouse_.abs_x = ax; mouse_.abs_y = ay;
        if (cs_) cs_->send_mouse(mouse_);
        ++input_events_;
    }
    void key(uint16_t code, bool down, int64_t) override {
        std::lock_guard lk(in_mu_);
        kb_.set(code, down);
        if (cs_) cs_->send_keyboard(kb_);
        ++input_events_;
    }
    void touch(const int32_t* c, int count, int64_t) override {
        TouchState t;
        for (int i = 0; i < count; ++i) {
            TouchContact tc;
            tc.id = uint8_t(c[i * 4]); tc.x = uint16_t(c[i * 4 + 1]); tc.y = uint16_t(c[i * 4 + 2]);
            tc.pressure = uint16_t(c[i * 4 + 3]);
            t.contacts.push_back(tc);
        }
        if (cs_) cs_->send_touch(t);
        ++input_events_;
    }

    std::string stats_line() override {
        char vb[200] = "waiting for video";
#ifdef SWAG_HAVE_VIDEO
        {
            std::lock_guard lk(video_mu_);
            if (video_) swv_stats_line(video_, vb, sizeof vb);
        }
#endif
        if (!cs_) return vb;
        const ReassemblerStats vs = cs_->video_stats();
        const int64_t now = now_us();
        const double dt = (now - rate_t_) / 1e6;
        double mbps = last_mbps_;
        if (dt >= 0.9) { mbps = double(vs.bytes - rate_b_) * 8 / 1e6 / dt; rate_b_ = vs.bytes; rate_t_ = now; last_mbps_ = mbps; }
        char b[480];
        int n = std::snprintf(b, sizeof b, "%s · rtt %.1f ms · %.0f Mb/s · lost fr %llu · fec %llu · late pkts %llu · vsync %llu", vb,
                              cs_->rtt_us() / 1000.0, mbps, (unsigned long long)vs.frames_lost,
                              (unsigned long long)vs.frames_fec_recovered, (unsigned long long)vs.late_packets, (unsigned long long)vsync_sent_);
#ifdef SWAG_HAVE_OPUS
        {
            std::lock_guard lk(audio_mu_);
            if (audio_) {
                AudioStats a = audio_->stats();
                std::snprintf(b + n, sizeof b - n, " · audio %.0f ms u%u", a.buffer_ms, a.underruns);
            }
        }
#else
        (void)n;
#endif
        return b;
    }

protected:
    bool dump_extra(const std::string& dir) override {
        LOGI("VSYNC_REPORTs sent: %llu", (unsigned long long)vsync_sent_);
        bool ok = true;
#ifdef SWAG_HAVE_VIDEO
        {
            std::lock_guard lk(video_mu_);
            if (video_) ok = swv_dump_csv(video_, (dir + "/frames.csv").c_str()) >= 0;
        }
#endif
        std::lock_guard lk(h_mu_);
        FILE* f = std::fopen((dir + "/host_timing.csv").c_str(), "w");
        if (!f) return false;
        std::fprintf(f, "frame_id,capture,capture_done,encode_start,encode_end,first_send,last_send,frame_bytes,target_kbps,clock_offset_us\n");
        const double off = cs_ ? cs_->clock_offset_us() : 0;
        for (auto& t : host_timing_)
            std::fprintf(f, "%u,%u,%u,%u,%u,%u,%u,%u,%u,%.0f\n", t.frame_id, t.capture, t.capture_done, t.encode_start,
                         t.encode_end, t.first_send, t.last_send, t.frame_bytes, t.target_bitrate_kbps, off);
        std::fclose(f);
        return ok;
    }

private:
    void on_cs_state(ClientSession::State s, const std::string& msg) {
        LOGI("ClientSession state %d: %s", int(s), msg.c_str());
        switch (s) {
            case ClientSession::State::Streaming: state_ = SessionState::Streaming; break;
            case ClientSession::State::Closed:
            case ClientSession::State::Failed: {
                state_ = SessionState::Ended;
                std::lock_guard lk(cmu_);
                fail_msg_ = msg;
                ccv_.notify_all();
                break;
            }
            default: break;
        }
    }

    void on_config(const StreamConfig& c) {
        LOGI("STREAM_CONFIG %u: codec %d %ux%u @ %.3f fps %u-bit %u kbps stripes %d/%u audio %u", c.config_id,
             int(c.codec), c.width, c.height, c.fps_mhz / 1000.0, c.bit_depth, c.bitrate_kbps, int(c.stripe_mode),
             c.stripe_count, c.audio_codec);
        {
            std::lock_guard lk(video_mu_);
            cfg_ = c;
            hdr_active_ = c.hdr();
            have_cfg_video_ = true;
            recreate_video_locked();
        }
        std::lock_guard lk(cmu_);
        have_config_ = true;
        ccv_.notify_all();
    }

    static swv_hdr_meta to_swv_meta(const std::array<uint8_t, 24>& packed, uint16_t cll, uint16_t fall) {
        swv_hdr_meta m{};
        const MasteringDisplay md = MasteringDisplay::unpack(packed);
        if (md.empty()) return m;
        for (int i = 0; i < 3; ++i) {
            m.primaries[i][0] = md.prim[size_t(2 * i)] * 0.00002f;
            m.primaries[i][1] = md.prim[size_t(2 * i + 1)] * 0.00002f;
        }
        m.white[0] = md.prim[6] * 0.00002f; m.white[1] = md.prim[7] * 0.00002f;
        m.max_mastering_nits = md.max_lum * 0.0001f; m.min_mastering_nits = md.min_lum * 0.0001f;
        m.max_cll = cll; m.max_fall = fall;
        return m;
    }

    void on_hdr_metadata(const HdrMetadataMsg& msg) {
#ifdef SWAG_HAVE_VIDEO
        std::lock_guard lk(video_mu_);
        cfg_.mastering = msg.mastering; cfg_.max_cll = msg.max_cll; cfg_.max_fall = msg.max_fall;
        if (!video_ || !cfg_.hdr()) return;
        const swv_hdr_meta m = to_swv_meta(msg.mastering, msg.max_cll, msg.max_fall);
        LOGI("HDR_METADATA cfg %u from frame %u: %.1f nits CLL %u FALL %u", msg.config_id, msg.from_frame,
             m.max_mastering_nits, msg.max_cll, msg.max_fall);
        if (m.max_mastering_nits > 0) swv_set_hdr_metadata(video_, &m);
#endif
    }

    void recreate_video_locked() {
#ifdef SWAG_HAVE_VIDEO
        if (!have_cfg_video_) return;
        if (video_) { swv_destroy(video_); video_ = nullptr; }
        std::lock_guard wl(win_mu_);
        if (!window_) return;
        swv_config vc{};
        vc.window = window_;
        vc.codec = cfg_.codec == Codec::Av1 ? SWV_CODEC_AV1 : cfg_.codec == Codec::H264 ? SWV_CODEC_AVC : SWV_CODEC_HEVC;
        vc.width = cfg_.width; vc.height = cfg_.height;
        vc.fps = int(std::lround(cfg_.fps_mhz / 1000.0));
        vc.bit_depth = cfg_.bit_depth;
        vc.hdr = cfg_.hdr() ? 1 : 0;
        vc.full_range = cfg_.full_range;
        swv_hdr_meta hm = to_swv_meta(cfg_.mastering, cfg_.max_cll, cfg_.max_fall);
        vc.hdr_meta = (vc.hdr && hm.max_mastering_nits > 0) ? &hm : nullptr;
        LOGI("video config: hdr %d full_range %d mastering %.1f-%.4f nits CLL %.0f FALL %.0f", vc.hdr, vc.full_range,
             hm.max_mastering_nits, hm.min_mastering_nits, hm.max_cll, hm.max_fall);
        vc.present_mode = SWV_PRESENT_SURFACECONTROL;
        video_ = swv_create(&vc);
        if (!video_) { LOGW("swv_create failed"); return; }
        swv_set_clock(video_, [](void* ctx, int64_t c_ns) -> int64_t {
            auto* self = static_cast<NetSession*>(ctx);
            return c_ns + int64_t(self->offset_us_.load() * 1000.0);
        }, this);
        need_key_ = true;
        arm_marker_locked();
        if (cs_) cs_->request_idr();
#endif
    }

    // Host test pattern marker: square x in [w-128, w), y in [0, 128) (host/gpu/shaders/pattern.comp).
    void arm_marker_locked() {
#ifdef SWAG_HAVE_VIDEO
        if (!video_ || !harness_on_) return;
        const int r = swv_set_marker(video_, cfg_.width - 96, 32, 64, 1,
            [](void* ctx, uint32_t frame_id, uint32_t bits, int64_t t_dec_ns, int64_t t_pres_ns) {
                static_cast<NetSession*>(ctx)->on_marker(frame_id, bits & 1, t_dec_ns / 1000, t_pres_ns / 1000);
            }, this);
        LOGI("marker detection armed: %d", r);
#endif
    }

    void on_frame(const CompletedFrame& f) {
        last_frame_change_us_ = int64_t(f.complete_us);
        if (cs_) offset_us_ = cs_->clock_offset_us();
#ifdef SWAG_HAVE_VIDEO
        std::lock_guard lk(video_mu_);
        if (!video_) return;
        const bool key = f.vflags & vflags::kKeyframe;
        if (need_key_ && !key) return;
        need_key_ = false;
        swv_frame_meta meta{};
        meta.frame_id = f.frame_id;
        if (cs_) {
            // capture ts32 (host µs) -> host µs unwrapped near "now" on the host clock
            const int64_t host_now = now_us() + int64_t(offset_us_.load());
            const int64_t cap = host_now + int32_t(f.capture_ts - uint32_t(host_now));
            meta.host_capture_ns = cap * 1000;
        }
        meta.rx_first_ns = int64_t(f.first_rx_us) * 1000;
        meta.rx_last_ns = int64_t(f.complete_us) * 1000;
        const int r = swv_submit(video_, &meta, f.data, f.size, key ? SWV_IN_KEYFRAME : 0);
        // phase alignment feed (PROTOCOL VSYNC_REPORT): one report per newly latched (presented) frame.
        // present_margin_us = p10 of (latch - decoded) over the last 32 frames (android-video's margin_low_us):
        // the host aims it at ~+0.5 ms. Polled here because every received frame passes through this thread.
        if (cs_) {
            swv_vsync v{};
            if (swv_get_vsync(video_, &v) == 0 && v.samples > 0 && v.last_latch_ns != last_latch_sent_) {
                last_latch_sent_ = v.last_latch_ns;
                VsyncReport vr;
                vr.last_vsync = uint64_t(v.last_latch_ns / 1000);
                vr.period_ns = uint32_t(v.period_ns);
                vr.present_margin_us = v.margin_low_us;
                cs_->send_vsync_report(vr);
                ++vsync_sent_;
            }
        }
        if (r == -1 && !decoder_dead_logged_) { decoder_dead_logged_ = true; LOGW("decoder dead"); }
#else
        (void)f;
#endif
    }

    void on_audio(const AudioPacket& a) {
#ifdef SWAG_HAVE_OPUS
        std::lock_guard lk(audio_mu_);
        if (!audio_) return;
        const uint8_t* fr[3]{};
        int lens[3]{};
        const int n = int(std::min<size_t>(a.frames.size(), 3));
        for (int i = 0; i < n; ++i) { fr[i] = a.frames[i].data(); lens[i] = int(a.frames[i].size()); }
        audio_->on_frames(a.audio_seq, fr, lens, n);
#else
        (void)a;
#endif
    }

    ClientStats client_stats() {
        ClientStats cs;
        cs.rssi_dbm = int16_t(rssi_.load());
        cs.link_mbps = uint16_t(link_mbps_.load());
        if (cs_) cs.frames_rx = uint32_t(cs_->video_stats().frames_valid);
#ifdef SWAG_HAVE_VIDEO
        {
            std::lock_guard lk(video_mu_);
            swv_stats vs{};
            if (video_ && swv_get_stats(video_, &vs) == 0) {
                cs.frames_decoded = uint32_t(vs.frames_decoded);
                cs.frames_presented = uint32_t(vs.frames_presented);
                cs.frames_dropped = uint32_t(vs.frames_dropped);
                cs.decode_us_p50 = vs.decode_p50 > 0 ? uint16_t(std::min(65.0, vs.decode_p50) * 1000) : 0;
                cs.decode_us_p99 = vs.decode_p99 > 0 ? uint16_t(std::min(65.0, vs.decode_p99) * 1000) : 0;
            }
        }
#endif
#ifdef SWAG_HAVE_OPUS
        {
            std::lock_guard lk(audio_mu_);
            if (audio_) {
                AudioStats a = audio_->stats();
                cs.audio_underruns = uint16_t(a.underruns);
                cs.audio_buffer_ms_x10 = uint16_t(a.buffer_ms * 10);
            }
        }
#endif
        return cs;
    }

    void teardown() {
        harness_stop();
        if (cs_) cs_->stop();
        if (run_thr_.joinable()) run_thr_.join();
#ifdef SWAG_HAVE_OPUS
        {
            std::lock_guard lk(audio_mu_);
            if (audio_) { audio_->close(); audio_.reset(); }
        }
#endif
#ifdef SWAG_HAVE_VIDEO
        {
            std::lock_guard lk(video_mu_);
            if (video_) { swv_destroy(video_); video_ = nullptr; }
        }
#endif
    }

    ConnectParams p_;
    std::unique_ptr<ClientSession> cs_;
    std::mutex caps_mu_;
    ClientCaps caps_;
    std::thread run_thr_;
    std::mutex cmu_;
    std::condition_variable ccv_;
    bool have_config_ = false, done_ = false;
    std::string fail_msg_;
    std::atomic<bool> started_{false};
    std::atomic<double> offset_us_{0};

    std::mutex video_mu_;
    StreamConfig cfg_;
    bool have_cfg_video_ = false;
    bool need_key_ = true;
    bool decoder_dead_logged_ = false;
    uint32_t vsync_ctr_ = 0;
    std::atomic<bool> harness_on_{false};
    std::atomic<bool> hdr_active_{false};
    int64_t last_latch_sent_ = 0;
    uint64_t vsync_sent_ = 0;
#ifdef SWAG_HAVE_VIDEO
    swv_session* video_ = nullptr;
#endif
#ifdef SWAG_HAVE_OPUS
    std::mutex audio_mu_;
    std::unique_ptr<AudioOut> audio_;
#endif
    std::mutex in_mu_;
    MouseState mouse_;
    KeyboardState kb_;
    std::atomic<uint64_t> input_events_{0};
    std::vector<FrameTiming> host_timing_;
    uint64_t rate_b_ = 0;
    int64_t rate_t_ = 0;
    double last_mbps_ = 0;
};

}  // namespace

std::unique_ptr<Session> make_protocol_session(const ConnectParams& p, std::string* err) {
    auto s = std::unique_ptr<NetSession>(new NetSession());
    if (!s->connect_(p, err)) return nullptr;
    return s;
}

}  // namespace swag::android
#endif
