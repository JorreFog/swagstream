// Portable client side of the protocol: pairing, handshake, receive + reassembly, feedback (ACK, train
// reports, loss, NACK), clock sync, input sending. Used by swag-recv (PC) and the Android client (via JNI).
#pragma once
#include <atomic>
#include <functional>
#include <vector>
#include <memory>
#include <mutex>
#include <string>

#include "swag/clock.h"
#include "swag/control.h"
#include "swag/crypto.h"
#include "swag/input.h"
#include "swag/net.h"
#include "swag/protocol.h"
#include "swag/video.h"

namespace swag {

struct ClientIdentity {
    Id16 client_id{};
    std::string name = "swag-client";
};

struct PairedHost {
    Id16 host_id{};
    std::string name;
    Key32 pair_key{};
};

// Blocking pairing exchange. pin_provider is called once the host has shown its PIN (return "" to abort).
// Returns the paired host on success; err receives a reason on failure.
std::optional<PairedHost> pair_with_host(const SockAddr& host, const ClientIdentity& me,
                                         const std::function<std::string()>& pin_provider, std::string* err,
                                         int timeout_ms = 120000);

// Broadcast discovery for `wait_ms`; calls on_host for each answer.
void discover_hosts(const Id16& client_id, int wait_ms,
                    const std::function<void(const DiscoveryAnnounce&, const SockAddr&)>& on_host);

// Packet loss from outer-header seq numbers. Seq is shared by all packet types, which travel in different Wi-Fi
// access categories (video AF41 = AC_VI, audio/control EF/CS6 = AC_VO) and so overtake each other: a gap only
// counts as loss once it is still open one report interval later (finalize()), and bursts are runs of seqs
// that never arrived. lost() is monotonic.
struct LossTracker {
    static constexpr uint32_t kRing = 1u << 15;
    bool any = false;
    uint32_t highest = 0, rx = 0, reordered = 0, too_late = 0;
    uint32_t first = 0;
    uint32_t fin = 0;          // next seq to finalize
    uint32_t lost_final = 0;   // seqs finalized as missing
    uint32_t run = 0;          // current missing run (carries over finalize calls)
    uint16_t max_burst = 0;    // longest finalized missing run since the last report
    std::vector<uint8_t> got = std::vector<uint8_t>(kRing, 0);
    void on_seq(uint32_t seq);
    void finalize(uint32_t upto);  // decide all seqs before `upto`
    uint32_t lost() const { return lost_final; }
};

class ClientSession {
public:
    enum class State { Idle, Handshaking, Configured, Streaming, Closed, Failed };
    struct Callbacks {
        std::function<void(const StreamConfig&)> on_config;  // called before START is sent
        std::function<void(const CompletedFrame&)> on_frame;
        std::function<void(const CompletedStripe&)> on_stripe;
        std::function<void(const AudioPacket&, uint64_t rx_us)> on_audio;
        std::function<void(const FrameTiming&)> on_frame_timing;
        std::function<void(const HostStats&)> on_host_stats;
        std::function<void(const Rumble&)> on_rumble;
        std::function<void(const HdrMetadataMsg&)> on_hdr_metadata;  // static HDR metadata changed in-config
        std::function<void(State, const std::string&)> on_state;
        std::function<ClientStats()> client_stats;  // polled at 1 Hz (optional)
    };
    struct Options {
        SockAddr host;
        ClientIdentity me;
        PairedHost paired;
        ClientCaps caps;
        bool nack = true;
        bool separate_input_socket = false;
    };

    ClientSession(Options o, Callbacks cb);
    ~ClientSession();
    // Runs the session until stop() or failure. Returns the final state.
    State run();
    void stop() { stop_ = true; }
    State state() const { return state_; }

    // Thread-safe input entry points (send immediately; the loop repeats + keeps alive).
    void send_gamepad(uint8_t index, const GamepadState& s);
    void send_mouse(const MouseState& s);
    void send_keyboard(const KeyboardState& s);
    void send_touch(const TouchState& s);
    void request_idr();
    // REQUEST_CONFIG (PROTOCOL §7.2): fields left 0 = no preference. HDR toggle: transfer 16 = HDR10 PQ, 1 = SDR.
    void request_config(const StreamConfig& want);
    // Re-send capabilities mid-session (e.g. HDR setting or display changed). If the host's choice of colour
    // space changes it answers with a new STREAM_CONFIG (on_config) followed by an IDR; no reconnect.
    void update_caps(const ClientCaps& c);
    void set_hdr_pref(HdrPref p);
    void send_vsync_report(const VsyncReport& r);
    // Panel luminance changed (brightness slider): reliable, host retargets tone-mapping without an IDR. seq is
    // filled in here.
    void send_display_luminance(DisplayLuminance d);

    // Stats access (thread-safe snapshots).
    ReassemblerStats video_stats() const;
    double clock_offset_us() const;  // host - client
    double rtt_us() const;
    uint32_t lost_packets() const;
    uint64_t auth_failures() const { return auth_fail_; }
    StreamConfig config() const;

private:
    std::atomic<uint32_t> lum_seq_{0};
    bool handshake();
    void send_encrypted(PacketType t, const uint8_t* p, size_t n, bool input_socket, uint16_t flags = 0);
    void flush_control(uint64_t now);
    void queue_ctrl(MsgType t, std::vector<uint8_t> body, bool reliable);
    void handle_packet(const uint8_t* p, size_t n, uint64_t now);
    void handle_control(std::vector<ControlMsg>&& msgs, uint64_t now);
    void send_input_payload(const std::vector<uint8_t>& payload);
    void set_state(State s, const std::string& msg);

    Options o_;
    Callbacks cb_;
    std::unique_ptr<UdpSocket> sock_, input_sock_;
    SessionKeys keys_;
    Aead tx_, rx_;
    ReplayWindow replay_;
    std::mutex send_mu_;
    uint32_t seq_ = 1;
    std::mutex ctrl_mu_;
    ControlChannel ctrl_;
    ReassemblerStats vstats_;
    uint32_t newest_valid_ = 0;
    std::unique_ptr<VideoReassembler> reasm_;
    ClockSync clock_;
    LossTracker loss_;
    uint32_t loss_fin_upto_ = 0;
    mutable std::mutex mu_;  // protects stats snapshots, config, input sender
    InputSender input_{2};
    std::vector<uint8_t> last_input_;
    uint64_t input_repeat_at_ = 0, last_input_sent_ = 0;
    StreamConfig cfg_;
    std::atomic<bool> stop_{false};
    std::atomic<State> state_{State::Idle};
    std::atomic<uint64_t> auth_fail_{0};
    uint64_t last_rx_ = 0;
    uint32_t ping_id_ = 0;
    std::map<uint32_t, uint64_t> pings_;
    uint64_t start_us_ = 0;
};

}  // namespace swag
