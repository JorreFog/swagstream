// Protocol session on top of common/ (PROTOCOL.md v0). Owner: android-app.
// Threads: rx thread (recv, decrypt, reassemble, submit to video, control, timers); input sends come from the
// UI thread through InputSender; both share send_mu_ (seq + AEAD).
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
#include <sys/socket.h>
#include <unistd.h>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <deque>
#include <cerrno>
#include <cstring>
#include <map>
#include <optional>
#include <set>
#include <poll.h>

#include "swag/crypto.h"
#include "swag/protocol.h"
#include "swag/video.h"
#include "udp.h"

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

namespace {

int64_t now_us() { return mono_ns() / 1000; }

// NTP-style clock sync (PROTOCOL §7.6): samples over 20 s, offset = mean of the lowest-RTT 10 %.
class ClockSync {
public:
    void add(int64_t t1, int64_t t2, int64_t t3, int64_t t4) {
        const int64_t rtt = (t4 - t1) - (t3 - t2);
        const int64_t off = ((t2 - t1) + (t3 - t4)) / 2;   // host - client
        if (rtt < 0) return;
        std::lock_guard lk(mu_);
        s_.push_back({t4, rtt, off});
        while (!s_.empty() && t4 - s_.front().t > 20'000'000) s_.pop_front();
        std::vector<Sample> v(s_.begin(), s_.end());
        std::sort(v.begin(), v.end(), [](const Sample& a, const Sample& b) { return a.rtt < b.rtt; });
        const size_t k = std::max<size_t>(1, v.size() / 10);
        int64_t so = 0;
        for (size_t i = 0; i < k; ++i) so += v[i].off;
        offset_ = so / int64_t(k);
        min_rtt_ = v.front().rtt;
        last_rtt_ = rtt;
        valid_ = true;
    }
    bool valid() const { return valid_; }
    int64_t offset_us() const { return offset_.load(); }
    int64_t min_rtt_us() const { return min_rtt_.load(); }
    int64_t last_rtt_us() const { return last_rtt_.load(); }
    int64_t to_host(int64_t client_us) const { return client_us + offset_.load(); }

private:
    struct Sample { int64_t t, rtt, off; };
    std::mutex mu_;
    std::deque<Sample> s_;
    std::atomic<int64_t> offset_{0}, min_rtt_{0}, last_rtt_{0};
    std::atomic<bool> valid_{false};
};

struct Pending {
    MsgType type;
    std::vector<uint8_t> body;
    int64_t last_send_us = 0;
    int tries = 0;
};

class NetSession final : public Session {
public:
    ~NetSession() override { teardown(); }

    bool connect_(const ConnectParams& p, std::string* err) {
        p_ = p;
        if (!crypto_init()) { *err = "libsodium init failed"; return false; }
        if (p.pair_key.size() != 32) { *err = "not paired with this host"; return false; }
        fd_ = udp_connect(p.address, p.port, dscp::kControl, 8 << 20, err);
        if (fd_ < 0) return false;
        Id16 cid;
        std::copy(p.client_id, p.client_id + 16, cid.begin());
        Key32 key;
        std::copy(p.pair_key.begin(), p.pair_key.end(), key.begin());
        hs_ = client_make_hello(cid, key);
        // CLIENT_HELLO every 250 ms, max 20
        uint8_t buf[2048];
        for (int i = 0; i < 20 && !keys_; ++i) {
            send(fd_, hs_.hello_packet.data(), hs_.hello_packet.size(), 0);
            const int64_t until = now_us() + 250'000;
            while (now_us() < until) {
                long n = udp_recv_timeout(fd_, buf, sizeof buf, 20);
                if (n <= 0) continue;
                auto h = OuterHeader::decode(buf, size_t(n));
                if (!h) continue;
                if (h->type == PacketType::HelloReject) {
                    const int r = n > long(kOuterHeaderSize) ? buf[kOuterHeaderSize] : 0;
                    *err = r == 1 ? "host does not know this device: pair again"
                         : r == 2 ? "pairing key mismatch: pair again"
                         : r == 3 ? "protocol version mismatch" : r == 4 ? "host is busy" : "rejected";
                    return false;
                }
                if (h->type == PacketType::HostHello) {
                    Id16 hid{};
                    auto k = client_process_host_hello(hs_, buf, size_t(n), &hid);
                    if (!k) { *err = "host hello did not verify"; return false; }
                    keys_ = *k;
                    session_id_ = k->session_id;
                    tx_ = Aead(k->cipher, k->c2h);
                    rx_ = Aead(k->cipher, k->h2c);
                    break;
                }
            }
        }
        if (!keys_) { *err = "no answer from the host (is swagstreamd running?)"; return false; }
        LOGI("handshake ok: session %08x cipher %d", session_id_, int(keys_->cipher));
        seq_ = 1;   // seq 0 was CLIENT_HELLO
        state_ = SessionState::Connecting;

        ClientCaps c;
        c.display_w = uint16_t(p.display_w); c.display_h = uint16_t(p.display_h);
        c.refresh_mhz = uint32_t(p.refresh_mhz);
        c.codec_mask = codecbit::kHevcMain | codecbit::kHevcMain10 | codecbit::kAv1Main | codecbit::kAv1Main10;
        c.max_decoders = 1;
        c.hdr = p.hdr ? 0x1 : 0;
        c.max_bitrate_kbps = uint32_t(p.bitrate_kbps);
        c.panel_max_nits = uint16_t(p.panel_max_nits);
        c.panel_min_millinits = uint16_t(p.panel_min_millinits);
        c.audio_channels = uint8_t(p.audio_channels ? p.audio_channels : 2);
        c.features = feat::kNack | feat::kFrameAckRef | feat::kTouch | feat::kAudioRedundancy;
        c.want_w = uint16_t(p.want_w); c.want_h = uint16_t(p.want_h); c.want_fps_mhz = uint32_t(p.want_fps_mhz);
        send_reliable(MsgType::ClientCaps, c.encode());
        // wait (here, synchronously) for STREAM_CONFIG
        const int64_t until = now_us() + 3'000'000;
        while (now_us() < until && !have_config_) {
            long n = udp_recv_timeout(fd_, buf, sizeof buf, 10);
            if (n > 0) on_datagram(buf, size_t(n));
            retransmit();
        }
        if (!have_config_) { *err = "host sent no stream config"; return false; }
        return true;
    }

    void set_surface(ANativeWindow* win) override {
        Session::set_surface(win);
        std::lock_guard lk(video_mu_);
        recreate_video_locked();
    }

    bool start() override {
        if (running_) return true;
        running_ = true;
        input_->start();
#ifdef SWAG_HAVE_OPUS
        if (p_.audio_channels > 0 && cfg_.audio_codec == 1) {
            audio_ = std::make_unique<AudioOut>(cfg_.audio_channels, cfg_.audio_frame_samples);
            if (!audio_->open()) { LOGW("audio open failed"); audio_.reset(); }
        }
#endif
        send_reliable(MsgType::Start, {cfg_.config_id});
        rx_thr_ = std::thread([this] { rx_loop(); });
        return true;
    }

    void stop() override {
        if (running_ && keys_) send_reliable(MsgType::Bye, {0});
        teardown();
        Session::stop();
    }

    std::string stats_line() override {
        char vb[160] = "no video";
#ifdef SWAG_HAVE_VIDEO
        {
            std::lock_guard lk(video_mu_);
            if (video_) swv_stats_line(video_, vb, sizeof vb);
        }
#endif
        const auto& rs = reasm_stats_;
        char b[400];
        std::snprintf(b, sizeof b, "%s · rtt %.1f ms · %.0f Mb/s · lost %llu/%llu fr · fec %llu%s", vb,
                      clock_.last_rtt_us() / 1000.0, rx_mbps_.load(), (unsigned long long)rs.frames_lost.load(),
                      (unsigned long long)rs.frames_valid.load(), (unsigned long long)rs.frames_fec.load(),
                      state_ == SessionState::Reconnecting ? " · RECONNECTING" : "");
        return b;
    }

    bool harness_start(int period_ms, int count) override {
        harness_on_ = true;
        {
            std::lock_guard lk(video_mu_);
            arm_marker_locked();
        }
        return Session::harness_start(period_ms, count);
    }

protected:
    void send_input_payload(const uint8_t* p, size_t n) override {
        if (keys_) seal_send(PacketType::Input, 0, p, n);
    }

private:
    // ---------------- send ----------------
    void seal_send(PacketType t, uint16_t flags, const uint8_t* pt, size_t n) {
        uint8_t out[2048];
        if (n + kAeadOverhead > sizeof out) return;
        std::lock_guard lk(send_mu_);
        OuterHeader h;
        h.type = t;
        h.flags = flags;
        h.session_id = session_id_;
        h.seq = seq_++;
        h.send_ts = mono_us32();
        const size_t len = tx_.seal(h, pt, n, out);
        ::send(fd_, out, len, MSG_DONTWAIT);
        last_send_us_ = now_us();
    }

    void send_control(const std::vector<uint8_t>& payload) { seal_send(PacketType::Control, 0, payload.data(), payload.size()); }

    void send_reliable(MsgType t, std::vector<uint8_t> body) {
        uint32_t id;
        std::vector<uint8_t> pl;
        {
            std::lock_guard lk(rel_mu_);
            id = next_msg_id_++;
            append_control_msg(pl, t, true, id, body);
            pending_[id] = Pending{t, std::move(body), now_us(), 1};
        }
        send_control(pl);
    }

    void send_unreliable(MsgType t, const std::vector<uint8_t>& body) {
        std::vector<uint8_t> pl;
        append_control_msg(pl, t, false, 0, body);
        send_control(pl);
    }

    void retransmit() {
        const int64_t now = now_us();
        const int64_t rto = std::max<int64_t>(20'000, 2 * clock_.min_rtt_us());
        std::vector<uint8_t> pl;
        {
            std::lock_guard lk(rel_mu_);
            for (auto it = pending_.begin(); it != pending_.end();) {
                Pending& p = it->second;
                if (now - p.last_send_us >= rto) {
                    if (p.tries >= 50) { LOGW("reliable msg %u type %d gave up", it->first, int(p.type)); broken_ = true; it = pending_.erase(it); continue; }
                    append_control_msg(pl, p.type, true, it->first, p.body);
                    p.last_send_us = now;
                    ++p.tries;
                }
                ++it;
            }
        }
        if (!pl.empty()) send_control(pl);
    }

    // ---------------- receive ----------------
    void on_datagram(const uint8_t* buf, size_t n) {
        auto h = OuterHeader::decode(buf, n);
        if (!h || h->version != kWireVersion) return;
        if (!is_encrypted(h->type)) return;
        if (h->session_id != session_id_) return;
        long pl = rx_.open(*h, buf, n, plain_);
        if (pl < 0) { ++auth_fail_; return; }
        if (!replay_.check_and_mark(h->seq)) return;
        // loss accounting on the host->client seq
        track_seq(h->seq);
        const int64_t now = now_us();
        last_rx_us_ = now;
        rx_bytes_ += n;
        switch (h->type) {
            case PacketType::Video: if (reasm_) reasm_->on_packet(*h, plain_, size_t(pl), uint64_t(now)); break;
            case PacketType::Audio:
#ifdef SWAG_HAVE_OPUS
                if (audio_) audio_->on_packet(plain_, size_t(pl));
#endif
                break;
            case PacketType::Control: on_control(plain_, size_t(pl), *h, now); break;
            default: break;
        }
    }

    void track_seq(uint32_t seq) {
        ++rx_total_;
        if (!have_seq_) { have_seq_ = true; highest_seq_ = seq; first_seq_ = seq; return; }
        const int32_t d = int32_t(seq - highest_seq_);
        if (d > 0) {
            if (d > 1) max_burst_ = std::max<uint32_t>(max_burst_, uint32_t(d - 1));
            highest_seq_ = seq;
        } else {
            ++reordered_;
        }
    }

    void on_control(const uint8_t* p, size_t n, const OuterHeader& h, int64_t now) {
        std::vector<ControlMsg> msgs;
        if (!parse_control_payload(p, n, msgs)) return;
        std::vector<uint32_t> acks;
        for (auto& m : msgs) {
            if (m.reliable()) {
                acks.push_back(m.msg_id);
                if (seen_ids_.count(m.msg_id)) continue;
                seen_ids_.insert(m.msg_id);
                if (seen_ids_.size() > 1024) seen_ids_.erase(seen_ids_.begin());
            }
            switch (m.type) {
                case MsgType::CtrlAck: {
                    if (m.body.empty()) break;
                    std::lock_guard lk(rel_mu_);
                    const size_t cnt = m.body[0];
                    for (size_t i = 0; i < cnt && 1 + i * 4 + 4 <= m.body.size(); ++i) {
                        uint32_t id;
                        std::memcpy(&id, &m.body[1 + i * 4], 4);
                        pending_.erase(id);
                    }
                    break;
                }
                case MsgType::StreamConfig: {
                    StreamConfig c = StreamConfig::decode(m.body);
                    LOGI("STREAM_CONFIG %u: codec %d %ux%u @ %.3f fps %u-bit %u kbps stripes %d/%u", c.config_id,
                         int(c.codec), c.width, c.height, c.fps_mhz / 1000.0, c.bit_depth, c.bitrate_kbps,
                         int(c.stripe_mode), c.stripe_count);
                    const bool changed = !have_config_ || c.config_id != cfg_.config_id;
                    cfg_ = c;
                    have_config_ = true;
                    if (changed) {
                        std::lock_guard lk(video_mu_);
                        recreate_video_locked();
                        if (running_) send_reliable(MsgType::Start, {cfg_.config_id});
                    }
                    break;
                }
                case MsgType::Bye:
                    LOGI("host BYE reason %d", m.body.empty() ? -1 : m.body[0]);
                    state_ = SessionState::Ended;
                    break;
                case MsgType::ClockPing: {
                    ClockPing pi = ClockPing::decode(m.body);
                    ClockPong po;
                    po.ping_id = pi.ping_id; po.t1 = pi.t1; po.t2 = uint64_t(now); po.t3 = uint64_t(now_us());
                    send_unreliable(MsgType::ClockPong, po.encode());
                    break;
                }
                case MsgType::ClockPong: {
                    ClockPong po = ClockPong::decode(m.body);
                    clock_.add(int64_t(po.t1), int64_t(po.t2), int64_t(po.t3), now);
                    break;
                }
                case MsgType::HostStats: host_stats_ = HostStats::decode(m.body); break;
                case MsgType::FrameTiming: {
                    FrameTiming ft = FrameTiming::decode(m.body);
                    std::lock_guard lk(h_mu_);
                    if (host_timing_.size() < 200'000) host_timing_.push_back(ft);
                    break;
                }
                case MsgType::Keepalive:
                default: break;
            }
        }
        if (!acks.empty()) {
            std::vector<uint8_t> body{uint8_t(std::min<size_t>(acks.size(), 255))};
            for (size_t i = 0; i < body[0]; ++i) {
                uint8_t b[4];
                std::memcpy(b, &acks[i], 4);
                body.insert(body.end(), b, b + 4);
            }
            send_unreliable(MsgType::CtrlAck, body);
        }
        (void)h;
    }

    // ---------------- video ----------------
    void recreate_video_locked() {
        if (!have_config_) return;
        if (!reasm_) make_reassembler();
#ifdef SWAG_HAVE_VIDEO
        if (video_) { swv_destroy(video_); video_ = nullptr; }
        std::lock_guard wl(win_mu_);
        if (!window_) return;
        swv_config vc{};
        vc.window = window_;
        vc.codec = cfg_.codec == Codec::Av1 ? SWV_CODEC_AV1 : cfg_.codec == Codec::H264 ? SWV_CODEC_AVC : SWV_CODEC_HEVC;
        vc.width = cfg_.width; vc.height = cfg_.height;
        vc.fps = int(std::lround(cfg_.fps_mhz / 1000.0));
        vc.bit_depth = cfg_.bit_depth;
        vc.hdr = cfg_.transfer == 16 ? 1 : 0;
        vc.present_mode = SWV_PRESENT_SURFACECONTROL;
        video_ = swv_create(&vc);
        if (!video_) { LOGW("swv_create failed"); return; }
        swv_set_clock(video_, [](void* ctx, int64_t c_ns) -> int64_t {
            return static_cast<ClockSync*>(ctx)->to_host(c_ns / 1000) * 1000;
        }, &clock_);
        need_key_ = true;
        arm_marker_locked();
        if (running_) send_reliable(MsgType::RequestIdr, std::vector<uint8_t>(4, 0));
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

    void make_reassembler() {
        VideoReassembler::Callbacks cb;
        cb.on_frame = [this](const CompletedFrame& f) { on_frame(f); };
        cb.on_ack = [this](const FrameAck& a) { pending_ack_ = a; have_ack_ = true; ack_dirty_ = true; };
        cb.on_train = [this](const TrainReport& t) { trains_.push_back(t); };
        cb.on_nack = [this](const std::vector<NackEntry>& v) { if (!v.empty()) send_unreliable(MsgType::Nack, encode_nack(v)); };
        cb.on_lost = [this](uint32_t) { ++reasm_stats_.frames_lost; };
        reasm_ = std::make_unique<VideoReassembler>(std::move(cb));
    }

    void on_frame(const CompletedFrame& f) {
        ++reasm_stats_.frames_valid;
        last_frame_change_us_ = int64_t(f.complete_us);
        if (state_ == SessionState::Connecting || state_ == SessionState::Reconnecting) state_ = SessionState::Streaming;
#ifdef SWAG_HAVE_VIDEO
        std::lock_guard lk(video_mu_);
        if (!video_) return;
        const bool key = f.vflags & vflags::kKeyframe;
        if (need_key_ && !key) return;
        need_key_ = false;
        swv_frame_meta meta{};
        meta.frame_id = f.frame_id;
        // host capture ts32 -> host ns, unwrapped near the current host time estimate
        const int64_t host_now = clock_.to_host(now_us());
        const int64_t cap = host_now + int32_t(f.capture_ts - uint32_t(host_now));
        meta.host_capture_ns = clock_.valid() ? cap * 1000 : 0;
        meta.rx_first_ns = int64_t(f.first_rx_us) * 1000;
        meta.rx_last_ns = int64_t(f.complete_us) * 1000;
        int r = swv_submit(video_, &meta, f.data, f.size, key ? SWV_IN_KEYFRAME : 0);
        if (r == -1 && !decoder_dead_logged_) { decoder_dead_logged_ = true; LOGW("decoder dead"); }
#else
        (void)f;
#endif
    }

    // ---------------- rx loop + timers ----------------
    void rx_loop() {
        errno = 0;
        const int pr = setpriority(PRIO_PROCESS, 0, -16);
        LOGI("rx thread nice -16: %s", pr == 0 ? "ok" : strerror(errno));
        constexpr int kBatch = 32;
        static thread_local uint8_t bufs[kBatch][2048];
        mmsghdr msgs[kBatch]{};
        iovec iov[kBatch]{};
        for (int i = 0; i < kBatch; ++i) {
            iov[i] = {bufs[i], sizeof bufs[i]};
            msgs[i].msg_hdr.msg_iov = &iov[i];
            msgs[i].msg_hdr.msg_iovlen = 1;
        }
        int64_t next_ping = now_us(), next_loss = now_us() + 100'000, next_stats = now_us() + 1'000'000;
        int64_t next_rate = now_us() + 1'000'000;
        const int64_t t_start = now_us();
        uint64_t rate_bytes0 = 0;
        uint32_t ping_id = 0;
        while (running_) {
            pollfd pfd{fd_, POLLIN, 0};
            poll(&pfd, 1, 1);
            int n = recvmmsg(fd_, msgs, kBatch, MSG_DONTWAIT, nullptr);
            for (int i = 0; i < n; ++i) on_datagram(bufs[i], msgs[i].msg_len);
            const int64_t now = now_us();
            if (reasm_) {
                reasm_->poll(uint64_t(now));
                const auto& s = reasm_->stats();
                reasm_stats_.frames_fec = s.frames_fec_recovered;
            }
            flush_feedback();
            retransmit();
            if (now >= next_ping) {
                ClockPing pi;
                pi.ping_id = ++ping_id;
                pi.t1 = uint64_t(now);
                send_unreliable(MsgType::ClockPing, pi.encode());
                next_ping = now + (now - t_start < 1'000'000 ? 20'000 : 50'000);
            }
            if (now >= next_loss) { send_loss_report(); next_loss = now + 100'000; }
            if (now >= next_stats) { send_client_stats(); next_stats = now + 1'000'000; }
            if (now >= next_rate) {
                const uint64_t b = rx_bytes_.load();
                rx_mbps_ = double(b - rate_bytes0) * 8 / 1e6;
                rate_bytes0 = b;
                next_rate = now + 1'000'000;
            }
            if (now - last_send_us_ > 100'000) send_unreliable(MsgType::Keepalive, {});
            // liveness: reconnecting after 500 ms without video while streaming, end after 3 s of silence
            if (state_ == SessionState::Streaming && now - last_frame_change_us_ > 500'000 && now - last_rx_us_ > 500'000)
                state_ = SessionState::Reconnecting;
            if (now - last_rx_us_ > 3'000'000 || broken_) {
                LOGW("session timeout (%s)", broken_ ? "reliable gave up" : "3 s silence");
                state_ = SessionState::Ended;
                break;
            }
            if (state_ == SessionState::Ended) break;
        }
    }

    void flush_feedback() {
        if (!ack_dirty_ && trains_.empty()) return;
        std::vector<uint8_t> pl;
        if (have_ack_) append_control_msg(pl, MsgType::FrameAck, false, 0, pending_ack_.encode());
        for (auto& t : trains_) append_control_msg(pl, MsgType::TrainReport, false, 0, t.encode());
        trains_.clear();
        ack_dirty_ = false;
        send_control(pl);
    }

    void send_loss_report() {
        LossReport r;
        r.highest_seq = highest_seq_;
        r.rx_total = uint32_t(rx_total_);
        const uint64_t expected = have_seq_ ? uint64_t(uint32_t(highest_seq_ - first_seq_)) + 1 : 0;
        r.lost_total = expected > rx_total_ ? uint32_t(expected - rx_total_) : 0;
        r.reordered_total = reordered_;
        r.max_burst = uint16_t(std::min<uint32_t>(max_burst_, 65535));
        max_burst_ = 0;
        r.interval_ms = 100;
        if (reasm_) {
            r.frames_lost_total = uint32_t(reasm_->stats().frames_lost);
            r.frames_fec_recovered_total = uint32_t(reasm_->stats().frames_fec_recovered);
        }
        std::vector<uint8_t> pl;
        if (have_ack_) append_control_msg(pl, MsgType::FrameAck, false, 0, pending_ack_.encode());   // repeat last ACK
        append_control_msg(pl, MsgType::LossReport, false, 0, r.encode());
        send_control(pl);
    }

    void send_client_stats() {
        ClientStats cs;
        if (reasm_) cs.frames_rx = uint32_t(reasm_->stats().frames_valid);
#ifdef SWAG_HAVE_VIDEO
        {
            std::lock_guard lk(video_mu_);
            swv_stats vs{};
            if (video_ && swv_get_stats(video_, &vs) == 0) {
                cs.frames_decoded = uint32_t(vs.frames_decoded);
                cs.frames_presented = uint32_t(vs.frames_presented);
                cs.frames_dropped = uint32_t(vs.frames_dropped);
                cs.decode_us_p50 = vs.decode_p50 > 0 ? uint16_t(vs.decode_p50 * 1000) : 0;
                cs.decode_us_p99 = vs.decode_p99 > 0 ? uint16_t(std::min(65535.0, vs.decode_p99 * 1000)) : 0;
            }
        }
#endif
#ifdef SWAG_HAVE_OPUS
        if (audio_) {
            AudioStats a = audio_->stats();
            cs.audio_underruns = uint16_t(a.underruns);
            cs.audio_buffer_ms_x10 = uint16_t(a.buffer_ms * 10);
        }
#endif
        send_unreliable(MsgType::ClientStats, cs.encode());
    }

    void teardown() {
        running_ = false;
        if (rx_thr_.joinable()) rx_thr_.join();
        input_->stop();
#ifdef SWAG_HAVE_OPUS
        if (audio_) { audio_->close(); audio_.reset(); }
#endif
#ifdef SWAG_HAVE_VIDEO
        {
            std::lock_guard lk(video_mu_);
            if (video_) { swv_destroy(video_); video_ = nullptr; }
        }
#endif
        if (fd_ >= 0) { close(fd_); fd_ = -1; }
    }

protected:
    bool dump_extra(const std::string& dir) override {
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
        for (auto& t : host_timing_)
            std::fprintf(f, "%u,%u,%u,%u,%u,%u,%u,%u,%u,%lld\n", t.frame_id, t.capture, t.capture_done, t.encode_start,
                         t.encode_end, t.first_send, t.last_send, t.frame_bytes, t.target_bitrate_kbps,
                         (long long)clock_.offset_us());
        std::fclose(f);
        return ok;
    }

private:
    ConnectParams p_;
    int fd_ = -1;
    ClientHandshake hs_;
    std::optional<SessionKeys> keys_;
    uint32_t session_id_ = 0;
    Aead tx_, rx_;
    ReplayWindow replay_;
    std::mutex send_mu_;
    uint32_t seq_ = 0;
    std::atomic<int64_t> last_send_us_{0};
    std::atomic<int64_t> last_rx_us_{now_us()};
    uint8_t plain_[2048];
    uint64_t auth_fail_ = 0;
    std::atomic<uint64_t> rx_bytes_{0};
    std::atomic<double> rx_mbps_{0};

    std::mutex rel_mu_;
    uint32_t next_msg_id_ = 1;
    std::map<uint32_t, Pending> pending_;
    std::set<uint32_t> seen_ids_;
    std::atomic<bool> broken_{false};

    StreamConfig cfg_;
    std::atomic<bool> have_config_{false};
    std::atomic<bool> running_{false};
    std::thread rx_thr_;
    ClockSync clock_;
    HostStats host_stats_;
    std::vector<FrameTiming> host_timing_;

    std::unique_ptr<VideoReassembler> reasm_;
    FrameAck pending_ack_;
    bool have_ack_ = false, ack_dirty_ = false;
    std::vector<TrainReport> trains_;
    struct { std::atomic<uint64_t> frames_valid{0}, frames_lost{0}, frames_fec{0}; } reasm_stats_;

    bool have_seq_ = false;
    uint32_t highest_seq_ = 0, first_seq_ = 0, reordered_ = 0, max_burst_ = 0;
    uint64_t rx_total_ = 0;

    std::mutex video_mu_;
    bool need_key_ = true;
    std::atomic<bool> harness_on_{false};
    bool decoder_dead_logged_ = false;
#ifdef SWAG_HAVE_VIDEO
    swv_session* video_ = nullptr;
#endif
#ifdef SWAG_HAVE_OPUS
    std::unique_ptr<AudioOut> audio_;
#endif
};

}  // namespace

std::unique_ptr<Session> make_protocol_session(const ConnectParams& p, std::string* err) {
    auto s = std::unique_ptr<NetSession>(new NetSession());
    if (!s->connect_(p, err)) return nullptr;
    return s;
}

}  // namespace swag::android
#endif
