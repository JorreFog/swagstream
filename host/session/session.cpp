#include "session.h"

#include <unistd.h>
#include "kwin_json.h"
#include "hevc_sei.h"

#include <algorithm>
#include <cinttypes>
#include <cmath>
#include <cstring>

namespace swag::host {


Session::Session(const ServerOptions& o, LinuxUdp& sock, const SessionKeys& keys, const Id16& client_id,
                 std::string client_name, const SockAddr& addr)
    : o_(o),
      sock_(sock),
      keys_(keys),
      client_id_(client_id),
      client_name_(std::move(client_name)),
      addr_(addr),
      tx_(keys.cipher, keys.h2c),
      rx_(keys.cipher, keys.c2h),
      cc_([&] {
          CcConfig c;
          c.start_kbps = o.start_kbps;
          c.max_kbps = o.max_kbps;
          c.min_kbps = std::min<uint32_t>(5000, o.start_kbps);
          c.fps = o.fps;
          return c;
      }()) {
    created_ = now_us();
    last_rx_ = created_;
    if (o_.input) {
        injector_ = std::make_unique<InputInjector>();
        injector_->on_rumble = [this](const Rumble& r) {
            // latest wins; repeat 3x for loss (§7.2)
            for (int i = 0; i < 3; ++i) queue_ctrl(MsgType::Rumble, r.encode(), false);
        };
        applier_ = std::make_unique<InputApplier>([this](const InputRecord& r) { injector_->apply(r); });
    }
    if (!o_.cc_csv_path.empty()) {
        cc_csv_ = std::fopen(o_.cc_csv_path.c_str(), "w");
        if (cc_csv_)
            std::fprintf(cc_csv_, "host_us,frame_id,pkts_rx,pkts_sent,bytes_rx,ts_us,tr_us,owd_raw_us,qd_us,trend_us,"
                                  "cap_kbps,target_kbps,pacing_kbps,action,fec,min_parity\n");
    }
    if (!o_.csv_path.empty()) {
        csv_ = std::fopen(o_.csv_path.c_str(), "w");
        if (csv_)
            std::fprintf(csv_,
                         "frame_id,keyframe,ref_delta,bytes,detect_us,capture_done_us,encode_start_us,encode_done_us,"
                         "first_send_us,last_send_us,target_kbps,pace_mbps,fec_ratio\n");
    }
}

Session::~Session() {
    if (plug_thr_.joinable()) plug_thr_.join();
    stop_stream();
    kwin_follow(-1);
    plug_restore();
    if (injector_) injector_->reset_all();
    if (csv_) std::fclose(csv_);
    if (cc_csv_) std::fclose(cc_csv_);
}

void Session::seal_send(PacketType t, const uint8_t* p, size_t n, int dscp, uint16_t flags) {
    uint8_t out[2048];
    if (n + kAeadOverhead > sizeof out) return;
    OuterHeader h;
    h.type = t;
    h.flags = flags;
    h.session_id = keys_.session_id;
    h.seq = seq_.fetch_add(1);
    h.send_ts = ts32(now_us());
    size_t len = tx_.seal(h, p, n, out);
    SockAddr to;
    {
        std::lock_guard<std::mutex> lk(addr_mu_);
        to = addr_;
    }
    sock_.send(out, len, to, dscp);
}

void Session::send_control_now(MsgType t, const std::vector<uint8_t>& body) {
    std::vector<uint8_t> payload;
    append_control_msg(payload, t, false, 0, body);
    seal_send(PacketType::Control, payload.data(), payload.size(), dscp::kControl);
}

void Session::queue_ctrl(MsgType t, std::vector<uint8_t> body, bool reliable) {
    std::lock_guard<std::mutex> lk(ctrl_mu_);
    ctrl_.queue(t, std::move(body), reliable);
}

bool Session::on_packet(const OuterHeader& h, const uint8_t* p, size_t n, const SockAddr& from, uint64_t now) {
    uint8_t pt[2048];
    if (n < kAeadOverhead || n - kAeadOverhead > sizeof pt) return false;
    long len = rx_.open(h, p, n, pt);
    if (len < 0) return false;
    if (!replay_.check_and_mark(h.seq)) return true;
    last_rx_ = now;
    if (h.type == PacketType::Control && !(h.flags & pflags::kFromInputSocket)) {
        std::lock_guard<std::mutex> lk(addr_mu_);
        if (from != addr_) {
            std::fprintf(stderr, "swagstreamd: client moved %s -> %s\n", addr_.to_string().c_str(),
                         from.to_string().c_str());
            addr_ = from;
        }
    }
    switch (h.type) {
        case PacketType::Control: {
            std::vector<ControlMsg> msgs;
            if (parse_control_payload(pt, size_t(len), msgs)) on_control(std::move(msgs), now);
            break;
        }
        case PacketType::Input:
            if (applier_) applier_->on_payload(pt, size_t(len));
            break;
        default:
            break;
    }
    return true;
}

void Session::on_control(std::vector<ControlMsg>&& raw, uint64_t now) {
    std::vector<ControlMsg> msgs;
    {
        std::lock_guard<std::mutex> lk(ctrl_mu_);
        msgs = ctrl_.on_receive(std::move(raw));
    }
    for (auto& m : msgs) {
        switch (m.type) {
            case MsgType::ClientCaps:
                on_caps(ClientCaps::decode(m.body));  // again mid-session = capability/setting change
                break;
            case MsgType::Start:
                if (!streaming_) start_stream();
                break;
            case MsgType::Bye:
                ended_ = true;
                end_reason_ = "client said bye";
                break;
            case MsgType::RequestIdr:
                if (src_) src_->request_keyframe();
                break;
            case MsgType::RequestConfig: {
                auto rc = StreamConfig::decode(m.body);
                if (rc.bitrate_kbps) {
                    std::lock_guard<std::mutex> lk(cc_mu_);
                    cc_.set_max_kbps(std::min(rc.bitrate_kbps, o_.max_kbps));
                }
                // HDR toggle via REQUEST_CONFIG (android-app): transfer 16 = want HDR10 PQ, 1 = want SDR. Same
                // effect as re-sending CLIENT_CAPS with hdr_pref on/off.
                if (have_caps_ && (rc.transfer == 16 || rc.transfer == 1)) {
                    ClientCaps c = caps_;
                    c.hdr_pref = rc.transfer == 16 ? HdrPref::On : HdrPref::Off;
                    on_caps(c);
                }
                break;
            }
            case MsgType::FrameAck:
                handle_ack(FrameAck::decode(m.body), now);
                break;
            case MsgType::TrainReport: {
                auto t = TrainReport::decode(m.body);
                std::lock_guard<std::mutex> lk(cc_mu_);
                cc_.on_train(t);
                if (cc_csv_)
                    std::fprintf(cc_csv_, "%" PRIu64 ",%u,%u,%u,%u,%d,%d,%d,%.0f,%.1f,%.0f,%u,%" PRIu64 ",%d,%.3f,%d\n",
                                 now, t.frame_id, t.pkts_rx, t.pkts_sent, t.bytes_rx, diff32(t.last_send, t.first_send),
                                 diff32(t.last_rx, t.first_rx), diff32(t.first_rx, t.first_send), cc_.queue_delay_us(),
                                 cc_.trend_us_per_frame(), cc_.capacity_kbps(), cc_.target_kbps(),
                                 cc_.pacing_bps() / 1000, int(cc_.last_action()), cc_.fec_ratio(), cc_.min_parity());
                break;
            }
            case MsgType::LossReport: {
                auto l = LossReport::decode(m.body);
                last_loss_ = l;
                std::lock_guard<std::mutex> lk(cc_mu_);
                cc_.on_loss(l);
                break;
            }
            case MsgType::Nack:
                handle_nack(decode_nack(m.body));
                break;
            case MsgType::ClockPing: {
                auto p = ClockPing::decode(m.body);
                {
                    std::lock_guard<std::mutex> lk(cc_mu_);
                    cc_.on_uplink_sample(now, p.t1);
                }
                ClockPong r;
                r.ping_id = p.ping_id;
                r.t1 = p.t1;
                r.t2 = now;
                r.t3 = now_us();
                send_control_now(MsgType::ClockPong, r.encode());
                break;
            }
            case MsgType::DisplayLuminance:
                on_display_luminance(DisplayLuminance::decode(m.body));
                break;
            case MsgType::VsyncReport:
                on_vsync(VsyncReport::decode(m.body));
                break;
            case MsgType::ClientStats:
                last_client_stats_ = ClientStats::decode(m.body);
                break;
            default:
                break;
        }
    }
}

int Session::desired_color(const ClientCaps& c) const {
    bool main10 = (c.codec_mask & codecbit::kHevcMain10) && o_.ten_bit;
    bool allowed = o_.hdr != HdrMode::Off && (c.hdr & hdrbit::kHdr10) && c.hdr_pref != HdrPref::Off && main10 &&
                   source_hdr_capable(int(o_.source));
    if (!allowed) return 1;                                                    // SDR
    if (o_.hdr == HdrMode::On || o_.source != SourceKind::Kms) return 2;       // HDR (test pattern / forced)
    return 0;                                                                  // follow the compositor
}

// Tone-map target + the metadata that describes it (used when the stream carries no SEI, e.g. synthetic).
void Session::hdr_meta_from_caps(const ClientCaps& c, StreamConfig& s) {
    uint16_t peak = c.panel_max_nits ? c.panel_max_nits : 1000;
    uint16_t avg = c.panel_max_avg_nits ? c.panel_max_avg_nits : peak;
    s.tonemap_max_nits = c.panel_max_nits;
    s.tonemap_avg_nits = c.panel_max_avg_nits;
    s.tonemap_min_millinits = c.panel_min_millinits;
    MasteringDisplay md;
    md.prim = c.panel_primaries[0] ? c.panel_primaries : kPrimariesP3D65;
    md.max_lum = uint32_t(peak) * 10000;
    md.min_lum = uint32_t(c.panel_min_millinits) * 10;
    s.mastering = md.pack();
    s.max_cll = peak;
    s.max_fall = avg;
}

StreamConfig Session::choose_config(const ClientCaps& c) const {
    StreamConfig s;
    s.config_id = cfg_.config_id;
    s.codec = Codec::Hevc;
    bool main10 = (c.codec_mask & codecbit::kHevcMain10) != 0;
    s.bit_depth = (o_.ten_bit && main10) ? 10 : 8;
    s.width = uint16_t(o_.width ? o_.width : c.want_w ? c.want_w : c.display_w);
    s.height = uint16_t(o_.height ? o_.height : c.want_h ? c.want_h : c.display_h);
    if (!s.width || !s.height) s.width = 1920, s.height = 1080;
    uint32_t fps = o_.fps;
    if (c.want_fps_mhz) fps = std::min<uint32_t>(fps, (c.want_fps_mhz + 500) / 1000);
    s.fps_mhz = fps * 1000;
    uint32_t kbps = o_.start_kbps;
    if (c.max_bitrate_kbps) kbps = std::min(kbps, c.max_bitrate_kbps);
    s.bitrate_kbps = kbps;
    int slices = std::max(1, o_.slices);
    s.stripe_mode = slices > 1 ? StripeMode::SlicesInAu : StripeMode::WholeFrame;
    s.stripe_count = uint8_t(o_.subframe ? 0 : slices);
    s.audio_codec = 1;
    s.audio_channels = 2;
    s.audio_frame_samples = 240;
    s.features = c.features & (feat::kNack | feat::kFrameAckRef | feat::kSlicesInAu | feat::kAudioRedundancy |
                               feat::kTouch | feat::kPhaseAlign);
    // HDR10 (docs/design/HDR.md). Expected colour only: the stream itself is the truth (on_slice turns the
    // colour of every key frame into STREAM_CONFIG / HDR_METADATA), e.g. in auto mode KWin decides.
    bool hdr = desired_color(c) == 2;
    s.full_range = 0;
    if (hdr) {
        s.dynamic_range = DynamicRange::Hdr10Pq;
        s.colour_primaries = 9;  // BT.2020
        s.transfer = 16;         // SMPTE ST 2084 (PQ)
        s.matrix = 9;            // BT.2020 non-constant luminance
        hdr_meta_from_caps(c, s);
    } else {
        s.dynamic_range = DynamicRange::Sdr;
        s.colour_primaries = 1;
        s.transfer = 1;
        s.matrix = 1;
    }
    return s;
}

// --kwin-hdr-follow: KWin's HDR off on the plug while the client wants SDR; restored when it wants HDR again or the
// session ends (want_color -1). Switching is a KWin modeset (~1 s); frames in between go through the HDR->SDR CSC.
void Session::kwin_follow(int want_color) {
    if (!o_.kwin_hdr_follow || o_.source != SourceKind::Kms || o_.connector.empty()) return;
    if (want_color == 1) {
        if (kwin_hdr_restore_ || kwin_hdr_enabled(o_.connector) != 1) return;
        if (kwin_set_hdr(o_.connector, false)) {
            kwin_hdr_restore_ = true;
            std::fprintf(stderr, "swagstreamd: KWin HDR on %s switched off (client wants SDR)\n", o_.connector.c_str());
        }
    } else if (kwin_hdr_restore_) {
        kwin_hdr_restore_ = false;
        if (kwin_set_hdr(o_.connector, true))
            std::fprintf(stderr, "swagstreamd: KWin HDR on %s restored\n", o_.connector.c_str());
    }
}

// Plug on at the client's mode for the session (owner-approved option b). Only output.<connector>.* is passed to
// kscreen-doctor, so other screens are never touched; the restore undoes exactly what was changed here.
void Session::plug_prepare(const ClientCaps& c) {
    if (!o_.plug_enable || o_.source != SourceKind::Kms || o_.connector.empty()) return;
    KwinOutput o;
    if (!kwin_output(o_.connector, o)) {
        std::fprintf(stderr, "swagstreamd: plug: %s not found in kscreen-doctor\n", o_.connector.c_str());
        return;
    }
    const double hz = c.refresh_mhz ? c.refresh_mhz / 1000.0 : 120.0;
    std::string mode = pick_kwin_mode(o, c.display_w ? c.display_w : 1920, c.display_h ? c.display_h : 1080, hz);
    if (mode.empty()) mode = pick_kwin_mode(o, 1920, 1080, hz);
    std::vector<std::string> ops;
    if (!o.enabled) ops.push_back("enable");
    if (!mode.empty() && mode != o.current_mode) ops.push_back("mode." + mode);
    if (ops.empty()) return;
    plug_was_enabled_ = o.enabled;
    plug_prev_mode_ = o.current_mode;
    plug_mode_ = mode;
    if (!kwin_apply(o_.connector, ops)) {
        std::fprintf(stderr, "swagstreamd: plug: kscreen-doctor failed to set %s\n", o_.connector.c_str());
        return;
    }
    plug_changed_ = true;
    uint64_t t0 = now_us();
    while (now_us() - t0 < 5'000'000) {  // wait until KWin has applied it (the CRTC must be up for KMS capture)
        KwinOutput n;
        if (kwin_output(o_.connector, n) && n.enabled && (mode.empty() || n.current_mode == mode)) break;
        usleep(100'000);
    }
    usleep(300'000);
    std::fprintf(stderr, "swagstreamd: plug %s: %s%s (%.0f ms); restored at session end\n", o_.connector.c_str(),
                 o.enabled ? "" : "enabled, ", mode.empty() ? "mode unchanged" : ("mode " + mode).c_str(),
                 double(now_us() - t0) / 1000.0);
}

void Session::plug_restore() {
    if (!plug_changed_) return;
    plug_changed_ = false;
    std::vector<std::string> ops;
    if (!plug_was_enabled_) ops.push_back("disable");
    else if (!plug_prev_mode_.empty() && plug_prev_mode_ != plug_mode_) ops.push_back("mode." + plug_prev_mode_);
    if (!ops.empty() && kwin_apply(o_.connector, ops))
        std::fprintf(stderr, "swagstreamd: plug %s: restored (%s)\n", o_.connector.c_str(),
                     plug_was_enabled_ ? ("mode " + plug_prev_mode_).c_str() : "disabled");
}

void Session::on_caps(const ClientCaps& c) {
    bool first = !have_caps_;
    int want_color = desired_color(c);
    if (first && o_.plug_enable && o_.source == SourceKind::Kms && !o_.connector.empty() && plug_state_ != 3) {
        std::lock_guard<std::mutex> lk(plug_mu_);
        plug_caps_ = c;  // newest caps win; processed when the plug is ready
        if (plug_state_ == 0) {
            plug_state_ = 1;
            plug_thr_ = std::thread([this, c] {
                plug_prepare(c);
                plug_state_ = 2;
            });
        }
        return;
    }
    kwin_follow(want_color);
    if (c.hdr_sdr_white_pq_nits || c.hdr_peak_pq_nits) {  // client HDR target: same live path as DISPLAY_LUMINANCE
        std::lock_guard<std::mutex> lk(lum_mu_);
        if (c.hdr_sdr_white_pq_nits != lum_.sdr_white_nits || c.hdr_peak_pq_nits != lum_.peak_nits) {
            lum_.sdr_white_nits = c.hdr_sdr_white_pq_nits;
            lum_.peak_nits = c.hdr_peak_pq_nits;
            lum_pending_ = true;
        }
    }
    bool volume_changed = c.panel_max_nits != caps_.panel_max_nits || c.panel_max_avg_nits != caps_.panel_max_avg_nits ||
                          c.panel_min_millinits != caps_.panel_min_millinits;
    {
        std::lock_guard<std::mutex> lk(cfg_mu_);
        caps_ = c;
    }
    have_caps_ = true;
    std::fprintf(stderr,
                 "swagstreamd: %s caps: display %ux%u @ %.3f Hz, codecs 0x%x, hdr types 0x%x pref %u panel %u/%u/%.3f "
                 "nits, max %u kbit/s -> colour %s\n",
                 client_name_.c_str(), c.display_w, c.display_h, c.refresh_mhz / 1000.0, c.codec_mask, c.hdr,
                 unsigned(c.hdr_pref), c.panel_max_nits, c.panel_max_avg_nits, c.panel_min_millinits / 1000.0,
                 c.max_bitrate_kbps, want_color == 2 ? "HDR10" : want_color == 1 ? "SDR" : "auto (follow KWin)");
    if (!first) {
        // Mid-session: only colour and display volume may change. The new STREAM_CONFIG (or HDR_METADATA) is
        // sent from on_slice when the first key frame with the new colour comes out of the encoder.
        if (want_color != color_mode_) {
            color_mode_ = want_color;
            if (streaming_ && src_) {
                uint64_t t0 = now_us();
                if (src_->set_color(want_color))
                    std::fprintf(stderr, "swagstreamd: colour mode %d: live switch in %.2f ms (IDR next)\n", want_color,
                                 double(now_us() - t0) / 1000.0);
                else
                    restart_video();
            }
        } else if (volume_changed && src_) {
            src_->set_display(c.panel_max_nits, c.panel_max_avg_nits, c.panel_min_millinits / 1000.0f);
        }
        return;
    }
    color_mode_ = want_color;
    StreamConfig s = choose_config(c);
    s.config_id = 1;
    {
        std::lock_guard<std::mutex> lk(cfg_mu_);
        cfg_ = s;
    }
    uint32_t fps = s.fps_mhz / 1000;
    {
        std::lock_guard<std::mutex> lk(cc_mu_);
        if (c.max_bitrate_kbps) cc_.set_max_kbps(std::min(c.max_bitrate_kbps, o_.max_kbps));
        cc_.set_fps(fps);
    }
    {
        std::lock_guard<std::mutex> lk(vid_mu_);
        pk_.set_max_datagram(std::min<size_t>(c.max_datagram ? c.max_datagram : kDefaultMaxDatagram,
                                              kDefaultMaxDatagram));
    }
    std::fprintf(stderr, "swagstreamd: config 1: %ux%u@%u %u-bit %s, %d slice(s), %u kbit/s\n", s.width, s.height, fps,
                 s.bit_depth, s.hdr() ? "HDR10 (BT.2020 PQ)" : "SDR (BT.709)", std::max(1, o_.slices), s.bitrate_kbps);
    queue_ctrl(MsgType::StreamConfig, s.encode(), true);
}

// Called on the source thread for slice 0 of every key frame: make the client's config match the bitstream.
uint8_t Session::sync_colour(const SourceSlice& s) {
    StreamConfig n;
    {
        std::lock_guard<std::mutex> lk(cfg_mu_);
        n = cfg_;
    }
    const bool hdr = s.hdr;
    n.dynamic_range = !hdr ? DynamicRange::Sdr : s.transfer == 18 ? DynamicRange::Hlg : DynamicRange::Hdr10Pq;
    n.colour_primaries = hdr ? 9 : 1;
    n.transfer = hdr ? s.transfer : 1;
    n.matrix = hdr ? 9 : 1;
    HevcHdrSei sei;
    bool have_sei = hdr && o_.source != SourceKind::Synthetic && parse_hevc_hdr_sei(s.data, s.size, sei);
    if (hdr) {
        ClientCaps c;
        {
            std::lock_guard<std::mutex> lk(cfg_mu_);
            c = caps_;
        }
        hdr_meta_from_caps(c, n);
        if (sei.has_mastering) n.mastering = sei.mastering;
        if (sei.has_cll) n.max_cll = sei.max_cll, n.max_fall = sei.max_fall;
        if (o_.source != SourceKind::Synthetic && !have_sei) n.mastering = {}, n.max_cll = n.max_fall = 0;
    } else {
        n.mastering = {};
        n.max_cll = n.max_fall = 0;
        n.tonemap_max_nits = n.tonemap_avg_nits = n.tonemap_min_millinits = 0;
    }
    std::lock_guard<std::mutex> lk(cfg_mu_);
    bool colour_changed = n.dynamic_range != cfg_.dynamic_range || n.colour_primaries != cfg_.colour_primaries ||
                          n.transfer != cfg_.transfer || n.matrix != cfg_.matrix;
    bool meta_changed = n.mastering != cfg_.mastering || n.max_cll != cfg_.max_cll || n.max_fall != cfg_.max_fall ||
                        n.tonemap_max_nits != cfg_.tonemap_max_nits;
    if (colour_changed) {
        uint8_t next_id = uint8_t(cfg_.config_id + 1);
        n.config_id = next_id ? next_id : 1;
        n.bitrate_kbps = applied_kbps_.load() ? applied_kbps_.load() : n.bitrate_kbps;
        cfg_ = n;
        queue_ctrl(MsgType::StreamConfig, n.encode(), true);
        auto md = MasteringDisplay::unpack(n.mastering);
        std::fprintf(stderr, "swagstreamd: config %u from frame %u: %s (transfer %u), mastering %.1f/%.4f nits, MaxCLL %u "
                             "MaxFALL %u%s\n",
                     n.config_id, s.frame_id, n.hdr() ? "HDR" : "SDR", n.transfer, md.max_lum / 1e4, md.min_lum / 1e4,
                     n.max_cll, n.max_fall, hdr && !have_sei && o_.source != SourceKind::Synthetic ? " (no HDR SEI found!)" : "");
    } else if (hdr && meta_changed) {
        cfg_.mastering = n.mastering;
        cfg_.max_cll = n.max_cll;
        cfg_.max_fall = n.max_fall;
        cfg_.tonemap_max_nits = n.tonemap_max_nits;
        cfg_.tonemap_avg_nits = n.tonemap_avg_nits;
        cfg_.tonemap_min_millinits = n.tonemap_min_millinits;
        HdrMetadataMsg h;
        h.config_id = cfg_.config_id;
        h.from_frame = s.frame_id;
        h.mastering = n.mastering;
        h.max_cll = n.max_cll;
        h.max_fall = n.max_fall;
        queue_ctrl(MsgType::HdrMetadata, h.encode(), true);
        std::fprintf(stderr, "swagstreamd: HDR metadata from frame %u: MaxCLL %u MaxFALL %u\n", s.frame_id, h.max_cll,
                     h.max_fall);
    }
    return cfg_.config_id;
}

SourceConfig Session::source_config() const {
    SourceConfig sc;
    sc.kind = int(o_.source);
    sc.connector = o_.connector;
    sc.width = cfg_.width;
    sc.height = cfg_.height;
    sc.fps = cfg_.fps_mhz / 1000;
    sc.ten_bit = cfg_.bit_depth == 10;
    sc.slices = std::max(1, o_.slices);
    sc.subframe = o_.subframe;
    sc.preset = o_.preset;
    sc.bitrate_kbps = applied_kbps_.load() ? applied_kbps_.load() : cfg_.bitrate_kbps;
    sc.color = color_mode_;
    sc.rt = o_.rt;
    sc.target_max_nits = caps_.panel_max_nits;
    sc.target_avg_nits = caps_.panel_max_avg_nits;
    sc.target_min_nits = float(caps_.panel_min_millinits) / 1000.0f;
    sc.sdr_white_nits = o_.sdr_white_nits;
    sc.sdr_knee = o_.sdr_knee;
    return sc;
}

bool Session::start_video(std::string* err) {
    src_ = make_source(source_config(), err);
    if (!src_ || !src_->start([this](const SourceSlice& s) { on_slice(s); }, err)) {
        src_.reset();
        return false;
    }
    {  // a new source starts without the client's luminance anchor: re-apply the last one
        std::lock_guard<std::mutex> lk(lum_mu_);
        if (lum_.sdr_white_nits || lum_.peak_nits) lum_pending_ = true;
    }
    return true;
}

void Session::restart_video() {
    uint64_t t0 = now_us();
    if (src_) src_->stop();  // joins the source thread: no on_slice runs past this point
    src_.reset();
    {
        std::lock_guard<std::mutex> lk(vid_mu_);
        fid_base_ = last_fid_ + 1;
        have_ack_ = false;
    }
    std::string err;
    if (!start_video(&err)) {
        std::fprintf(stderr, "swagstreamd: video source restart failed: %s\n", err.c_str());
        ended_ = true;
        end_reason_ = "video source failed: " + err;
        return;
    }
    std::fprintf(stderr, "swagstreamd: colour mode %d: source restarted in %.1f ms, frame ids continue at %u\n",
                 color_mode_, double(now_us() - t0) / 1000.0, fid_base_);
}

void Session::start_stream() {
    std::string err;
    if (!start_video(&err)) {
        std::fprintf(stderr, "swagstreamd: video source failed: %s\n", err.c_str());
        ended_ = true;
        end_reason_ = "video source failed: " + err;
        return;
    }
    applied_kbps_ = cfg_.bitrate_kbps;
    if (injector_) {
        // Latency harness: pad slot 15 is reserved (never a real device); its A button drives the test-pattern
        // marker (BOARD 18:57 contract). Other sources only count the presses.
        injector_->marker_hook = [this](bool on) {
            if (on != marker_on_) markers_ += on ? 1 : 0;
            marker_on_ = on;
            if (src_ && o_.source == SourceKind::TestPattern) src_->set_marker(on);
        };
    }
    std::fprintf(stderr, "swagstreamd: streaming to %s (%s)\n", client_name_.c_str(), src_->describe().c_str());
    std::string aerr;
    if (o_.audio) {
        AudioConfig ac;
        audio_ = AudioCapture::create(ac, [this](const uint8_t* p, size_t n, uint64_t t) { on_audio(p, n, t); }, &aerr);
        if (!audio_) std::fprintf(stderr, "swagstreamd: audio disabled: %s\n", aerr.c_str());
    }
    streaming_ = true;
    stats_window_start_ = now_us();
}

void Session::stop_stream() {
    if (audio_) audio_->stop();
    audio_.reset();
    if (src_) src_->stop();
    src_.reset();
    streaming_ = false;
}

void Session::on_audio(const uint8_t* p, size_t n, uint64_t t) {
    std::lock_guard<std::mutex> lk(audio_mu_);
    AudioPacket a;
    a.audio_seq = audio_seq_++;
    a.capture_ts = ts32(t);
    a.frames.emplace_back(p, p + n);
    if (!prev_opus_.empty()) a.frames.push_back(prev_opus_);
    prev_opus_.assign(p, p + n);
    auto b = a.encode();
    seal_send(PacketType::Audio, b.data(), b.size(), dscp::kAudio);
}

void Session::send_stripe(PacketizedStripe& ps, bool) {
    const size_t pkt = ps.payload_size + kAeadOverhead;
    double pace_bps;
    {
        std::lock_guard<std::mutex> lk(cc_mu_);
        pace_bps = o_.pace_mbps > 0 ? o_.pace_mbps * 1e6 : double(cc_.pacing_bps());
    }
    pace_bps = std::max(pace_bps, 20e6);
    // Batch so one GSO send covers ~100 µs of link time (fewer syscalls, still paced).
    size_t nb = size_t(std::clamp(pace_bps * 100e-6 / (8.0 * double(pkt)), 1.0, 40.0));
    seal_buf_.resize(nb * pkt);
    SockAddr to;
    {
        std::lock_guard<std::mutex> lk(addr_mu_);
        to = addr_;
    }
    size_t i = 0;
    while (i < ps.count) {
        size_t n = std::min(nb, ps.count - i);
        uint64_t t = std::max(now_ns(), pace_next_ns_);
        wait_until_ns(t);
        uint32_t ts = ts32(now_us());
        for (size_t j = 0; j < n; ++j) {
            OuterHeader h;
            h.type = PacketType::Video;
            h.session_id = keys_.session_id;
            h.seq = seq_.fetch_add(1);
            h.send_ts = ts;
            tx_.seal(h, ps.payload(i + j), ps.payload_size, seal_buf_.data() + j * pkt);
        }
        sock_.send_run(seal_buf_.data(), pkt, pkt, int(n), to, dscp::kVideo);
        pace_next_ns_ = t + uint64_t(double(n * (pkt + 28)) * 8.0 / pace_bps * 1e9);
        i += n;
    }
}

void Session::on_slice(const SourceSlice& src_slice) {
    if (ended_) return;
    // Source frame ids restart with a new source (mid-session config change): keep wire ids monotonic.
    SourceSlice s = src_slice;
    s.frame_id += fid_base_;
    if (s.ref_frame_id) s.ref_frame_id += fid_base_;
    uint64_t t0 = now_us();
    StripeMeta m;
    m.frame_id = s.frame_id;
    m.stripe_id = s.index;
    m.stripe_count = s.count;
    if (s.keyframe && s.index == 0) cur_config_id_ = sync_colour(s);
    m.config_id = cur_config_id_;
    m.capture_ts = ts32(s.detect_us);
    m.ref_delta = s.ref_frame_id ? uint16_t(std::min<uint32_t>(s.frame_id - s.ref_frame_id, 65535)) : 0;
    m.vflags = (s.keyframe ? vflags::kKeyframe : 0) | (s.last ? vflags::kLastStripe : 0);
    if (s.keyframe && s.index == 0) m.vflags |= vflags::kParamSets | vflags::kPriority;
    m.codec = o_.source == SourceKind::Synthetic ? Codec::None : Codec::Hevc;
    PacketizedStripe ps;
    double fec;
    int minp;
    {
        std::lock_guard<std::mutex> lk(cc_mu_);
        fec = o_.fec_ratio >= 0 ? o_.fec_ratio : cc_.fec_ratio();
        minp = o_.fec_ratio >= 0 ? (o_.fec_ratio > 0 ? 1 : 0) : cc_.min_parity();
    }
    {
        std::lock_guard<std::mutex> lk(vid_mu_);
        pk_.policy().ratio = fec;
        pk_.policy().min_parity = minp;
        pk_.packetize(m, s.data, s.size, ps);
    }
    uint64_t first = now_us();
    send_stripe(ps, false);
    uint64_t last = now_us();
    send_us_.add(double(last - t0));
    std::lock_guard<std::mutex> lk(vid_mu_);
    auto& f = inflight_[s.frame_id];
    if (!f.first_send) f.first_send = first;
    f.last_send = last;
    f.bytes += uint32_t(s.size);
    bytes_sent_window_ += ps.count * (ps.payload_size + kAeadOverhead + 28);
    auto& rep = repair_[s.frame_id];
    if (rep.size() <= s.index) rep.resize(size_t(s.index) + 1);
    rep[s.index] = std::move(ps);
    while (repair_.size() > 4) repair_.erase(repair_.begin());
    last_fid_ = s.frame_id;
    if (s.last) {
        f.complete_sent = true;
        frames_sent_++;
        if (s.keyframe) idr_++;
        FrameTiming ft;
        ft.frame_id = s.frame_id;
        ft.capture = ts32(s.detect_us);
        ft.capture_done = ts32(s.capture_done_us);
        ft.encode_start = ts32(s.encode_start_us);
        ft.encode_end = ts32(s.encode_done_us);
        ft.first_send = ts32(f.first_send);
        ft.last_send = ts32(f.last_send);
        ft.frame_bytes = f.bytes;
        ft.target_bitrate_kbps = applied_kbps_.load();
        f.timing = ft;
        send_control_now(MsgType::FrameTiming, ft.encode());
        if (csv_) {
            double pace;
            {
                std::lock_guard<std::mutex> lk2(cc_mu_);
                pace = o_.pace_mbps > 0 ? o_.pace_mbps : double(cc_.pacing_bps()) / 1e6;
            }
            std::fprintf(csv_, "%u,%d,%u,%u,%" PRIu64 ",%" PRIu64 ",%" PRIu64 ",%" PRIu64 ",%" PRIu64 ",%" PRIu64
                               ",%u,%.1f,%.3f\n",
                         s.frame_id, s.keyframe ? 1 : 0, m.ref_delta, f.bytes, s.detect_us, s.capture_done_us,
                         s.encode_start_us, s.encode_done_us, f.first_send, f.last_send, applied_kbps_.load(), pace, fec);
        }
        while (inflight_.size() > 256) inflight_.erase(inflight_.begin());
    }
}

void Session::handle_ack(const FrameAck& a, uint64_t) {
    std::vector<std::pair<uint32_t, uint32_t>> lost;
    {
        std::lock_guard<std::mutex> lk(vid_mu_);
        if (have_ack_ && !newer32(a.newest_valid, newest_acked_) && a.newest_valid != newest_acked_) return;
        auto it = inflight_.find(a.newest_valid);
        if (it != inflight_.end() && !it->second.acked && it->second.last_send) {
            double d = double(int64_t(now_us() - it->second.last_send));
            ack_delay_us_ = 0.9 * ack_delay_us_ + 0.1 * d;
        }
        newest_acked_ = a.newest_valid;
        have_ack_ = true;
        for (auto& [fid, f] : inflight_) {
            int32_t d = diff32(a.newest_valid, fid);
            if (d < 0) break;
            bool valid = d == 0 || (d <= 32 && ((a.valid_bitmap >> (d - 1)) & 1));
            if (valid) {
                f.acked = true;
            } else if (!f.acked && !f.lost && d > 0) {
                f.lost = true;
                if (!lost.empty() && lost.back().second + 1 == fid) lost.back().second = fid;
                else lost.push_back({fid, fid});
            }
        }
    }
    if (!src_) return;
    const uint32_t base = fid_base_;
    auto mine = [&](uint32_t f) { return diff32(f, base) >= 0; };  // frames of the current source only
    for (auto& [a1, b1] : lost) {
        uint32_t lo = mine(a1) ? a1 : base;
        if (mine(b1)) src_->lost(lo - base, b1 - base);
    }
    if (mine(a.newest_valid)) src_->ack(a.newest_valid - base);
}

void Session::check_lost(uint64_t now) {
    std::vector<uint32_t> lost;
    {
        std::lock_guard<std::mutex> lk(vid_mu_);
        uint64_t deadline = uint64_t(std::max(4000.0, 2.0 * ack_delay_us_ + 2000.0));
        for (auto& [fid, f] : inflight_) {
            if (f.acked || f.lost || !f.complete_sent) continue;
            if (now > f.last_send + deadline) {
                f.lost = true;
                lost.push_back(fid);
            }
        }
    }
    if (src_)
        for (auto f : lost)
            if (diff32(f, fid_base_) >= 0) src_->lost(f - fid_base_, f - fid_base_);
}

void Session::handle_nack(const std::vector<NackEntry>& v) {
    std::vector<std::vector<uint8_t>> resend;
    {
        std::lock_guard<std::mutex> lk(vid_mu_);
        for (auto& e : v) {
            auto it = repair_.find(e.frame_id);
            if (it == repair_.end() || e.stripe_id >= it->second.size()) continue;
            auto& ps = it->second[e.stripe_id];
            for (int i = 0; i < 64; ++i) {
                if (!((e.missing >> i) & 1)) continue;
                long idx = ps.find(e.block_id, uint8_t(i));
                if (idx < 0) continue;
                resend.emplace_back(ps.payload(size_t(idx)), ps.payload(size_t(idx)) + ps.payload_size);
            }
        }
    }
    for (auto& p : resend) seal_send(PacketType::Video, p.data(), p.size(), dscp::kVideo, pflags::kRetransmit);
    nack_repairs_ += resend.size();
}

// Phase alignment (android-video's law, docs/results/android-video.md): the client reports how early the newest
// frame was ready before its compositor latch (present_margin_us, p10 over 32 frames). Every 24 reports move
// the host frame timing by half the error so the margin settles at the target: late frames (margin below
// target) start earlier, early ones later. Only sources that can move their clock take part (test pattern via
// VideoPipeline::shift_phase when available, synthetic); KMS capture follows the plug/game.
void Session::on_vsync(const VsyncReport& r) {
    if (!o_.phase_align || !src_ || !r.period_ns) return;
    last_margin_us_ = r.present_margin_us;
    if (++vsync_reports_ % 24 != 0) return;
    const double period = double(r.period_ns) / 1000.0;
    double m = double(r.present_margin_us);
    while (m > period / 2) m -= period;
    while (m <= -period / 2) m += period;
    double err = m - double(o_.phase_target_us);
    double shift_us = std::clamp(0.5 * err, -period / 4, period / 4);
    if (std::abs(shift_us) < 50) return;  // inside the noise
    if (src_->shift_phase_ns(int64_t(shift_us * 1000))) {
        phase_shift_total_us_ += shift_us;
        phase_shifts_++;
    } else if (!phase_warned_) {
        phase_warned_ = true;
        std::fprintf(stderr, "swagstreamd: phase alignment: this video source cannot shift its frame timing\n");
    }
}

void Session::send_stats(uint64_t now) {
    HostStats hs;
    double secs = double(int64_t(now - stats_window_start_)) / 1e6;
    {
        std::lock_guard<std::mutex> lk(cc_mu_);
        hs.target_bitrate_kbps = cc_.target_kbps();
        hs.est_capacity_kbps = uint32_t(cc_.capacity_kbps());
        hs.fec_permille = uint16_t(cc_.fec_ratio() * 1000);
        cc_qd_ = cc_.queue_delay_us();
        cc_trend_ = cc_.trend_us_per_frame();
        for (int i = 0; i < 4; ++i) {
            uint64_t c = cc_.action_count(SftCc::Action(i));
            cc_act_[i] = c - cc_act_prev_[i];
            cc_act_prev_[i] = c;
        }
        cc_minp_ = cc_.min_parity();
    }
    {
        std::lock_guard<std::mutex> lk(vid_mu_);
        hs.actual_bitrate_kbps = secs > 0 ? uint32_t(double(bytes_sent_window_) * 8 / secs / 1000) : 0;
        bytes_sent_window_ = 0;
        hs.frames_sent = uint32_t(frames_sent_);
        hs.idr_count = uint32_t(idr_);
    }
    stats_window_start_ = now;
    hs.send_us_p50 = uint16_t(std::min(65535.0, send_us_.pct(0.5)));
    hs.nack_repairs = uint16_t(std::min<uint64_t>(nack_repairs_, 65535));
    if (src_) {
        hs.encode_us_p50 = uint16_t(std::min(65535.0, src_->encode_p50_ms() * 1000));
        hs.encode_us_p99 = uint16_t(std::min(65535.0, src_->encode_p99_ms() * 1000));
        hs.capture_us_p50 = uint16_t(std::min(65535.0, src_->capture_p50_ms() * 1000));
    }
    queue_ctrl(MsgType::HostStats, hs.encode(), false);
    if (o_.verbose || (now - created_) / 1000000 % 5 == 0) {
        std::fprintf(stderr,
                     "swagstreamd: %.0fs sent %u fr (IDR %u) | rate tgt %u act %u cap %u kbit/s | fec %.1f%% | "
                     "send p50 %u us | nack %u | loss %u/%u burst %u | client fr rx %u dec %u pres %u drop %u, "
                     "decode p50 %u us | cc qd %.0f us trend %.0f, last 1 s hold/inc/dec/cong %u/%u/%u/%u, min parity %d | phase margin %d us, %u shifts, total %+.0f us | harness markers %u | luminance %u reports, %u applied\n",
                     double(now - created_) / 1e6, hs.frames_sent, hs.idr_count, hs.target_bitrate_kbps,
                     hs.actual_bitrate_kbps, hs.est_capacity_kbps, hs.fec_permille / 10.0, hs.send_us_p50,
                     hs.nack_repairs, last_loss_.lost_total, last_loss_.rx_total, last_loss_.max_burst,
                     last_client_stats_.frames_rx, last_client_stats_.frames_decoded,
                     last_client_stats_.frames_presented, last_client_stats_.frames_dropped,
                     last_client_stats_.decode_us_p50, cc_qd_, cc_trend_, unsigned(cc_act_[0]), unsigned(cc_act_[1]),
                     unsigned(cc_act_[2]), unsigned(cc_act_[3]), cc_minp_, last_margin_us_, unsigned(phase_shifts_),
                     phase_shift_total_us_, unsigned(markers_), unsigned(lum_reports_), unsigned(lum_applies_));
    }
}

void Session::on_display_luminance(const DisplayLuminance& d) {
    std::lock_guard<std::mutex> lk(lum_mu_);
    lum_reports_++;
    // seq is mod 2^16; reliable delivery may reorder after a retransmit: keep only newer ones
    if (lum_have_seq_ && int16_t(uint16_t(d.seq - lum_seq_)) <= 0) return;
    lum_have_seq_ = true;
    lum_seq_ = d.seq;
    lum_ = d;
    lum_pending_ = true;
}

void Session::apply_luminance(uint64_t now) {
    DisplayLuminance d;
    {
        std::lock_guard<std::mutex> lk(lum_mu_);
        if (!lum_pending_ || now < lum_applied_at_ + 200'000) return;
        lum_pending_ = false;
        lum_applied_at_ = now;
        d = lum_;
    }
    if (!src_) return;
    if (src_->set_display_live(d.peak_nits, d.sdr_white_nits, d.min_millinits / 1000.0f)) {
        lum_applies_++;
        if (o_.verbose)
            std::fprintf(stderr, "swagstreamd: display luminance #%u: SDR white %u, peak %u nits (brightness %.3f)%s\n",
                         unsigned(d.seq), unsigned(d.sdr_white_nits), unsigned(d.peak_nits), d.brightness_1e4 / 1e4,
                         d.flags & 1 ? " (moving)" : "");
    }
}

void Session::tick(uint64_t now) {
    if (plug_state_ == 2) {  // plug ready: run the deferred first CLIENT_CAPS
        plug_thr_.join();
        plug_state_ = 3;
        ClientCaps c;
        {
            std::lock_guard<std::mutex> lk(plug_mu_);
            c = plug_caps_;
        }
        on_caps(c);
    }
    apply_luminance(now);
    std::vector<std::vector<uint8_t>> pkts;
    {
        std::lock_guard<std::mutex> lk(ctrl_mu_);
        pkts = ctrl_.collect(now, kDefaultMaxDatagram - kAeadOverhead);
        if (ctrl_.failed() && !ended_) {
            ended_ = true;
            end_reason_ = "control channel lost";
        }
    }
    for (auto& p : pkts) seal_send(PacketType::Control, p.data(), p.size(), dscp::kControl);
    if (streaming_) {
        check_lost(now);
        if (o_.cc && src_) {
            uint32_t k;
            {
                std::lock_guard<std::mutex> lk(cc_mu_);
                k = cc_.target_kbps();
            }
            if (std::abs(double(k) - double(applied_kbps_)) > 0.03 * applied_kbps_) {
                src_->set_bitrate(k);
                applied_kbps_ = k;
            }
        }
        if (now >= next_stats_) {
            send_stats(now);
            next_stats_ = now + 1'000'000;
        }
    }
    if (injector_) injector_->poll_ff();
    if (now > last_rx_ + 3'000'000 && !ended_) {
        ended_ = true;
        end_reason_ = "client silent for 3 s";
    }
}

void Session::bye(ByeReason r) {
    std::vector<uint8_t> b{uint8_t(r)};
    for (int i = 0; i < 3; ++i) send_control_now(MsgType::Bye, b);
}

}  // namespace swag::host
