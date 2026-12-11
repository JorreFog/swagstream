// swagstreamd core: UDP 9900 media/control/input socket, discovery on 9901, pairing, one streaming session.
#pragma once
#include <atomic>
#include <cstdint>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <thread>

#include "../net/udp_linux.h"
#include "store.h"
#include "swag/clock.h"
#include "swag/congestion.h"
#include "swag/control.h"
#include "swag/crypto.h"
#include "swag/input.h"
#include "swag/protocol.h"
#include "swag/video.h"

namespace swag::host {

enum class SourceKind { Kms, TestPattern, Synthetic };
enum class HdrMode { Auto, On, Off };

struct ServerOptions {
    uint16_t port = kDefaultMediaPort;
    bool discovery = true;
    std::string config_dir;  // default ~/.config/swagstream
    bool allow_pairing = true;
    std::string fixed_pin;   // testing only: use this PIN instead of a random one

    SourceKind source = SourceKind::Kms;
    std::string connector = "HDMI-A-1";
    uint32_t width = 0, height = 0;  // 0 = from client caps (display size)
    uint32_t fps = 120;
    bool ten_bit = true;
    HdrMode hdr = HdrMode::Auto;  // Auto/On: HDR10 when the client can and wants it; Off: always SDR
    int slices = 4;
    bool subframe = false;
    int preset = 1;
    uint32_t start_kbps = 60000;
    uint32_t max_kbps = 150000;
    bool cc = true;             // false: fixed bitrate = start_kbps
    double fec_ratio = -1;      // < 0: adaptive; >= 0: fixed ratio
    double pace_mbps = 0;       // 0 = from CC; > 0 fixed pacing rate
    bool audio = true;
    bool input = true;
    std::string csv_path;       // per-frame host timing CSV
    std::string cc_csv_path;    // per-TRAIN_REPORT congestion-control trace CSV
    bool verbose = false;
    bool rt = true;
    float sdr_white_nits = 0;   // HDR scan-out -> SDR stream: SDR white (0 = KWin's sdr-brightness, else 203)
    float sdr_knee = 1.0f;      // < 1: roll highlights off from knee*white instead of clipping
    // KMS source: switch KWin's HDR on the connector off while the client wants SDR, and back on afterwards
    // (kscreen-doctor). Off by default; the CSC pass converts HDR scan-out to SDR either way.
    bool kwin_hdr_follow = false;
    // KMS source: enable the connector at the client's mode for the session (the stream-displays script switches
    // the plug off at login and after each Vibepollo stream) and undo exactly that at the end.
    bool plug_enable = true;
    bool phase_align = true;    // follow the client's VSYNC_REPORT (sources that can shift their clock)
    int phase_target_us = 500;  // wanted present margin (client sends the p10 margin)             // SCHED_FIFO for the net + synthetic source threads (best effort)
};

class Session;

class Server {
public:
    explicit Server(ServerOptions o);
    ~Server();
    bool init(std::string* err);
    int run();  // blocks until stop()
    void stop() { stop_ = true; }

private:
    void handle_packet(const uint8_t* p, size_t n, const SockAddr& from, uint64_t now);
    void handle_hello(const uint8_t* p, size_t n, const SockAddr& from, uint64_t now);
    void handle_pair_start(const uint8_t* p, size_t n, const SockAddr& from, uint64_t now);
    void handle_pair_response(const uint8_t* p, size_t n, const SockAddr& from, uint64_t now);
    void send_plain(PacketType t, const std::vector<uint8_t>& body, const SockAddr& to, uint32_t session_id = 0);
    void discovery_loop();
    void show_pin(const std::string& pin, const std::string& client_name);
    void end_session(const char* why);

    ServerOptions o_;
    PairingStore store_;
    LinuxUdp sock_;
    std::atomic<bool> stop_{false};
    std::thread disc_thread_;
    std::unique_ptr<Session> session_;

    // HELLO reply cache: client_random hex -> reply packet
    struct HelloCache {
        std::vector<uint8_t> reply;
        uint64_t at = 0;
    };
    std::map<std::string, HelloCache> hello_cache_;
    uint64_t last_reject_us_ = 0;

    struct PendingPair {
        PairingHostState st;
        std::vector<uint8_t> challenge_pkt;
        std::vector<uint8_t> result_pkt;  // PAIR_CONFIRM or PAIR_FAIL once decided
        std::vector<uint8_t> response_body;
        uint64_t created = 0;
    };
    std::map<std::string, PendingPair> pairs_;  // key = client_random hex
    std::vector<uint64_t> pin_times_;
};

}  // namespace swag::host
