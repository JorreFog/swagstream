#include "session.h"

#include <android/log.h>

#include <chrono>
#include <cstdio>
#include <random>

#define LOG_TAG "swagsession"
#define LOGI(...) __android_log_print(ANDROID_LOG_INFO, LOG_TAG, __VA_ARGS__)

namespace swag::android {

namespace {
std::mutex g_err_mu;
std::string g_err;
}  // namespace

void set_last_error(const std::string& e) {
    std::lock_guard lk(g_err_mu);
    g_err = e;
}
std::string last_error() {
    std::lock_guard lk(g_err_mu);
    return g_err;
}

Session::Session() {
    input_ = std::make_unique<InputSender>([this](const uint8_t* p, size_t n) { send_input_payload(p, n); });
}

Session::~Session() {
    harness_stop();
    if (input_) input_->stop();
    std::lock_guard lk(win_mu_);
    if (window_) ANativeWindow_release(window_);
}

void Session::set_surface(ANativeWindow* win) {
    std::lock_guard lk(win_mu_);
    if (window_) ANativeWindow_release(window_);
    window_ = win;
    if (window_) ANativeWindow_acquire(window_);
}

bool Session::start() {
    input_->start();
    return true;
}

void Session::stop() {
    harness_stop();
    input_->stop();
    state_ = SessionState::Ended;
}

std::string Session::stats_line() { return "connecting"; }

int64_t Session::ms_since_frame_change() const {
    const int64_t last = last_frame_change_us_.load();
    if (last == 0) return 0;
    return (mono_ns() / 1000 - last) / 1000;
}

// ---- latency harness (03 §7.2): toggle gamepad A at a jittered period through the real input path ----

bool Session::harness_start(int period_ms, int count) {
    harness_stop();
    if (period_ms <= 0) return false;
    h_run_ = true;
    h_thr_ = std::thread([this, period_ms, count] {
        std::mt19937 rng(1234);
        std::uniform_int_distribution<int> jitter(0, period_ms / 2);
        bool a = false;
        for (int i = 0; i < count && h_run_; ++i) {
            std::this_thread::sleep_for(std::chrono::milliseconds(period_ms + jitter(rng)));
            if (!h_run_) break;
            a = !a;
            const int64_t t0 = mono_ns();
            {
                std::lock_guard lk(h_mu_);
                h_pending_inject_us_ = t0 / 1000;
                h_marker_expect_ = a;
                h_samples_.push_back(HarnessSample{++h_n_, 0, t0 / 1000, 0, 0, 0});
            }
            // slot 15 = the harness pad, so a real pad on slot 0 is untouched; the host probe app reads any pad's A
            input_->gamepad(15, 1, a ? 1u : 0u, 0, 0, 0, 0, 0, 0, t0);
        }
        h_run_ = false;
    });
    LOGI("harness: period %d ms, %d samples", period_ms, count);
    return true;
}

void Session::harness_stop() {
    h_run_ = false;
    if (h_thr_.joinable()) h_thr_.join();
}

void Session::on_marker(uint32_t frame_id, bool marker_on, int64_t t_detect_us, int64_t t_present_us) {
    std::lock_guard lk(h_mu_);
    if (h_samples_.empty()) return;
    HarnessSample& s = h_samples_.back();
    if (s.t_detect_us == 0 && marker_on == h_marker_expect_) {
        s.t_detect_us = t_detect_us;
        s.t_present_us = t_present_us;
        s.frame_id = frame_id;
    }
}

bool Session::dump_csv(const std::string& dir) {
    std::lock_guard lk(h_mu_);
    const std::string path = dir + "/harness.csv";
    FILE* f = std::fopen(path.c_str(), "w");
    if (!f) return false;
    std::fprintf(f, "n,t_inject_us,t_detect_us,t_present_us,frame_id,inject_to_detect_ms,inject_to_present_ms\n");
    for (const auto& s : h_samples_) {
        const double d = s.t_detect_us ? (s.t_detect_us - s.t_inject_us) / 1000.0 : -1;
        const double p = s.t_present_us ? (s.t_present_us - s.t_inject_us) / 1000.0 : -1;
        std::fprintf(f, "%u,%lld,%lld,%lld,%u,%.3f,%.3f\n", s.n, (long long)s.t_inject_us, (long long)s.t_detect_us,
                     (long long)s.t_present_us, s.frame_id, d, p);
    }
    std::fclose(f);
    LOGI("harness: wrote %zu samples to %s", h_samples_.size(), path.c_str());
    return true;
}

// ---- offline loopback session (no host): counts input, used for device smoke tests ----

namespace {
class OfflineSession final : public Session {
public:
    OfflineSession() { state_ = SessionState::Streaming; }
    std::string stats_line() override {
        char b[160];
        std::snprintf(b, sizeof b, "offline · input changes %llu · packets %llu · %llu B",
                      (unsigned long long)input_->changes(), (unsigned long long)input_->packets_sent(),
                      (unsigned long long)bytes_.load());
        return b;
    }
protected:
    void send_input_payload(const uint8_t*, size_t n) override { bytes_ += n; }
private:
    std::atomic<uint64_t> bytes_{0};
};
}  // namespace

std::unique_ptr<Session> make_protocol_session(const ConnectParams& p, std::string* err);  // session_net.cpp

std::unique_ptr<Session> Session::connect(const ConnectParams& p, std::string* err) {
    if (p.address == "offline") return std::make_unique<OfflineSession>();
    return make_protocol_session(p, err);
}

}  // namespace swag::android
