// SFT-CC: frame-train congestion control in the style of Pudica (PROTOCOL.md §7.4, research 03 §5.3).
// Host side. Inputs are the client's TRAIN_REPORT / LOSS_REPORT; outputs the encoder target, the pacing rate,
// the per-frame size cap and the FEC ratio.
#pragma once
#include <cstdint>
#include <deque>

#include "swag/protocol.h"

namespace swag {

struct CcConfig {
    uint32_t min_kbps = 5'000;
    uint32_t max_kbps = 150'000;
    uint32_t start_kbps = 40'000;
    double fps = 120.0;
    double airtime_budget = 0.45;       // max fraction of the frame interval one frame may occupy
    uint64_t link_cap_bps = 1'000'000'000;  // host NIC
    double probe_gain = 1.2;            // pacing = gain * C_est
    uint64_t min_pacing_bps = 250'000'000;  // never pace slower (start-up / small-frame trap)
    double qd_target_us = 2000;         // Wi-Fi channel-access floor is ~0.6 ms p50 / 1 ms p90 (Odin run)
};

class SftCc {
public:
    explicit SftCc(CcConfig c = {});
    void on_train(const TrainReport& t);
    void on_loss(const LossReport& l);
    // Clock ping arrival (CLOCK_PING t1 = client send time, both in µs): drives the clock-drift correction.
    void on_uplink_sample(uint64_t host_rx_us, uint64_t client_tx_us);
    uint32_t target_kbps() const { return uint32_t(rate_bps_ / 1000); }
    uint64_t pacing_bps() const;
    uint32_t max_frame_bytes() const;
    double fec_ratio() const { return fec_; }
    double capacity_kbps() const { return cest_bps_ / 1000; }
    double queue_delay_us() const { return qd_; }
    double trend_us_per_frame() const { return trend_; }
    double drift_ppm() const { return drift_ * 1e6; }
    const CcConfig& config() const { return cfg_; }
    void set_max_kbps(uint32_t k) { cfg_.max_kbps = k; }
    void set_fps(double f) { cfg_.fps = f; }
    enum class Action { Hold, Increase, Decrease, Congested };
    Action last_action() const { return last_; }
    uint64_t action_count(Action a) const { return counts_[int(a)]; }
    int min_parity() const { return min_parity_; }

private:
    CcConfig cfg_;
    double rate_bps_;
    double cest_bps_ = 0;  // 0 = unknown
    double fec_ = 0.05;
    double qd_ = 0, trend_ = 0;
    double loss_ewma_ = 0, burst_ewma_ = 0;
    bool loss_recent_ = false;
    uint32_t last_lost_ = 0, last_rx_ = 0;
    bool have_loss_ = false;
    // drift-corrected windowed minimum of the one-way delay (offset included), 10 s of 250 ms bucket minima
    struct Bucket { int64_t t; int32_t d; };
    std::deque<Bucket> buckets_;
    struct UBucket { int64_t t; int64_t d; };
    std::deque<UBucket> ubuckets_;
    bool have_t_ = false;
    uint32_t last_rx_ts_ = 0;
    int64_t t_us_ = 0;
    double drift_ = 0;
    int since_cut_ = 1000;
    double episode_start_ = 0;  // rate when the current congestion episode began
    std::deque<double> qhist_, raw_;
    struct CSample { uint32_t at; double bps; };
    std::deque<CSample> csamples_;
    int frames_since_stretch_ = 0;
    Action last_ = Action::Hold;
    uint64_t counts_[4] = {};
    int min_parity_ = 1;
};

}  // namespace swag
