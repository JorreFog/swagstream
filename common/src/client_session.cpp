#include "swag/client_session.h"

#include <cstring>

namespace swag {

// ---------------------------------------------------------------- loss tracker
void LossTracker::on_seq(uint32_t seq) {
    if (!any) {
        any = true;
        first = highest = fin = seq;
        rx = 1;
        got[seq & (kRing - 1)] = 1;
        return;
    }
    if (diff32(seq, fin) < 0) {  // arrived after it was already counted lost
        ++too_late;
        return;
    }
    ++rx;
    int32_t d = diff32(seq, highest);
    if (d > 0) {
        if (uint32_t(diff32(seq, fin)) >= kRing - 1) finalize(seq - (kRing / 2));  // huge jump: keep the ring valid
        for (uint32_t s = highest + 1; s != seq; ++s) got[s & (kRing - 1)] = 0;
        highest = seq;
    } else {
        ++reordered;
    }
    got[seq & (kRing - 1)] = 1;
}

void LossTracker::finalize(uint32_t upto) {
    if (!any) return;
    if (diff32(upto, highest) > 0) upto = highest + 1;
    while (diff32(upto, fin) > 0) {
        if (got[fin & (kRing - 1)]) {
            run = 0;
        } else {
            ++lost_final;
            ++run;
            if (run > max_burst) max_burst = uint16_t(std::min<uint32_t>(run, 65535));
        }
        ++fin;
    }
}

// ---------------------------------------------------------------- pairing
static std::vector<uint8_t> plain_packet(PacketType t, const std::vector<uint8_t>& body) {
    std::vector<uint8_t> pkt(kOuterHeaderSize);
    OuterHeader h;
    h.type = t;
    h.send_ts = ts32(now_us());
    h.encode(pkt.data());
    pkt.insert(pkt.end(), body.begin(), body.end());
    return pkt;
}

std::optional<PairedHost> pair_with_host(const SockAddr& host, const ClientIdentity& me,
                                         const std::function<std::string()>& pin_provider, std::string* err,
                                         int timeout_ms) {
    crypto_init();
    UdpOptions uo;
    uo.dscp = dscp::kControl;
    auto sock = make_posix_udp(uo, err);
    if (!sock) return std::nullopt;
    PairingClientState st;
    auto start_pkt = plain_packet(PacketType::PairStart, pair_client_start(st, me.client_id, me.name));
    uint8_t buf[2048];
    uint64_t deadline = now_us() + uint64_t(timeout_ms) * 1000;
    // 1. PAIR_START until PAIR_CHALLENGE
    std::vector<uint8_t> chal;
    while (chal.empty()) {
        if (now_us() > deadline) {
            if (err) *err = "no answer from host";
            return std::nullopt;
        }
        sock->send_to(start_pkt.data(), start_pkt.size(), host);
        uint64_t until = now_us() + 500000;
        while (now_us() < until) {
            SockAddr from;
            long n = sock->recv_from(buf, sizeof buf, from, 100);
            if (n <= 0) continue;
            auto h = OuterHeader::decode(buf, size_t(n));
            if (!h) continue;
            if (h->type == PacketType::PairChallenge) {
                chal.assign(buf + kOuterHeaderSize, buf + n);
                break;
            }
            if (h->type == PacketType::PairFail) {
                if (err) *err = "host refused pairing (reason " + std::to_string(n > 16 ? buf[16] : 0) + ")";
                return std::nullopt;
            }
        }
    }
    std::string pin = pin_provider();
    if (pin.empty()) {
        if (err) *err = "aborted";
        return std::nullopt;
    }
    auto resp = pair_client_respond(st, chal.data(), chal.size(), pin);
    if (!resp) {
        if (err) *err = "bad challenge";
        return std::nullopt;
    }
    auto resp_pkt = plain_packet(PacketType::PairResponse, *resp);
    deadline = now_us() + 15'000'000;
    while (now_us() < deadline) {
        sock->send_to(resp_pkt.data(), resp_pkt.size(), host);
        uint64_t until = now_us() + 500000;
        while (now_us() < until) {
            SockAddr from;
            long n = sock->recv_from(buf, sizeof buf, from, 100);
            if (n <= 0) continue;
            auto h = OuterHeader::decode(buf, size_t(n));
            if (!h) continue;
            if (h->type == PacketType::PairConfirm) {
                if (!pair_client_confirm(st, buf + kOuterHeaderSize, size_t(n) - kOuterHeaderSize)) {
                    if (err) *err = "host confirmation invalid";
                    return std::nullopt;
                }
                PairedHost ph;
                ph.host_id = st.host_id;
                ph.name = st.host_name;
                ph.pair_key = st.pair_key;
                return ph;
            }
            if (h->type == PacketType::PairFail) {
                if (err) *err = (n > 16 && buf[16] == 1) ? "wrong PIN" : "pairing failed";
                return std::nullopt;
            }
        }
    }
    if (err) *err = "timeout waiting for confirmation";
    return std::nullopt;
}

void discover_hosts(const Id16& client_id, int wait_ms,
                    const std::function<void(const DiscoveryAnnounce&, const SockAddr&)>& on_host) {
    UdpOptions uo;
    uo.broadcast = true;
    auto sock = make_posix_udp(uo);
    if (!sock) return;
    DiscoveryProbe p;
    p.client_id = client_id;
    auto pkt = p.encode();
    auto bc = SockAddr::ipv4_broadcast(kDefaultDiscoveryPort);
    uint64_t end = now_us() + uint64_t(wait_ms) * 1000;
    uint64_t next_send = 0;
    uint8_t buf[1500];
    while (now_us() < end) {
        if (now_us() >= next_send) {
            sock->send_to(pkt.data(), pkt.size(), bc);
            next_send = now_us() + 1'000'000;
        }
        SockAddr from;
        long n = sock->recv_from(buf, sizeof buf, from, 50);
        if (n <= 0) continue;
        if (auto a = DiscoveryAnnounce::decode(buf, size_t(n))) on_host(*a, from);
    }
}

// ---------------------------------------------------------------- session
ClientSession::ClientSession(Options o, Callbacks cb) : o_(std::move(o)), cb_(std::move(cb)) {
    crypto_init();
    VideoReassembler::Callbacks rc;
    rc.on_frame = [this](const CompletedFrame& f) {
        if (cb_.on_frame) cb_.on_frame(f);
    };
    if (cb_.on_stripe) rc.on_stripe = [this](const CompletedStripe& s) { cb_.on_stripe(s); };
    rc.on_ack = [this](const FrameAck& a) { queue_ctrl(MsgType::FrameAck, a.encode(), false); };
    rc.on_train = [this](const TrainReport& t) { queue_ctrl(MsgType::TrainReport, t.encode(), false); };
    rc.on_nack = [this](const std::vector<NackEntry>& v) { queue_ctrl(MsgType::Nack, encode_nack(v), false); };
    reasm_ = std::make_unique<VideoReassembler>(rc);
    reasm_->set_nack(o_.nack);
}

ClientSession::~ClientSession() = default;

void ClientSession::set_state(State s, const std::string& msg) {
    state_ = s;
    if (cb_.on_state) cb_.on_state(s, msg);
}

void ClientSession::send_encrypted(PacketType t, const uint8_t* p, size_t n, bool input_socket, uint16_t flags) {
    uint8_t out[2048];
    if (n + kAeadOverhead > sizeof out) return;
    std::lock_guard<std::mutex> lk(send_mu_);
    if (!tx_.valid()) return;
    OuterHeader h;
    h.type = t;
    h.flags = flags | (input_socket && input_sock_ ? pflags::kFromInputSocket : 0);
    h.session_id = keys_.session_id;
    h.seq = seq_++;
    h.send_ts = ts32(now_us());
    size_t len = tx_.seal(h, p, n, out);
    UdpSocket* s = (input_socket && input_sock_) ? input_sock_.get() : sock_.get();
    s->send_to(out, len, o_.host);
}

bool ClientSession::handshake() {
    set_state(State::Handshaking, "connecting to " + o_.host.to_string());
    auto hs = client_make_hello(o_.me.client_id, o_.paired.pair_key);
    uint8_t buf[2048];
    for (int attempt = 0; attempt < 20 && !stop_; ++attempt) {
        sock_->send_to(hs.hello_packet.data(), hs.hello_packet.size(), o_.host);
        uint64_t until = now_us() + 250000;
        while (now_us() < until && !stop_) {
            SockAddr from;
            long n = sock_->recv_from(buf, sizeof buf, from, 50);
            if (n <= 0) continue;
            auto h = OuterHeader::decode(buf, size_t(n));
            if (!h) continue;
            if (h->type == PacketType::HelloReject) {
                uint8_t reason = n > 16 ? buf[16] : 0;
                set_state(State::Failed, reason == 1 ? "not paired with this host" : "host rejected hello (" +
                                                                                       std::to_string(reason) + ")");
                return false;
            }
            if (h->type != PacketType::HostHello) continue;
            Id16 hid;
            auto keys = client_process_host_hello(hs, buf, size_t(n), &hid);
            if (!keys) continue;
            keys_ = *keys;
            tx_ = Aead(keys_.cipher, keys_.c2h);
            rx_ = Aead(keys_.cipher, keys_.h2c);
            return true;
        }
    }
    if (!stop_) set_state(State::Failed, "no answer from host");
    return false;
}

void ClientSession::queue_ctrl(MsgType t, std::vector<uint8_t> body, bool reliable) {
    std::lock_guard<std::mutex> lk(ctrl_mu_);
    ctrl_.queue(t, std::move(body), reliable);
}

void ClientSession::update_caps(const ClientCaps& c) {
    ClientCaps nc = c;
    {
        std::lock_guard<std::mutex> lk(mu_);
        nc.max_datagram = o_.caps.max_datagram;  // fixed for the session
        o_.caps = nc;
    }
    queue_ctrl(MsgType::ClientCaps, nc.encode(), true);
}

void ClientSession::set_hdr_pref(HdrPref p) {
    ClientCaps c;
    {
        std::lock_guard<std::mutex> lk(mu_);
        c = o_.caps;
    }
    c.hdr_pref = p;
    update_caps(c);
}

void ClientSession::flush_control(uint64_t now) {
    size_t maxp;
    {
        std::lock_guard<std::mutex> lk(mu_);
        maxp = o_.caps.max_datagram - kAeadOverhead;
    }
    std::vector<std::vector<uint8_t>> pkts;
    {
        std::lock_guard<std::mutex> lk(ctrl_mu_);
        pkts = ctrl_.collect(now, maxp);
    }
    for (auto& p : pkts) send_encrypted(PacketType::Control, p.data(), p.size(), false);
}

void ClientSession::handle_control(std::vector<ControlMsg>&& raw, uint64_t now) {
    std::vector<ControlMsg> msgs;
    {
        std::lock_guard<std::mutex> lk(ctrl_mu_);
        msgs = ctrl_.on_receive(std::move(raw));
    }
    for (auto& m : msgs) {
        switch (m.type) {
            case MsgType::StreamConfig: {
                auto c = StreamConfig::decode(m.body);
                {
                    std::lock_guard<std::mutex> lk(mu_);
                    cfg_ = c;
                }
                if (cb_.on_config) cb_.on_config(c);
                std::vector<uint8_t> b{c.config_id};
                queue_ctrl(MsgType::Start, b, true);
                if (state_ != State::Streaming) set_state(State::Configured, "config " + std::to_string(c.config_id));
                break;
            }
            case MsgType::HdrMetadata:
                if (cb_.on_hdr_metadata) cb_.on_hdr_metadata(HdrMetadataMsg::decode(m.body));
                break;
            case MsgType::ClockPing: {
                auto p = ClockPing::decode(m.body);
                ClockPong r;
                r.ping_id = p.ping_id;
                r.t1 = p.t1;
                r.t2 = now;
                r.t3 = now_us();
                queue_ctrl(MsgType::ClockPong, r.encode(), false);
                break;
            }
            case MsgType::ClockPong: {
                auto p = ClockPong::decode(m.body);
                auto it = pings_.find(p.ping_id);
                if (it != pings_.end()) {
                    std::lock_guard<std::mutex> lk(mu_);
                    clock_.add(p.t1, p.t2, p.t3, now);
                    std::lock_guard<std::mutex> lk2(ctrl_mu_);
                    ctrl_.set_rtt_us(clock_.srtt());
                    pings_.erase(it);
                }
                break;
            }
            case MsgType::FrameTiming:
                if (cb_.on_frame_timing) cb_.on_frame_timing(FrameTiming::decode(m.body));
                break;
            case MsgType::HostStats:
                if (cb_.on_host_stats) cb_.on_host_stats(HostStats::decode(m.body));
                break;
            case MsgType::Rumble:
                if (cb_.on_rumble) cb_.on_rumble(Rumble::decode(m.body));
                break;
            case MsgType::Bye:
                set_state(State::Closed, "host ended the session (" +
                                             std::to_string(m.body.empty() ? 0 : m.body[0]) + ")");
                stop_ = true;
                break;
            default:
                break;
        }
    }
}

void ClientSession::handle_packet(const uint8_t* p, size_t n, uint64_t now) {
    auto h = OuterHeader::decode(p, n);
    if (!h || h->version != kWireVersion) return;
    if (!is_encrypted(h->type)) {
        if (h->type == PacketType::HostHello) return;  // duplicate
        return;
    }
    if (h->session_id != keys_.session_id) return;
    uint8_t pt[2048];
    if (n - kAeadOverhead > sizeof pt) return;
    long len = rx_.open(*h, p, n, pt);
    if (len < 0) {
        ++auth_fail_;
        return;
    }
    if (!replay_.check_and_mark(h->seq)) return;
    last_rx_ = now;
    {
        std::lock_guard<std::mutex> lk(mu_);
        loss_.on_seq(h->seq);
    }
    switch (h->type) {
        case PacketType::Video:
            if (state_ != State::Streaming) set_state(State::Streaming, "video");
            reasm_->on_packet(*h, pt, size_t(len), now);
            break;
        case PacketType::Audio:
            if (cb_.on_audio)
                if (auto a = AudioPacket::decode(pt, size_t(len))) cb_.on_audio(*a, now);
            break;
        case PacketType::Control: {
            std::vector<ControlMsg> msgs;
            if (parse_control_payload(pt, size_t(len), msgs)) handle_control(std::move(msgs), now);
            break;
        }
        default:
            break;
    }
}

ClientSession::State ClientSession::run() {
    UdpOptions uo;
    uo.dscp = dscp::kControl;
    std::string err;
    sock_ = make_posix_udp(uo, &err);
    if (!sock_) {
        set_state(State::Failed, err);
        return state_;
    }
    if (o_.separate_input_socket) {
        UdpOptions io;
        io.dscp = dscp::kInput;
        io.rcvbuf = io.sndbuf = 256 << 10;
        input_sock_ = make_posix_udp(io);
    }
    if (!handshake()) return state_;
    start_us_ = now_us();
    queue_ctrl(MsgType::ClientCaps, o_.caps.encode(), true);

    uint8_t buf[2048];
    uint64_t next_ping = 0, next_loss = 0, next_stats = 0, next_keepalive = 0;
    last_rx_ = now_us();
    while (!stop_) {
        SockAddr from;
        long n = sock_->recv_from(buf, sizeof buf, from, 1);
        uint64_t now = now_us();
        if (n > 0) {
            handle_packet(buf, size_t(n), now);
            // Drain everything that is already queued before doing periodic work.
            for (int i = 0; i < 256; ++i) {
                n = sock_->recv_from(buf, sizeof buf, from, 0);
                if (n <= 0) break;
                handle_packet(buf, size_t(n), now_us());
            }
            now = now_us();
        }
        reasm_->poll(now);
        {
            std::lock_guard<std::mutex> lk(mu_);
            vstats_ = reasm_->stats();
            newest_valid_ = reasm_->current_ack().newest_valid;
        }
        if (now >= next_ping) {
            ClockPing p;
            p.ping_id = ++ping_id_;
            p.t1 = now;
            pings_[p.ping_id] = now;
            if (pings_.size() > 64) pings_.erase(pings_.begin());
            queue_ctrl(MsgType::ClockPing, p.encode(), false);
            next_ping = now + (now - start_us_ < 1'000'000 ? 20000 : 50000);
        }
        if (now >= next_loss) {
            LossReport l;
            {
                std::lock_guard<std::mutex> lk(mu_);
                // Seqs up to the highest seen one report ago (>= 100 ms) are final now.
                loss_.finalize(loss_fin_upto_);
                loss_fin_upto_ = loss_.highest + 1;
                l.highest_seq = loss_.highest;
                l.rx_total = loss_.rx;
                l.lost_total = loss_.lost();
                l.reordered_total = loss_.reordered;
                l.max_burst = loss_.max_burst;
                loss_.max_burst = 0;
                l.frames_lost_total = uint32_t(vstats_.frames_lost);
                l.frames_fec_recovered_total = uint32_t(vstats_.frames_fec_recovered);
            }
            l.interval_ms = 100;
            queue_ctrl(MsgType::LossReport, l.encode(), false);
            next_loss = now + 100000;
        }
        if (now >= next_stats) {
            if (cb_.client_stats) queue_ctrl(MsgType::ClientStats, cb_.client_stats().encode(), false);
            next_stats = now + 1'000'000;
        }
        // Input: repeat the last change once ~1 ms later; keepalive 8 ms while active, 100 ms idle.
        {
            std::vector<uint8_t> repeat;
            bool keep = false;
            {
                std::lock_guard<std::mutex> lk(mu_);
                if (input_repeat_at_ && now >= input_repeat_at_) {
                    repeat = last_input_;
                    input_repeat_at_ = 0;
                    last_input_sent_ = now;
                } else if (last_input_sent_ &&
                           now - last_input_sent_ > (input_.any_non_neutral() ? 8000u : 100000u)) {
                    repeat = input_.keepalive();
                    keep = true;
                    last_input_sent_ = now;
                }
            }
            if (!repeat.empty() && (repeat.size() > 1 || !keep))
                send_encrypted(PacketType::Input, repeat.data(), repeat.size(), true);
        }
        if (now >= next_keepalive) {
            queue_ctrl(MsgType::Keepalive, {}, false);
            next_keepalive = now + 100000;
        }
        flush_control(now);
        bool failed;
        {
            std::lock_guard<std::mutex> lk(ctrl_mu_);
            failed = ctrl_.failed();
        }
        if (failed) {
            set_state(State::Failed, "control channel lost");
            break;
        }
        if (now - last_rx_ > 3'000'000) {
            set_state(State::Failed, "host silent for 3 s");
            break;
        }
    }
    if (state_ != State::Failed && state_ != State::Closed) {
        // Polite goodbye (best effort, repeated).
        std::vector<uint8_t> b{uint8_t(ByeReason::User)};
        for (int i = 0; i < 3; ++i) {
            queue_ctrl(MsgType::Bye, b, false);
            flush_control(now_us());
        }
        set_state(State::Closed, "stopped");
    }
    return state_;
}

void ClientSession::send_input_payload(const std::vector<uint8_t>& payload) {
    {
        std::lock_guard<std::mutex> lk(mu_);
        last_input_ = payload;
        input_repeat_at_ = now_us() + 1000;
        last_input_sent_ = now_us();
    }
    send_encrypted(PacketType::Input, payload.data(), payload.size(), true);
}

void ClientSession::send_gamepad(uint8_t index, const GamepadState& s) {
    std::vector<uint8_t> p;
    {
        std::lock_guard<std::mutex> lk(mu_);
        p = input_.update(InputKind::Gamepad, index, encode_gamepad(s), ts32(now_us()));
    }
    send_input_payload(p);
}
void ClientSession::send_mouse(const MouseState& s) {
    std::vector<uint8_t> p;
    {
        std::lock_guard<std::mutex> lk(mu_);
        p = input_.update(InputKind::Mouse, 0, encode_mouse(s), ts32(now_us()));
    }
    send_input_payload(p);
}
void ClientSession::send_keyboard(const KeyboardState& s) {
    std::vector<uint8_t> p;
    {
        std::lock_guard<std::mutex> lk(mu_);
        p = input_.update(InputKind::Keyboard, 0, encode_keyboard(s), ts32(now_us()));
    }
    send_input_payload(p);
}
void ClientSession::send_touch(const TouchState& s) {
    std::vector<uint8_t> p;
    {
        std::lock_guard<std::mutex> lk(mu_);
        p = input_.update(InputKind::Touch, 0, encode_touch(s), ts32(now_us()));
    }
    send_input_payload(p);
}

void ClientSession::request_idr() {
    std::vector<uint8_t> b;
    Writer w(b);
    {
        std::lock_guard<std::mutex> lk(mu_);
        w.u32(newest_valid_);
    }
    queue_ctrl(MsgType::RequestIdr, b, true);
}

void ClientSession::request_config(const StreamConfig& want) { queue_ctrl(MsgType::RequestConfig, want.encode(), true); }

void ClientSession::send_vsync_report(const VsyncReport& r) { queue_ctrl(MsgType::VsyncReport, r.encode(), false); }
void ClientSession::send_display_luminance(DisplayLuminance d) {
    d.seq = uint16_t(lum_seq_.fetch_add(1) + 1);
    queue_ctrl(MsgType::DisplayLuminance, d.encode(), true);
}

ReassemblerStats ClientSession::video_stats() const {
    std::lock_guard<std::mutex> lk(mu_);
    return vstats_;
}
double ClientSession::clock_offset_us() const {
    std::lock_guard<std::mutex> lk(mu_);
    return clock_.valid() ? clock_.offset_at(now_us()) : 0.0;
}
double ClientSession::rtt_us() const {
    std::lock_guard<std::mutex> lk(mu_);
    return clock_.srtt();
}
uint32_t ClientSession::lost_packets() const {
    std::lock_guard<std::mutex> lk(mu_);
    return loss_.lost();
}
StreamConfig ClientSession::config() const {
    std::lock_guard<std::mutex> lk(mu_);
    return cfg_;
}

}  // namespace swag
