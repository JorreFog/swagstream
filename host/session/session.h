// One streaming session on the host (after a successful handshake).
#pragma once
#include <atomic>
#include <cstdint>
#include <cstdio>
#include <map>
#include <memory>
#include <mutex>
#include <thread>
#include <string>

#include "../audio/audio_capture.h"
#include "../input/uinput.h"
#include "../net/udp_linux.h"
#include "server.h"
#include "source.h"
#include "swag/clock.h"
#include "swag/congestion.h"
#include "swag/control.h"
#include "swag/crypto.h"
#include "swag/input.h"
#include "swag/stats.h"
#include "swag/video.h"

namespace swag::host {

class Session {
public:
    Session(const ServerOptions& o, LinuxUdp& sock, const SessionKeys& keys, const Id16& client_id,
            std::string client_name, const SockAddr& addr);
    ~Session();

    uint32_t id() const { return keys_.session_id; }
    const Id16& client_id() const { return client_id_; }
    // Encrypted packet for this session (already matched by session_id). Returns false on auth failure.
    bool on_packet(const OuterHeader& h, const uint8_t* p, size_t n, const SockAddr& from, uint64_t now);
    // Periodic work from the net thread (~every ms).
    void tick(uint64_t now);
    bool ended() const { return ended_; }
    std::string end_reason() const { return end_reason_; }
    void bye(ByeReason r);
    uint64_t last_rx() const { return last_rx_; }

private:
    void on_control(std::vector<ControlMsg>&& msgs, uint64_t now);
    void on_caps(const ClientCaps& c);
    StreamConfig choose_config(const ClientCaps& c) const;
    int desired_color(const ClientCaps& c) const;
    static void hdr_meta_from_caps(const ClientCaps& c, StreamConfig& s);
    uint8_t sync_colour(const SourceSlice& s);
    SourceConfig source_config() const;
    bool start_video(std::string* err);
    void restart_video();
    void start_stream();
    void stop_stream();
    void on_slice(const SourceSlice& s);
    void send_stripe(PacketizedStripe& ps, bool retransmit_flag);
    void seal_send(PacketType t, const uint8_t* p, size_t n, int dscp, uint16_t flags = 0);
    void send_control_now(MsgType t, const std::vector<uint8_t>& body);
    void queue_ctrl(MsgType t, std::vector<uint8_t> body, bool reliable);
    void handle_ack(const FrameAck& a, uint64_t now);
    void handle_nack(const std::vector<NackEntry>& v);
    void check_lost(uint64_t now);
    void send_stats(uint64_t now);
    void on_vsync(const VsyncReport& r);
    void kwin_follow(int want_color);
    void plug_prepare(const ClientCaps& c);
    void plug_restore();
    bool plug_changed_ = false, plug_was_enabled_ = true;
    // The plug switch takes seconds (KWin modeset): it runs on its own thread and the first CLIENT_CAPS is
    // processed from tick() when it is done, so the control channel keeps being served meanwhile.
    std::thread plug_thr_;
    std::atomic<int> plug_state_{0};  // 0 not started, 1 running, 2 done (caps pending), 3 finished
    std::mutex plug_mu_;
    ClientCaps plug_caps_;
    std::string plug_prev_mode_, plug_mode_;
    void on_display_luminance(const DisplayLuminance& d);
    void apply_luminance(uint64_t now);
    // DISPLAY_LUMINANCE: newest pending report, applied at most every 200 ms (no IDR per slider step)
    std::mutex lum_mu_;
    bool lum_pending_ = false, lum_have_seq_ = false;
    uint16_t lum_seq_ = 0;
    DisplayLuminance lum_;
    uint64_t lum_applied_at_ = 0, lum_reports_ = 0, lum_applies_ = 0;
    bool kwin_hdr_restore_ = false;  // we switched KWin's HDR off on the connector: switch it back on
    void on_audio(const uint8_t* p, size_t n, uint64_t t);

    const ServerOptions& o_;
    LinuxUdp& sock_;
    SessionKeys keys_;
    Id16 client_id_;
    std::string client_name_;
    std::mutex addr_mu_;
    SockAddr addr_;
    Aead tx_, rx_;
    ReplayWindow replay_;
    std::atomic<uint32_t> seq_{1};
    std::mutex ctrl_mu_;
    ControlChannel ctrl_;
    ClientCaps caps_;
    std::mutex cfg_mu_;  // cfg_ + caps_ (written on the net thread, read on the source thread)
    StreamConfig cfg_;
    int color_mode_ = 1;          // desired: 0 auto, 1 SDR, 2 HDR (swag::ColorMode)
    uint8_t cur_config_id_ = 1;   // source thread only
    bool have_caps_ = false;
    std::atomic<bool> streaming_{false};
    std::atomic<bool> ended_{false};
    std::string end_reason_;
    std::atomic<uint64_t> last_rx_{0};

    // video
    std::unique_ptr<FrameSource> src_;
    std::mutex cc_mu_;
    SftCc cc_;
    std::atomic<uint32_t> applied_kbps_{0};
    std::mutex vid_mu_;  // packetiser, repair buffer, in-flight frames
    VideoPacketizer pk_;
    struct InFlight {
        uint64_t first_send = 0, last_send = 0;
        uint32_t bytes = 0;
        bool complete_sent = false, acked = false, lost = false;
        FrameTiming timing;
    };
    std::map<uint32_t, InFlight> inflight_;
    std::map<uint32_t, std::vector<PacketizedStripe>> repair_;
    bool have_ack_ = false;
    uint32_t newest_acked_ = 0;
    uint32_t fid_base_ = 0;  // wire frame id = source frame id + fid_base_ (grows on source restart)
    uint32_t last_fid_ = 0;
    double ack_delay_us_ = 6000;
    uint64_t pace_next_ns_ = 0;
    std::vector<uint8_t> seal_buf_;

    // input + audio
    std::unique_ptr<InputInjector> injector_;
    std::unique_ptr<InputApplier> applier_;
    std::unique_ptr<AudioCapture> audio_;
    uint32_t audio_seq_ = 0;
    std::vector<uint8_t> prev_opus_;
    std::mutex audio_mu_;

    // stats
    uint64_t next_stats_ = 0, frames_sent_ = 0, idr_ = 0, bytes_sent_window_ = 0, nack_repairs_ = 0;
    uint64_t stats_window_start_ = 0;
    Percentiles send_us_{2048}, input_lat_us_{2048};
    ClientStats last_client_stats_;
    LossReport last_loss_;
    FILE* csv_ = nullptr;
    FILE* cc_csv_ = nullptr;
    double cc_qd_ = 0, cc_trend_ = 0;
    uint64_t cc_act_[4] = {}, cc_act_prev_[4] = {};
    int cc_minp_ = 1;
    // phase alignment
    uint64_t vsync_reports_ = 0, phase_shifts_ = 0;
    int32_t last_margin_us_ = 0;
    double phase_shift_total_us_ = 0;
    bool phase_warned_ = false;
    bool marker_on_ = false;
    uint64_t markers_ = 0;  // harness: pad slot 15 A presses seen
    uint64_t created_ = 0;
};

}  // namespace swag::host
