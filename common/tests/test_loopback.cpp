// In-process loopback of the whole media path with simulated loss, jitter and a bottleneck (no tc needed):
// packetiser -> AEAD -> lossy link -> AEAD open -> replay window -> reassembler -> ACK / train / NACK back ->
// congestion control, NACK repair and ACK-based reference selection on the "host".
#include <cstring>
#include <map>
#include <queue>
#include <random>

#include "swag/congestion.h"
#include "swag/crypto.h"
#include "swag/stats.h"
#include "swag/video.h"
#include "test.h"

using namespace swag;

namespace {

struct Event {
    double t;
    int kind;  // 0 = packet to client, 1 = feedback to host
    std::vector<uint8_t> data;
    uint64_t order = 0;
    bool operator>(const Event& o) const { return t != o.t ? t > o.t : order > o.order; }
};

struct SimResult {
    int frames_sent = 0, frames_shown = 0, corrupt = 0, idr = 0, nack_repairs = 0, fec_frames = 0;
    double loss_rate = 0;
    Percentiles lat;  // capture -> frame complete, us
    uint32_t final_kbps = 0;
};

SimResult simulate(double loss, double burst_len, double jitter_us, double link_bps, int seconds,
                   uint32_t seed) {
    SimResult res;
    std::mt19937 rng(seed);
    std::uniform_real_distribution<double> U(0, 1);
    Key32 k1 = random_array<32>(), k2 = random_array<32>();
    Cipher c = aes_gcm_available() ? Cipher::Aes256Gcm : Cipher::ChaCha20Poly1305;
    Aead host_tx(c, k1), client_rx(c, k1), client_tx(c, k2), host_rx(c, k2);
    ReplayWindow client_replay, host_replay;

    VideoPacketizer pk(1472);
    CcConfig cc_cfg;
    cc_cfg.start_kbps = 60000;
    cc_cfg.max_kbps = 120000;
    SftCc cc(cc_cfg);
    std::priority_queue<Event, std::vector<Event>, std::greater<Event>> q;
    double link_busy = 0, last_arrival = 0;
    uint64_t order = 0;
    bool bad_state = false;  // Gilbert-Elliott
    double last_send_t = 0;
    uint32_t host_seq = 0, client_seq = 0;
    int sent_pkts = 0, lost_pkts = 0;

    auto host_send = [&](double t, const uint8_t* p, size_t n, PacketType type, uint16_t flags = 0) {
        OuterHeader h;
        h.type = type;
        h.flags = flags;
        h.session_id = 1;
        h.seq = host_seq++;
        h.send_ts = uint32_t(t);
        std::vector<uint8_t> pkt(n + kAeadOverhead);
        host_tx.seal(h, p, n, pkt.data());
        ++sent_pkts;
        // Loss: Gilbert-Elliott with mean burst length burst_len and average loss `loss`.
        double p_bg = loss / (burst_len * (1 - loss) + 1e-12), p_gb = 1.0 / burst_len;
        // Bursts are interference episodes in time: after 1 ms without traffic the channel is good again.
        if (t - last_send_t > 1000) bad_state = false;
        last_send_t = t;
        if (bad_state) bad_state = U(rng) > p_gb;
        else bad_state = U(rng) < p_bg;
        if (bad_state) {
            ++lost_pkts;
            return;
        }
        double start = std::max(t, link_busy);
        link_busy = start + double(pkt.size() + 28) * 8 / link_bps * 1e6;
        // Jitter without reordering (the Wi-Fi block-ack reorder buffer delivers in order).
        last_arrival = std::max(last_arrival, link_busy + 1500 + U(rng) * jitter_us);
        q.push({last_arrival, 0, std::move(pkt), ++order});
    };
    auto client_send = [&](double t, const std::vector<uint8_t>& ctrl) {
        OuterHeader h;
        h.type = PacketType::Control;
        h.session_id = 1;
        h.seq = client_seq++;
        h.send_ts = uint32_t(t);
        std::vector<uint8_t> pkt(ctrl.size() + kAeadOverhead);
        client_tx.seal(h, ctrl.data(), ctrl.size(), pkt.data());
        if (U(rng) < loss) return;  // uplink loss too
        q.push({t + 1500 + U(rng) * jitter_us, 1, std::move(pkt), ++order});
    };

    // Client side.
    std::map<uint32_t, std::vector<uint8_t>> truth;  // frame_id -> data
    std::map<uint32_t, double> capture_t;
    double now = 0;
    std::vector<uint8_t> pending_ctrl;
    VideoReassembler::Callbacks cbs;
    cbs.on_frame = [&](const CompletedFrame& f) {
        res.frames_shown++;
        auto it = truth.find(f.frame_id);
        if (it == truth.end() || it->second.size() != f.size || std::memcmp(it->second.data(), f.data, f.size))
            res.corrupt++;
        res.lat.add(now - capture_t[f.frame_id]);
    };
    cbs.on_ack = [&](const FrameAck& a) { append_control_msg(pending_ctrl, MsgType::FrameAck, false, 0, a.encode()); };
    cbs.on_train = [&](const TrainReport& t) {
        append_control_msg(pending_ctrl, MsgType::TrainReport, false, 0, t.encode());
    };
    cbs.on_nack = [&](const std::vector<NackEntry>& v) {
        append_control_msg(pending_ctrl, MsgType::Nack, false, 0, encode_nack(v));
    };
    VideoReassembler reasm(cbs);

    // Host side state.
    std::map<uint32_t, std::vector<PacketizedStripe>> sent;  // repair buffer
    bool have_ack = false;
    uint32_t newest_acked = 0;
    const double interval = 1e6 / 120;
    const int stripes = 4;
    int frame = 0;
    double next_frame = 0;
    const double end_t = seconds * 1e6;
    bool seen_any = false;
    uint32_t hi_seq = 0, first_seq = 0, rx_count = 0, burst = 0;
    double next_loss = 0;

    auto host_on_feedback = [&](double t, const std::vector<uint8_t>& pkt) {
        auto h = OuterHeader::decode(pkt.data(), pkt.size());
        uint8_t pt[2048];
        long n = host_rx.open(*h, pkt.data(), pkt.size(), pt);
        if (n < 0 || !host_replay.check_and_mark(h->seq)) return;
        std::vector<ControlMsg> msgs;
        parse_control_payload(pt, size_t(n), msgs);
        for (auto& m : msgs) {
            if (m.type == MsgType::FrameAck) {
                auto a = FrameAck::decode(m.body);
                if (!have_ack || newer32(a.newest_valid, newest_acked)) newest_acked = a.newest_valid;
                have_ack = true;
            } else if (m.type == MsgType::TrainReport) {
                cc.on_train(TrainReport::decode(m.body));
            } else if (m.type == MsgType::LossReport) {
                cc.on_loss(LossReport::decode(m.body));
            } else if (m.type == MsgType::Nack) {
                for (auto& e : decode_nack(m.body)) {
                    auto it = sent.find(e.frame_id);
                    if (it == sent.end() || e.stripe_id >= it->second.size()) continue;
                    auto& ps = it->second[e.stripe_id];
                    for (int i = 0; i < 64; ++i) {
                        if (!((e.missing >> i) & 1)) continue;
                        long idx = ps.find(e.block_id, uint8_t(i));
                        if (idx < 0) continue;
                        host_send(t, ps.payload(size_t(idx)), ps.payload_size, PacketType::Video, pflags::kRetransmit);
                        res.nack_repairs++;
                    }
                }
            }
        }
    };

    while (now < end_t) {
        double t_evt = q.empty() ? 1e18 : q.top().t;
        double t_poll = now + 500;
        double t_next = std::min({t_evt, next_frame, t_poll});
        now = t_next;
        if (t_next == next_frame) {
            // Encode a frame: size from the CC target; ACK-based reference.
            uint32_t fid = uint32_t(++frame);
            uint16_t ref = 0;
            if (have_ack && diff32(fid, newest_acked) <= 32) ref = uint16_t(fid - newest_acked);
            if (ref == 0) res.idr++;
            size_t bytes = size_t(cc.target_kbps() * 1000.0 / 8 / 120);
            if (ref == 0) bytes *= 4;
            std::vector<uint8_t> data(bytes);
            for (auto& b : data) b = uint8_t(rng());
            truth[fid] = data;
            capture_t[fid] = now;
            pk.policy().ratio = cc.fec_ratio();
            pk.policy().min_parity = cc.min_parity();
            auto& vec = sent[fid];
            vec.resize(stripes);
            size_t off = 0;
            double t_send = now + 300;  // first stripe after 0.3 ms of "encode"
            double pace = double(cc.pacing_bps());
            for (int s = 0; s < stripes; ++s) {
                size_t len = bytes / stripes + (s == stripes - 1 ? bytes % stripes : 0);
                StripeMeta m;
                m.frame_id = fid;
                m.stripe_id = uint8_t(s);
                m.stripe_count = stripes;
                m.ref_delta = ref;
                m.capture_ts = uint32_t(now);
                if (s == stripes - 1) m.vflags |= vflags::kLastStripe;
                pk.packetize(m, data.data() + off, len, vec[size_t(s)]);
                off += len;
                for (size_t i = 0; i < vec[size_t(s)].count; ++i) {
                    host_send(t_send, vec[size_t(s)].payload(i), vec[size_t(s)].payload_size, PacketType::Video);
                    t_send += 1500 * 8 / pace * 1e6;
                }
            }
            res.frames_sent++;
            if (sent.size() > 8) sent.erase(sent.begin());
            next_frame += interval;
        } else if (t_next == t_evt) {
            Event e = q.top();
            q.pop();
            if (e.kind == 0) {
                auto h = OuterHeader::decode(e.data.data(), e.data.size());
                uint8_t pt[2048];
                long n = client_rx.open(*h, e.data.data(), e.data.size(), pt);
                if (n >= 0 && client_replay.check_and_mark(h->seq)) {
                    if (!seen_any || newer32(h->seq, hi_seq)) {
                        if (seen_any && h->seq - hi_seq > 1) burst = std::max<uint32_t>(burst, h->seq - hi_seq - 1);
                        hi_seq = h->seq;
                    }
                    if (!seen_any) first_seq = h->seq;
                    seen_any = true;
                    ++rx_count;
                    reasm.on_packet(*h, pt, size_t(n), uint64_t(now));
                }
            } else {
                host_on_feedback(now, e.data);
            }
        }
        reasm.poll(uint64_t(now));
        if (seen_any && now >= next_loss) {
            LossReport l;
            l.highest_seq = hi_seq;
            l.rx_total = rx_count;
            l.lost_total = (hi_seq - first_seq + 1) - rx_count;
            l.max_burst = uint16_t(burst);
            burst = 0;
            append_control_msg(pending_ctrl, MsgType::LossReport, false, 0, l.encode());
            next_loss = now + 100000;
        }
        if (!pending_ctrl.empty()) {
            client_send(now, pending_ctrl);
            pending_ctrl.clear();
        }
    }
    res.fec_frames = int(reasm.stats().frames_fec_recovered);
    res.loss_rate = double(lost_pkts) / std::max(1, sent_pkts);
    res.final_kbps = cc.target_kbps();
    std::printf("  cc actions: hold %llu inc %llu dec %llu congested %llu\n",
                (unsigned long long)cc.action_count(SftCc::Action::Hold),
                (unsigned long long)cc.action_count(SftCc::Action::Increase),
                (unsigned long long)cc.action_count(SftCc::Action::Decrease),
                (unsigned long long)cc.action_count(SftCc::Action::Congested));
    return res;
}

void print(const char* name, const SimResult& r) {
    std::printf("  %-28s loss %.2f%%: shown %d/%d (%.2f%%), corrupt %d, IDR %d, FEC-fixed %d, NACK %d, "
                "lat p50 %.2f ms p99 %.2f ms, rate %u kbit/s\n",
                name, r.loss_rate * 100, r.frames_shown, r.frames_sent, 100.0 * r.frames_shown / r.frames_sent,
                r.corrupt, r.idr, r.fec_frames, r.nack_repairs, r.lat.pct(0.5) / 1000, r.lat.pct(0.99) / 1000,
                r.final_kbps);
}

}  // namespace

TEST(loopback_clean_link) {
    auto r = simulate(0.0, 1, 200, 600e6, 3, 1);
    print("clean 600 Mbit/s", r);
    CHECK(r.corrupt == 0);
    CHECK(r.idr == 1);
    CHECK(r.frames_shown >= r.frames_sent - 2);
}

TEST(loopback_1pct_random_loss) {
    auto r = simulate(0.01, 1, 500, 600e6, 5, 2);
    print("1% random, 0.5 ms jitter", r);
    CHECK(r.corrupt == 0);
    CHECK(r.idr == 1);
    CHECK(r.frames_shown >= int(0.995 * r.frames_sent));
}

TEST(loopback_bursty_loss) {
    auto r = simulate(0.02, 6, 1000, 400e6, 5, 3);
    print("2% bursts of ~6, 1 ms jitter", r);
    CHECK(r.corrupt == 0);
    CHECK(r.idr <= 2);
    CHECK(r.frames_shown >= int(0.97 * r.frames_sent));
}
