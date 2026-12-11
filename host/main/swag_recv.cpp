// swag-recv: PC test client. Discovers, pairs, receives + decrypts + reassembles the stream, writes the
// elementary stream to a file and prints / logs stats. Uses the same swag::ClientSession as the Android app.
//
//   swag-recv discover
//   swag-recv pair HOST [--pin NNNNNN]
//   swag-recv stream HOST [--seconds N] [--out file.hevc] [--csv frames.csv] [--bitrate KBPS]
//                         [--pad-test] [--no-nack] [--size WxH] [--fps N]
//                         [--hdr] [--nits PEAK,AVG,MIN] [--hdr-pref auto|on|off] [--toggle-hdr-at S1,S2,...] [--lum-sweep S]
//                         [--toggle-via-request]  (toggle with REQUEST_CONFIG instead of re-sent CLIENT_CAPS)
//   --hdr advertises an HDR10/HLG display (default the Odin 2 panel: 420/210/0.323 nits, P3).
//   --out FILE dumps the elementary stream of config 1 to FILE; later configs (mid-session switches) go to
//   FILE.cfgN.<ext>; every config is logged to FILE.configs.txt (colour fields, mastering, CLL) for test scripts.
#include <sys/stat.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <chrono>
#include <cinttypes>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <iostream>
#include <deque>
#include <map>
#include <mutex>
#include <sstream>
#include <string>
#include <thread>

#include "../session/source.h"
#include "swag/client_session.h"
#include "swag/stats.h"

using namespace swag;

static std::string cfg_dir() {
    const char* x = std::getenv("XDG_CONFIG_HOME");
    std::string base = x && *x ? x : std::string(std::getenv("HOME") ? std::getenv("HOME") : ".") + "/.config";
    std::string d = base + "/swag-recv";
    mkdir(base.c_str(), 0700);
    mkdir(d.c_str(), 0700);
    return d;
}

static ClientIdentity load_identity() {
    ClientIdentity me;
    std::string p = cfg_dir() + "/identity";
    std::ifstream f(p);
    std::string hex;
    if (f >> hex && from_hex(hex, me.client_id.data(), 16)) {
        me.name = "swag-recv";
        return me;
    }
    random_bytes(me.client_id.data(), 16);
    std::ofstream o(p);
    o << to_hex(me.client_id.data(), 16) << "\n";
    chmod(p.c_str(), 0600);
    me.name = "swag-recv";
    return me;
}

static std::map<std::string, PairedHost> load_hosts() {
    std::map<std::string, PairedHost> m;
    std::ifstream f(cfg_dir() + "/hosts");
    std::string line;
    while (std::getline(f, line)) {
        std::istringstream is(line);
        std::string addr, id, key, name;
        if (!(is >> addr >> id >> key)) continue;
        std::getline(is, name);
        PairedHost h;
        if (!from_hex(id, h.host_id.data(), 16) || !from_hex(key, h.pair_key.data(), 32)) continue;
        h.name = name.empty() ? name : name.substr(1);
        m[addr] = h;
    }
    return m;
}

static void save_host(const std::string& addr, const PairedHost& h) {
    auto m = load_hosts();
    m[addr] = h;
    std::string p = cfg_dir() + "/hosts";
    std::ofstream o(p, std::ios::trunc);
    for (auto& [a, x] : m)
        o << a << " " << to_hex(x.host_id.data(), 16) << " " << to_hex(x.pair_key.data(), 32) << " " << x.name
          << "\n";
    chmod(p.c_str(), 0600);
}

static std::atomic<bool> g_stop{false};
static ClientSession* g_sess = nullptr;

int main(int argc, char** argv) {
    if (argc < 2) {
        std::fprintf(stderr, "usage: swag-recv discover | pair HOST [--pin N] | stream HOST [options]\n");
        return 2;
    }
    crypto_init();
    std::string cmd = argv[1];
    auto me = load_identity();

    if (cmd == "discover") {
        discover_hosts(me.client_id, 3000, [](const DiscoveryAnnounce& a, const SockAddr& from) {
            std::printf("%s  '%s'  id %s  port %u  %s\n", from.to_string().c_str(), a.name.c_str(),
                        to_hex(a.host_id.data(), 16).c_str(), a.media_port, a.paired ? "paired" : "not paired");
        });
        return 0;
    }
    if (argc < 3) return 2;
    std::string host = argv[2];
    uint16_t port = kDefaultMediaPort;
    if (auto c = host.rfind(':'); c != std::string::npos) {
        port = uint16_t(std::stoi(host.substr(c + 1)));
        host = host.substr(0, c);
    }
    SockAddr addr;
    if (!SockAddr::parse(host, port, addr)) {
        std::fprintf(stderr, "cannot resolve %s\n", host.c_str());
        return 1;
    }

    if (cmd == "pair") {
        std::string pin;
        for (int i = 3; i < argc; ++i)
            if (!std::strcmp(argv[i], "--pin") && i + 1 < argc) pin = argv[++i];
        std::string err;
        auto ph = pair_with_host(addr, me,
                                 [&] {
                                     if (!pin.empty()) return pin;
                                     std::fprintf(stderr, "PIN shown on the host: ");
                                     std::string s;
                                     std::getline(std::cin, s);
                                     return s;
                                 },
                                 &err);
        if (!ph) {
            std::fprintf(stderr, "pairing failed: %s\n", err.c_str());
            return 1;
        }
        save_host(host, *ph);
        std::printf("paired with '%s' (host id %s)\n", ph->name.c_str(), to_hex(ph->host_id.data(), 16).c_str());
        return 0;
    }
    if (cmd != "stream") return 2;

    double seconds = 0;
    std::string out_path, csv_path;
    uint32_t bitrate = 0, fps = 0, w = 0, h = 0;
    uint8_t pad_slot = 0;
    uint16_t hdr_target_white = 0, hdr_target_peak = 0;  // 15 = latency-harness marker slot
    double lum_sweep_at = -1;  // emulate a brightness-slider drag: 100 DISPLAY_LUMINANCE reports in 1 s
    int lum_sent = 0;
    bool pad_test = false, nack = true, hdr_caps = false, toggle_via_request = false;
    double vsync_hz = 0;  // > 0: emulate a display latch at this rate and send VSYNC_REPORT (phase alignment test)
    std::deque<int32_t> margins;
    uint64_t vsync_t0 = 0;
    Percentiles margin_all(1 << 20), margin_win(8192);
    double nits_peak = 420, nits_avg = 210, nits_min = 0.323;
    HdrPref hdr_pref = HdrPref::Auto;
    std::vector<double> toggles;
    for (int i = 3; i < argc; ++i) {
        std::string a = argv[i];
        auto next = [&]() { return std::string(i + 1 < argc ? argv[++i] : ""); };
        if (a == "--seconds") seconds = std::stod(next());
        else if (a == "--out") out_path = next();
        else if (a == "--csv") csv_path = next();
        else if (a == "--bitrate") bitrate = uint32_t(std::stoul(next()));
        else if (a == "--fps") fps = uint32_t(std::stoul(next()));
        else if (a == "--size") sscanf(next().c_str(), "%ux%u", &w, &h);
        else if (a == "--pad-test") pad_test = true;
        else if (a == "--pad-slot") pad_slot = uint8_t(std::stoi(next()));
        else if (a == "--no-nack") nack = false;
        else if (a == "--hdr") hdr_caps = true;
        else if (a == "--toggle-via-request") toggle_via_request = true;
        else if (a == "--lum-sweep") lum_sweep_at = std::stod(next());
        else if (a == "--hdr-target") {  // WHITE:PEAK PQ nits in CLIENT_CAPS (offset 60)
            unsigned wt = 0, pk = 0;
            std::sscanf(next().c_str(), "%u:%u", &wt, &pk);
            hdr_target_white = uint16_t(wt), hdr_target_peak = uint16_t(pk);
        }
        else if (a == "--vsync-sim") vsync_hz = std::stod(next());
        else if (a == "--nits") sscanf(next().c_str(), "%lf,%lf,%lf", &nits_peak, &nits_avg, &nits_min);
        else if (a == "--hdr-pref") {
            std::string v = next();
            hdr_pref = v == "on" ? HdrPref::On : v == "off" ? HdrPref::Off : HdrPref::Auto;
        } else if (a == "--toggle-hdr-at") {
            std::stringstream ss(next());
            std::string t;
            while (std::getline(ss, t, ',')) toggles.push_back(std::stod(t));
        }
    }
    auto hosts = load_hosts();
    if (!hosts.count(host)) {
        std::fprintf(stderr, "not paired with %s: run `swag-recv pair %s` first\n", host.c_str(), host.c_str());
        return 1;
    }

    FILE* out = out_path.empty() ? nullptr : std::fopen(out_path.c_str(), "wb");
    FILE* cfg_log = out_path.empty() ? nullptr : std::fopen((out_path + ".configs.txt").c_str(), "w");
    uint8_t out_cfg = 1;
    auto out_name = [&](uint8_t id) {
        if (id <= 1) return out_path;
        auto dot = out_path.rfind('.');
        std::string suf = ".cfg" + std::to_string(id);
        return dot == std::string::npos || out_path.find('/', dot) != std::string::npos
                   ? out_path + suf
                   : out_path.substr(0, dot) + suf + out_path.substr(dot);
    };
    FILE* csv = csv_path.empty() ? nullptr : std::fopen(csv_path.c_str(), "w");
    if (csv)
        std::fprintf(csv, "frame_id,bytes,keyframe,ref_delta,capture_host_us,first_rx_us,last_rx_us,complete_us,"
                          "clock_offset_us,capture_to_complete_us,net_spread_us,synthetic_ok\n");

    std::mutex mu;
    struct Window {
        uint64_t frames = 0, bytes = 0, synth_bad = 0, keyframes = 0;
        Percentiles lat{8192}, spread{8192};
    } win, total;
    total.lat = Percentiles(1 << 20);
    total.spread = Percentiles(1 << 20);
    uint64_t synth_ok_total = 0, synth_bad_total = 0;

    ClientSession::Options so;
    so.host = addr;
    so.me = me;
    so.paired = hosts[host];
    so.caps.display_w = uint16_t(w ? w : 1920);
    so.caps.display_h = uint16_t(h ? h : 1080);
    so.caps.refresh_mhz = (fps ? fps : 120) * 1000;
    so.caps.want_fps_mhz = fps * 1000;
    so.caps.max_bitrate_kbps = bitrate;
    so.caps.codec_mask = codecbit::kHevcMain | codecbit::kHevcMain10 | codecbit::kAv1Main10;
    so.caps.features = feat::kNack | feat::kFrameAckRef | feat::kSlicesInAu | feat::kAudioRedundancy;
    if (hdr_caps) {
        so.caps.hdr = hdrbit::kHdr10 | hdrbit::kHlg;
        so.caps.panel_max_nits = uint16_t(nits_peak);
        so.caps.panel_max_avg_nits = uint16_t(nits_avg);
        so.caps.panel_min_millinits = uint16_t(nits_min * 1000 + 0.5);
        so.caps.panel_primaries = kPrimariesP3D65;
    }
    so.caps.hdr_pref = hdr_pref;
    so.caps.hdr_sdr_white_pq_nits = hdr_target_white;
    so.caps.hdr_peak_pq_nits = hdr_target_peak;
    so.nack = nack;
    std::atomic<uint64_t> audio_pkts{0};
    ClientSession::Callbacks cb;
    ClientSession* sp = nullptr;
    cb.on_config = [&](const StreamConfig& c) {
        auto md = MasteringDisplay::unpack(c.mastering);
        char line[512];
        std::snprintf(line, sizeof line,
                      "config %u: codec %u %ux%u @ %.2f fps, %u-bit, %u kbit/s, stripes %u (mode %u) | range %s "
                      "primaries %u transfer %u matrix %u full %u | tonemap %u/%u/%.3f nits | mastering R %u,%u G %u,%u "
                      "B %u,%u W %u,%u lum %.4f-%.4f nits | MaxCLL %u MaxFALL %u\n",
                      c.config_id, unsigned(c.codec), c.width, c.height, c.fps_mhz / 1000.0, c.bit_depth,
                      c.bitrate_kbps, c.stripe_count, unsigned(c.stripe_mode),
                      c.dynamic_range == DynamicRange::Hdr10Pq ? "HDR10" : c.dynamic_range == DynamicRange::Hlg ? "HLG" : "SDR",
                      c.colour_primaries, c.transfer, c.matrix, c.full_range, c.tonemap_max_nits, c.tonemap_avg_nits,
                      c.tonemap_min_millinits / 1000.0, md.prim[0], md.prim[1], md.prim[2], md.prim[3], md.prim[4],
                      md.prim[5], md.prim[6], md.prim[7], md.max_lum / 10000.0, md.min_lum / 10000.0, c.max_cll,
                      c.max_fall);
        std::fputs(line, stderr);
        if (cfg_log) {
            std::fputs(line, cfg_log);
            std::fflush(cfg_log);
        }
    };
    cb.on_hdr_metadata = [&](const HdrMetadataMsg& m) {
        std::fprintf(stderr, "hdr metadata: config %u from frame %u MaxCLL %u MaxFALL %u\n", m.config_id, m.from_frame,
                     m.max_cll, m.max_fall);
    };
    cb.on_frame = [&](const CompletedFrame& f) {
        double off = sp ? sp->clock_offset_us() : 0;  // host - client
        int32_t lat = diff32(uint32_t(int64_t(f.complete_us) + int64_t(off)), f.capture_ts);
        bool synth = false, ok = true;
        if (f.codec == Codec::None) {  // synthetic: walk the slices
            synth = true;
            size_t o = 0;
            uint32_t first_fid = 0;
            while (o + 16 <= f.size) {
                uint32_t len = ld32(f.data + o + 8);
                uint32_t fid = 0;
                // The payload carries the source's own frame id (restarts with a new source on a config
                // change): require CRC + one id for all slices of the frame.
                if (o == 0 && len >= 16 && o + len <= f.size) first_fid = ld32(f.data + 4);
                if (len < 16 || o + len > f.size || !host::verify_synthetic(f.data + o, len, &fid) ||
                    (o > 0 && fid != first_fid)) {
                    ok = false;
                    break;
                }
                o += len;
            }
            ok = ok && o == f.size;
        }
        std::lock_guard<std::mutex> lk(mu);
        if (out && f.config_id != out_cfg && (f.vflags & vflags::kKeyframe)) {
            std::fclose(out);
            out_cfg = f.config_id;
            out = std::fopen(out_name(out_cfg).c_str(), "wb");
            std::fprintf(stderr, "dump: config %u -> %s\n", out_cfg, out_name(out_cfg).c_str());
        }
        if (out && f.config_id == out_cfg) std::fwrite(f.data, 1, f.size, out);
        for (Window* wnd : {&win, &total}) {
            wnd->frames++;
            wnd->bytes += f.size;
            wnd->keyframes += (f.vflags & vflags::kKeyframe) ? 1 : 0;
            wnd->lat.add(lat);
            wnd->spread.add(double(f.last_rx_us - f.first_rx_us));
            if (synth && !ok) wnd->synth_bad++;
        }
        if (synth) (ok ? synth_ok_total : synth_bad_total)++;
        if (vsync_hz > 0 && sp) {
            // Emulated latch: frame must be complete (+1 ms decode allowance) before the next latch edge.
            const double period_us = 1e6 / vsync_hz;
            if (!vsync_t0) vsync_t0 = f.complete_us;
            double ready = double(f.complete_us - vsync_t0) + 1000.0;
            double k = std::ceil(ready / period_us);
            int32_t margin = int32_t(k * period_us - ready);
            margins.push_back(margin);
            if (margins.size() > 32) margins.pop_front();
            std::vector<int32_t> m(margins.begin(), margins.end());
            std::sort(m.begin(), m.end());
            VsyncReport vr;
            vr.last_vsync = vsync_t0 + uint64_t(k * period_us);
            vr.period_ns = uint32_t(1e9 / vsync_hz);
            vr.present_margin_us = m[m.size() / 10];
            sp->send_vsync_report(vr);
            margin_all.add(margin);
            margin_win.add(margin);
        }
        if (csv)
            std::fprintf(csv, "%u,%zu,%d,%u,%u,%" PRIu64 ",%" PRIu64 ",%" PRIu64 ",%.0f,%d,%" PRIu64 ",%d\n",
                         f.frame_id, f.size, (f.vflags & vflags::kKeyframe) ? 1 : 0, f.ref_delta, f.capture_ts,
                         f.first_rx_us, f.last_rx_us, f.complete_us, off, lat, f.last_rx_us - f.first_rx_us,
                         synth ? (ok ? 1 : 0) : -1);
    };
    cb.on_audio = [&](const AudioPacket&, uint64_t) { audio_pkts++; };
    cb.on_state = [](ClientSession::State s, const std::string& m) {
        std::fprintf(stderr, "state %d: %s\n", int(s), m.c_str());
    };
    HostStats last_hs;
    cb.on_host_stats = [&](const HostStats& h) {
        std::lock_guard<std::mutex> lk(mu);
        last_hs = h;
    };
    cb.client_stats = [&] {
        ClientStats cs;
        auto v = sp ? sp->video_stats() : ReassemblerStats{};
        cs.frames_rx = uint32_t(v.frames_valid);
        cs.frames_decoded = uint32_t(v.frames_valid);
        cs.frames_presented = uint32_t(v.frames_valid);
        cs.frames_dropped = uint32_t(v.frames_lost);
        return cs;
    };
    ClientSession sess(so, cb);
    sp = &sess;
    g_sess = &sess;
    struct sigaction sa{};
    sa.sa_handler = [](int) {
        g_stop = true;
        if (g_sess) g_sess->stop();
    };
    sigaction(SIGINT, &sa, nullptr);
    sigaction(SIGTERM, &sa, nullptr);

    std::thread runner([&] { sess.run(); });
    auto t0 = std::chrono::steady_clock::now();
    auto last = t0;
    uint8_t pad_n = 0;
    auto next_pad = t0;
    while (!g_stop) {
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
        auto now = std::chrono::steady_clock::now();
        if (sess.state() == ClientSession::State::Failed || sess.state() == ClientSession::State::Closed) break;
        if (pad_test && now >= next_pad && sess.state() == ClientSession::State::Streaming) {
            GamepadState g;
            g.type = PadType::Xbox;
            g.buttons = (pad_n & 1) ? btn::A : 0;
            g.lx = int16_t((pad_n % 4) * 8000);
            sess.send_gamepad(pad_slot, g);
            ++pad_n;
            next_pad = now + std::chrono::milliseconds(250);
        }
        double el = std::chrono::duration<double>(now - t0).count();
        if (lum_sweep_at >= 0 && lum_sent < 100 && el >= lum_sweep_at + lum_sent * 0.01 &&
            sess.state() == ClientSession::State::Streaming) {
            DisplayLuminance d;  // SDR white 203 -> 61 nits, peak 420 -> 160 (slider 1.0 -> 0.5)
            double t = lum_sent / 99.0;
            d.sdr_white_nits = uint16_t(203 - t * (203 - 61) + 0.5);
            d.peak_nits = uint16_t(420 - t * (420 - 160) + 0.5);
            d.brightness_1e4 = uint16_t(10000 - t * 5000);
            d.flags = lum_sent < 99 ? 1 : 0;
            sess.send_display_luminance(d);
            if (++lum_sent == 100)
                std::fprintf(stderr, "%.1fs: sent 100 DISPLAY_LUMINANCE reports (white 203->61, peak 420->160)\n", el);
        }
        if (!toggles.empty() && el >= toggles.front() && sess.state() == ClientSession::State::Streaming) {
            toggles.erase(toggles.begin());
            hdr_pref = hdr_pref == HdrPref::Off ? HdrPref::On : HdrPref::Off;
            std::fprintf(stderr, "%.1fs: HDR setting -> %s\n", el, hdr_pref == HdrPref::Off ? "off" : "on");
            if (toggle_via_request) {  // android-app's path: REQUEST_CONFIG transfer 16 / 1
                StreamConfig want{};
                want.config_id = 0;
                want.codec = Codec(0);
                want.bit_depth = 0;
                want.width = want.height = 0;
                want.fps_mhz = 0;
                want.bitrate_kbps = 0;
                want.stripe_count = 0;
                want.colour_primaries = want.matrix = 0;
                want.audio_codec = want.audio_channels = 0;
                want.audio_frame_samples = 0;
                want.transfer = hdr_pref == HdrPref::Off ? 1 : 16;
                sess.request_config(want);
            } else {
                sess.set_hdr_pref(hdr_pref);
            }
        }
        if (std::chrono::duration<double>(now - last).count() >= 1.0) {
            double dt = std::chrono::duration<double>(now - last).count();
            last = now;
            auto v = sess.video_stats();
            std::lock_guard<std::mutex> lk(mu);
            std::printf("%5.1fs %6.1f fps %7.1f Mbit/s | cap->complete p50 %.2f p99 %.2f ms | spread p50 %.2f ms | "
                        "valid %" PRIu64 " lost %" PRIu64 " fec %" PRIu64 " | pkts lost %u | rtt %.2f ms off %.0f us"
                        " | host tgt %u cap %u kbit/s fec %.1f%% | audio %" PRIu64 "%s\n",
                        el, double(win.frames) / dt, double(win.bytes) * 8 / dt / 1e6, win.lat.pct(0.5) / 1000,
                        win.lat.pct(0.99) / 1000, win.spread.pct(0.5) / 1000, v.frames_valid, v.frames_lost,
                        v.frames_fec_recovered, sess.lost_packets(), sess.rtt_us() / 1000, sess.clock_offset_us(),
                        last_hs.target_bitrate_kbps, last_hs.est_capacity_kbps, last_hs.fec_permille / 10.0,
                        uint64_t(audio_pkts), win.synth_bad ? "  SYNTHETIC CORRUPT!" : "");
            std::fflush(stdout);
            win.frames = win.bytes = win.synth_bad = win.keyframes = 0;
            win.lat.clear();
            if (vsync_hz > 0) {
                std::printf("        emulated latch margin (frame ready -> latch): p10 %.2f p50 %.2f p90 %.2f ms\n",
                            margin_win.pct(0.1) / 1000, margin_win.pct(0.5) / 1000, margin_win.pct(0.9) / 1000);
                margin_win.clear();
            }
            win.spread.clear();
        }
        if (seconds > 0 && el >= seconds) break;
    }
    sess.stop();
    runner.join();
    auto v = sess.video_stats();
    std::printf("TOTAL frames %" PRIu64 " (keyframes %" PRIu64 "), lost %" PRIu64 ", fec-recovered %" PRIu64
                ", shards rebuilt %" PRIu64 ", late pkts %" PRIu64 ", auth failures %" PRIu64
                " | capture->complete p50 %.2f p95 %.2f p99 %.2f ms | synthetic ok %" PRIu64 " bad %" PRIu64
                " | audio pkts %" PRIu64 "\n",
                total.frames, total.keyframes, v.frames_lost, v.frames_fec_recovered, v.shards_recovered,
                v.late_packets, sess.auth_failures(), total.lat.pct(0.5) / 1000, total.lat.pct(0.95) / 1000,
                total.lat.pct(0.99) / 1000, synth_ok_total, synth_bad_total, uint64_t(audio_pkts));
    if (out) std::fclose(out);
    if (cfg_log) std::fclose(cfg_log);
    if (csv) std::fclose(csv);
    return synth_bad_total ? 3 : 0;
}
