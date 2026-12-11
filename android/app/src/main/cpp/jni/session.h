// Client session glue (owner: android-app): drives common/'s protocol client, the video path (swag_video.h)
// and audio, and owns input + the latency harness. Without common/ only the "offline" loopback session exists
// (address "offline"): input is built and counted but not sent; used to smoke-test the app on the device.
#pragma once
#include <android/native_window.h>

#include <atomic>
#include <cstdint>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "input_sender.h"

namespace swag::android {

struct ConnectParams {
    std::string address;
    int port = 9900;
    uint8_t client_id[16]{};
    uint8_t host_id[16]{};
    std::vector<uint8_t> pair_key;   // 32 bytes
    // caps from Kotlin (see StreamActivity.connect)
    int display_w = 1920, display_h = 1080, refresh_mhz = 120000;
    int want_w = 1920, want_h = 1080, want_fps_mhz = 120000;
    int codec = 1, bit_depth = 10, bitrate_kbps = 0, hdr = 0;
    int panel_max_nits = 0, panel_min_millinits = 0, audio_channels = 2;
};

enum class SessionState : int { Connecting = 0, Streaming = 1, Reconnecting = 2, Ended = 3 };

// One latency-harness sample (03 §7.2): synthetic input at t0, marker seen in a decoded frame at t_detect,
// that frame's present at t_present. All client CLOCK_MONOTONIC µs. Filled by the harness + video callbacks.
struct HarnessSample {
    uint32_t n = 0;
    uint32_t input_seq = 0;
    int64_t t_inject_us = 0;
    int64_t t_detect_us = 0;
    int64_t t_present_us = 0;
    uint32_t frame_id = 0;
};

class Session {
public:
    static std::unique_ptr<Session> connect(const ConnectParams& p, std::string* err);
    virtual ~Session();

    virtual void set_surface(ANativeWindow* win);   // takes a reference; nullptr releases
    virtual bool start();
    virtual void stop();
    virtual std::string stats_line();
    SessionState state() const { return state_.load(); }
    int64_t ms_since_frame_change() const;
    bool dump_csv(const std::string& dir);

    InputSender& input() { return *input_; }

    virtual bool harness_start(int period_ms, int count);
    void harness_stop();

protected:
    Session();
    virtual void send_input_payload(const uint8_t* p, size_t n) = 0;
    // extra per-session CSVs (frames, host timing) written next to harness.csv
    virtual bool dump_extra(const std::string&) { return true; }
    // called by the video path when the marker cell flips (frame_id, detect time, present time)
    void on_marker(uint32_t frame_id, bool marker_on, int64_t t_detect_us, int64_t t_present_us);

    std::atomic<SessionState> state_{SessionState::Connecting};
    std::atomic<int64_t> last_frame_change_us_{0};
    std::unique_ptr<InputSender> input_;
    ANativeWindow* window_ = nullptr;
    std::mutex win_mu_;

    // harness
    std::mutex h_mu_;
    std::vector<HarnessSample> h_samples_;
    std::thread h_thr_;
    std::atomic<bool> h_run_{false};
    bool h_marker_expect_ = true;
    int64_t h_pending_inject_us_ = 0;
    uint32_t h_n_ = 0;
};

// thread-local-ish last error for JNI
void set_last_error(const std::string& e);
std::string last_error();

}  // namespace swag::android
