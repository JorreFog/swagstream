// swag-fakehost: device-local protocol host for client integration tests (see CMakeLists.txt).
// usage: swag-fakehost <clip.hevc> <state-dir> [fps=120] [marker-on-clip.hevc]
//   With a marker-on clip: <clip> is the "marker off" variant; when pad 15's A button changes (latency harness,
//   docs/design/BOARD.md contract) the host switches to the matching clip at its IDR on the next frame.
//   Pad 0 A press -> 120 ms RUMBLE back (tests the client's rumble path).
//   Pairing: prints the PIN on stdout. Pairs are kept in <state-dir>/pairs (client_id hex + key hex per line).
#include <poll.h>
#include <unistd.h>

#include <chrono>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <map>
#include <string>
#include <thread>
#include <vector>

#include "swag/control.h"
#include "swag/crypto.h"
#include "swag/input.h"
#include "swag/net.h"
#include "swag/protocol.h"
#include "swag/video.h"

using namespace swag;

static uint64_t now_us() {
    timespec ts{};
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return uint64_t(ts.tv_sec) * 1000000 + ts.tv_nsec / 1000;
}

// Split an Annex-B HEVC stream into access units at AUD NALs (type 35).
static std::vector<std::vector<uint8_t>> split_aus(const std::vector<uint8_t>& b, std::vector<bool>& key) {
    std::vector<size_t> starts;
    for (size_t i = 0; i + 4 < b.size(); ++i) {
        if (b[i] == 0 && b[i + 1] == 0 && b[i + 2] == 1) {
            const int t = (b[i + 3] >> 1) & 0x3f;
            if (t == 35) starts.push_back(i > 0 && b[i - 1] == 0 ? i - 1 : i);
            i += 2;
        }
    }
    std::vector<std::vector<uint8_t>> aus;
    for (size_t k = 0; k < starts.size(); ++k) {
        const size_t e = k + 1 < starts.size() ? starts[k + 1] : b.size();
        aus.emplace_back(b.begin() + long(starts[k]), b.begin() + long(e));
        bool idr = false;
        auto& a = aus.back();
        for (size_t i = 0; i + 4 < a.size(); ++i)
            if (a[i] == 0 && a[i + 1] == 0 && a[i + 2] == 1) {
                const int t = (a[i + 3] >> 1) & 0x3f;
                if (t == 19 || t == 20 || t == 32) idr = true;
            }
        key.push_back(idr);
    }
    return aus;
}

int main(int argc, char** argv) {
    if (argc < 3) { std::fprintf(stderr, "usage: %s clip.hevc state-dir [fps]\n", argv[0]); return 2; }
    const int fps = argc > 3 ? std::atoi(argv[3]) : 120;
    const std::string pairs_path = std::string(argv[2]) + "/pairs";
    crypto_init();
    std::ifstream f(argv[1], std::ios::binary);
    std::vector<uint8_t> clip((std::istreambuf_iterator<char>(f)), {});
    std::vector<bool> keyf, keyf_on;
    auto aus_off = split_aus(clip, keyf);
    std::vector<std::vector<uint8_t>> aus_on;
    if (argc > 4) {
        std::ifstream f2(argv[4], std::ios::binary);
        std::vector<uint8_t> c2((std::istreambuf_iterator<char>(f2)), {});
        aus_on = split_aus(c2, keyf_on);
        std::printf("marker-on clip: %zu AUs\n", aus_on.size());
    }
    bool marker = false, marker_changed = false;
    auto& aus = aus_off;
    std::printf("clip: %zu AUs, %zu bytes, first key=%d\n", aus_off.size(), clip.size(), aus_off.empty() ? -1 : int(keyf[0]));
    if (aus_off.empty()) return 1;

    std::map<std::string, Key32> pairs;
    {
        std::ifstream pf(pairs_path);
        std::string cid, key;
        while (pf >> cid >> key) { Key32 k; from_hex(key, k.data(), 32); pairs[cid] = k; }
    }
    const Id16 host_id = random_array<16>();
    UdpOptions uo; uo.bind_port = 9900; uo.dscp = dscp::kVideo;
    auto sock = make_posix_udp(uo);
    UdpOptions du; du.bind_port = 9901; du.broadcast = true; du.reuse_addr = true;
    auto disc = make_posix_udp(du);
    if (!sock) { std::fprintf(stderr, "bind 9900 failed\n"); return 1; }

    std::optional<PairingHostState> pairing;
    SockAddr client;
    bool have_session = false, streaming = false;
    uint32_t session_id = 0, seq = 1;
    Aead tx, rx;
    ReplayWindow replay;
    ControlChannel ctrl;
    VideoPacketizer pk(1472);
    PacketizedStripe ps;
    uint32_t frame_id = 0;
    size_t au = 0;
    uint64_t next_frame = 0, last_rx = 0, inputs = 0, input_pkts = 0, last_print = now_us();
    std::vector<Rumble> rumble_q;
    StreamConfig cur_cfg;
    InputApplier applier([&](const InputRecord& r) {
        ++inputs;
        if (r.kind == InputKind::Gamepad) {
            auto g = decode_gamepad(r.body);
            if (r.index == 15 && !aus_on.empty()) {
                const bool a = g.buttons & 1;
                if (a != marker) { marker = a; marker_changed = true; }
            }
            if (r.index == 0 && (g.buttons & 1)) {
                Rumble ru; ru.pad_index = 0; ru.low = 30000; ru.high = 30000; ru.duration_ms = 120;
                rumble_q.push_back(ru);
            }
            std::printf("input pad%u seq %u buttons %08x lx %d ly %d lt %u rt %u age_us %d\n", r.index, r.input_seq,
                        g.buttons, g.lx, g.ly, g.lt, g.rt, int32_t(uint32_t(now_us()) - r.client_ts));
        }
    });
    std::string client_name = "?";
    std::string client_hex;

    auto send_plain = [&](PacketType t, const std::vector<uint8_t>& body) {
        OuterHeader h; h.type = t; h.send_ts = uint32_t(now_us());
        std::vector<uint8_t> p(kOuterHeaderSize + body.size());
        h.encode(p.data());
        std::memcpy(p.data() + kOuterHeaderSize, body.data(), body.size());
        sock->send_to(p.data(), p.size(), client);
    };
    auto send_enc = [&](PacketType t, const uint8_t* p, size_t n) {
        uint8_t out[2048];
        OuterHeader h; h.type = t; h.session_id = session_id; h.seq = seq++; h.send_ts = uint32_t(now_us());
        size_t len = tx.seal(h, p, n, out);
        sock->send_to(out, len, client);
    };

    uint8_t buf[2048], pt[2048];
    for (;;) {
        // discovery
        if (disc) {
            SockAddr from;
            long n = disc->recv_from(buf, sizeof buf, from, 0);
            if (n > 0) if (auto pr = DiscoveryProbe::decode(buf, size_t(n))) {
                DiscoveryAnnounce a; a.host_id = host_id; a.name = "swag-fakehost";
                a.paired = pairs.count(to_hex(pr->client_id.data(), 16));
                auto b = a.encode();
                disc->send_to(b.data(), b.size(), from);
            }
        }
        const uint64_t now = now_us();
        int wait_ms = streaming ? 0 : 5;
        SockAddr from;
        long n = sock->recv_from(buf, sizeof buf, from, wait_ms);
        while (n > 0) {
            auto h = OuterHeader::decode(buf, size_t(n));
            if (h) {
                const uint8_t* body = buf + kOuterHeaderSize;
                const size_t bn = size_t(n) - kOuterHeaderSize;
                switch (h->type) {
                    case PacketType::PairStart: {
                        client = from;
                        if (!pairing) {
                            std::string pin = make_pin();
                            pairing = pair_host_begin(body, bn, host_id, "swag-fakehost", pin);
                            std::printf("PIN %s\n", pin.c_str());
                            std::fflush(stdout);
                        }
                        if (pairing) send_plain(PacketType::PairChallenge, pairing->challenge_body);
                        break;
                    }
                    case PacketType::PairResponse: {
                        if (!pairing) break;
                        if (auto r = pair_host_finish(*pairing, body, bn)) {
                            send_plain(PacketType::PairConfirm, std::vector<uint8_t>(r->conf_h.begin(), r->conf_h.end()));
                            const std::string cid = to_hex(pairing->start.client_id.data(), 16);
                            pairs[cid] = r->pair_key;
                            std::ofstream pf(pairs_path, std::ios::app);
                            pf << cid << " " << to_hex(r->pair_key.data(), 32) << "\n";
                            std::printf("PAIRED %s (%s)\n", cid.c_str(), pairing->start.name.c_str());
                        } else {
                            send_plain(PacketType::PairFail, {1});
                            std::printf("PAIR FAIL wrong pin\n");
                        }
                        pairing.reset();
                        std::fflush(stdout);
                        break;
                    }
                    case PacketType::ClientHello: {
                        Reader r(body, bn);
                        auto ch = ClientHello::decode(r);
                        if (!ch) break;
                        const std::string cid = to_hex(ch->client_id.data(), 16);
                        auto it = pairs.find(cid);
                        client = from;
                        if (it == pairs.end()) { send_plain(PacketType::HelloReject, {1}); break; }
                        session_id = random_u32() | 1;
                        auto hh = host_make_host_hello(buf, size_t(n), it->second, host_id, session_id);
                        if (!hh) { send_plain(PacketType::HelloReject, {2}); break; }
                        sock->send_to(hh->reply_packet.data(), hh->reply_packet.size(), client);
                        tx = Aead(hh->keys.cipher, hh->keys.h2c);
                        rx = Aead(hh->keys.cipher, hh->keys.c2h);
                        replay = ReplayWindow();
                        ctrl = ControlChannel();
                        applier.reset();
                        have_session = true; streaming = false; seq = 1; frame_id = 0; au = 0; last_rx = now;
                        client_hex = cid;
                        std::printf("SESSION %08x with %s\n", session_id, cid.c_str());
                        std::fflush(stdout);
                        break;
                    }
                    default: {
                        if (!have_session || h->session_id != session_id) break;
                        long pl = rx.open(*h, buf, size_t(n), pt);
                        if (pl < 0 || !replay.check_and_mark(h->seq)) break;
                        last_rx = now;
                        client = from;
                        if (h->type == PacketType::Input) { ++input_pkts; applier.on_payload(pt, size_t(pl)); break; }
                        if (h->type != PacketType::Control) break;
                        std::vector<ControlMsg> msgs;
                        if (!parse_control_payload(pt, size_t(pl), msgs)) break;
                        for (auto& m : ctrl.on_receive(std::move(msgs))) {
                            if (m.type == MsgType::ClientCaps) {
                                ClientCaps c = ClientCaps::decode(m.body);
                                std::printf("CAPS %ux%u @%u mHz codecs %x want %ux%u hdr %x max %u nits min %u mnits\n",
                                            c.display_w, c.display_h, c.refresh_mhz, c.codec_mask, c.want_w, c.want_h,
                                            c.hdr, c.panel_max_nits, c.panel_min_millinits);
                                StreamConfig& sc = cur_cfg;
                                sc.codec = Codec::Hevc; sc.bit_depth = 10; sc.width = 1920; sc.height = 1080;
                                sc.fps_mhz = uint32_t(fps) * 1000; sc.bitrate_kbps = 40000;
                                sc.audio_codec = 0;
                                ctrl.queue(MsgType::StreamConfig, sc.encode(), true);
                            } else if (m.type == MsgType::RequestConfig) {
                                StreamConfig rc = StreamConfig::decode(m.body);
                                std::printf("REQUEST_CONFIG transfer %u primaries %u\n", rc.transfer, rc.colour_primaries);
                                if (rc.transfer) {
                                    cur_cfg.config_id++;
                                    cur_cfg.transfer = rc.transfer; cur_cfg.colour_primaries = rc.colour_primaries;
                                    cur_cfg.matrix = rc.matrix;
                                    ctrl.queue(MsgType::StreamConfig, cur_cfg.encode(), true);
                                    au = 0;   // next frame = IDR of the clip, with the new config_id
                                }
                            } else if (m.type == MsgType::Start) {
                                streaming = true; next_frame = now; au = 0;
                                std::printf("START\n");
                            } else if (m.type == MsgType::Bye) {
                                std::printf("BYE\n"); have_session = streaming = false;
                            } else if (m.type == MsgType::ClockPing) {
                                ClockPing p = ClockPing::decode(m.body);
                                ClockPong po; po.ping_id = p.ping_id; po.t1 = p.t1; po.t2 = now; po.t3 = now_us();
                                ctrl.queue(MsgType::ClockPong, po.encode(), false);
                            } else if (m.type == MsgType::RequestIdr) {
                                au = 0;   // restart the clip at its IDR
                            }
                        }
                        std::fflush(stdout);
                    }
                }
            }
            n = sock->recv_from(buf, sizeof buf, from, 0);
        }
        if (have_session) {
            for (auto& r : rumble_q) ctrl.queue(MsgType::Rumble, r.encode(), false);
            rumble_q.clear();
            for (auto& p : ctrl.collect(now_us(), 1400)) send_enc(PacketType::Control, p.data(), p.size());
            if (last_rx && now - last_rx > 3'000'000) { std::printf("TIMEOUT\n"); have_session = streaming = false; last_rx = 0; }
        }
        if (streaming && now >= next_frame) {
            if (marker_changed) { marker_changed = false; au = 0; }
            const auto& cur = (marker && !aus_on.empty()) ? aus_on : aus_off;
            const auto& curk = (marker && !aus_on.empty()) ? keyf_on : keyf;
            if (au >= cur.size()) au = 0;
            StripeMeta m;
            m.config_id = cur_cfg.config_id;
            m.frame_id = ++frame_id;
            m.capture_ts = uint32_t(now);
            const bool key = curk[au];
            m.vflags = vflags::kLastStripe | (key ? vflags::kKeyframe | vflags::kParamSets : 0);
            m.ref_delta = key ? 0 : 1;
            pk.packetize(m, cur[au].data(), cur[au].size(), ps);
            for (size_t i = 0; i < ps.count; ++i) send_enc(PacketType::Video, ps.payload(i), ps.payload_size);
            au = (au + 1) % cur.size();
            next_frame += 1'000'000 / uint64_t(fps);
            if (now > next_frame + 50'000) next_frame = now;
        }
        if (now - last_print > 2'000'000) {
            last_print = now;
            if (have_session) std::printf("stat frames %u input_pkts %llu input_records %llu\n", frame_id,
                                          (unsigned long long)input_pkts, (unsigned long long)inputs);
            std::fflush(stdout);
        }
        if (streaming) {
            const uint64_t t = now_us();
            if (next_frame > t + 300) std::this_thread::sleep_for(std::chrono::microseconds(std::min<uint64_t>(next_frame - t - 200, 1000)));
        }
    }
}
