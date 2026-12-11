#include "swag/congestion.h"

#include <algorithm>
#include <cmath>

namespace swag {

SftCc::SftCc(CcConfig c) : cfg_(c), rate_bps_(double(c.start_kbps) * 1000) {}

uint64_t SftCc::pacing_bps() const {
    double p = cest_bps_ > 0 ? cfg_.probe_gain * cest_bps_ : double(cfg_.link_cap_bps);
    // Never pace so slowly that a frame cannot leave within the air-time budget.
    p = std::max(p, rate_bps_ / cfg_.airtime_budget);
    // Floor: pacing tied to a low capacity estimate keeps trains slow, so the estimate can never rise again
    // (Odin run, KMS HDR: C_est stuck at 79 Mbit/s -> rate capped at 35 Mbit/s).
    p = std::max(p, double(cfg_.min_pacing_bps));
    return uint64_t(std::min(p, double(cfg_.link_cap_bps)));
}

uint32_t SftCc::max_frame_bytes() const {
    double c = cest_bps_ > 0 ? cest_bps_ : double(cfg_.link_cap_bps);
    double b = c / 8.0 * cfg_.airtime_budget / cfg_.fps;
    // At least 2x the average frame so ordinary frame-size variation is not clipped.
    b = std::max(b, 2.0 * rate_bps_ / 8.0 / cfg_.fps);
    return uint32_t(b);
}

void SftCc::on_loss(const LossReport& l) {
    if (have_loss_) {
        // Clients before the finalized LossTracker could report a shrinking lost_total (late reorders): never
        // let that wrap into a huge loss.
        uint32_t dl = diff32(l.lost_total, last_lost_) > 0 ? l.lost_total - last_lost_ : 0;
        uint32_t dr = diff32(l.rx_total, last_rx_) > 0 ? l.rx_total - last_rx_ : 0;
        double r = (dl + dr) ? double(dl) / double(dl + dr) : 0.0;
        loss_ewma_ = 0.7 * loss_ewma_ + 0.3 * r;
        loss_recent_ = dl > 0;
    }
    have_loss_ = true;
    last_lost_ = l.lost_total;
    last_rx_ = l.rx_total;
    fec_ = std::clamp(0.05 + 3.0 * loss_ewma_, 0.05, 0.30);
    // Bursty loss: a block needs at least as many parity shards as a typical burst is long.
    burst_ewma_ = 0.8 * burst_ewma_ + 0.2 * double(l.max_burst);
    min_parity_ = std::clamp(int(std::lround(burst_ewma_)), 1, 8);
}

void SftCc::on_uplink_sample(uint64_t host_rx_us, uint64_t client_tx_us) {
    // u = host clock - client clock + uplink delay. Its minima over time follow the clock drift (uplink is light).
    const int64_t u = int64_t(host_rx_us) - int64_t(client_tx_us);
    const int64_t t = int64_t(host_rx_us);
    if (ubuckets_.empty() || t - ubuckets_.back().t >= 250'000) ubuckets_.push_back({t, u});
    else ubuckets_.back().d = std::min(ubuckets_.back().d, u);
    while (!ubuckets_.empty() && t - ubuckets_.front().t > 10'000'000) ubuckets_.pop_front();
    if (ubuckets_.size() < 8) return;
    double n = double(ubuckets_.size()), mx = 0, my = 0;
    const double t0 = double(ubuckets_.front().t), u0 = double(ubuckets_.front().d);
    for (auto& b : ubuckets_) mx += double(b.t) - t0, my += double(b.d) - u0;
    mx /= n, my /= n;
    double sxx = 0, sxy = 0;
    for (auto& b : ubuckets_) {
        double x = double(b.t) - t0 - mx, y = double(b.d) - u0 - my;
        sxx += x * x, sxy += x * y;
    }
    // d (downlink, client - host) drifts opposite to u (host - client).
    if (sxx > 0) drift_ = std::clamp(-sxy / sxx, -200e-6, 200e-6);
}

void SftCc::on_train(const TrainReport& t) {
    const double interval_us = 1e6 / cfg_.fps;
    const double ts = double(diff32(t.last_send, t.first_send));
    const double tr = double(diff32(t.last_rx, t.first_rx));
    const int32_t d = diff32(t.first_rx, t.first_send);  // one-way delay + clock offset

    // Baseline = drift-corrected windowed minimum of d over ~10 s. Host and client clocks drift (64 ppm measured
    // Odin <-> PC = 0.64 ms per 10 s), and a plain 10 s minimum lags that drift, which reads as standing queue.
    // The drift comes from the uplink clock pings (on_uplink_sample), never from the video delays themselves: a
    // slowly building video queue must not be explained away as drift.
    if (!have_t_) {
        have_t_ = true;
        last_rx_ts_ = t.first_rx;
    }
    t_us_ += diff32(t.first_rx, last_rx_ts_);
    last_rx_ts_ = t.first_rx;
    if (buckets_.empty() || t_us_ - buckets_.back().t >= 250'000) buckets_.push_back({t_us_, d});
    else buckets_.back().d = std::min(buckets_.back().d, d);
    while (!buckets_.empty() && t_us_ - buckets_.front().t > 10'000'000) buckets_.pop_front();
    double base = 1e18;
    for (auto& b : buckets_) base = std::min(base, double(b.d) - drift_ * double(b.t));
    base += drift_ * double(t_us_);
    // Jitter filter: a standing queue persists over several frames, jitter does not -> min over the last 4.
    raw_.push_back(std::max(0.0, double(d) - base));
    if (raw_.size() > 4) raw_.pop_front();
    qd_ = *std::min_element(raw_.begin(), raw_.end());

    qhist_.push_back(qd_);
    if (qhist_.size() > 16) qhist_.pop_front();
    trend_ = 0;
    if (qhist_.size() >= 4) {
        double n = double(qhist_.size()), sx = 0, sy = 0, sxx = 0, sxy = 0;
        for (size_t i = 0; i < qhist_.size(); ++i) {
            double x = double(i), y = qhist_[i];
            sx += x, sy += y, sxx += x * x, sxy += x * y;
        }
        double den = n * sxx - sx * sx;
        if (den > 0) trend_ = (n * sxy - sx * sy) / den;
    }

    // Capacity from the dispersion of the train, when the bottleneck stretched it. Jitter and interference
    // only ever make a train look slower, so keep the max over a short window (~0.5 s) of samples.
    if (t.pkts_rx >= 8 && tr > 0) {  // small trains: Wi-Fi per-burst overhead dominates Tr
        double sample = double(t.bytes_rx) * 8.0 * 1e6 / tr;
        if (tr > ts * 1.1 + 50) {
            csamples_.push_back({t.first_rx, sample});
            frames_since_stretch_ = 0;
        } else if (++frames_since_stretch_ > 8 && cest_bps_ > 0) {
            // Not stretched: the link is at least as fast as we paced; let the estimate grow (probe).
            csamples_.push_back({t.first_rx, std::min(std::max(sample, cest_bps_), cest_bps_ * 1.05)});
        }
        while (!csamples_.empty() && diff32(t.first_rx, csamples_.front().at) > 500'000) csamples_.pop_front();
        if (!csamples_.empty()) {
            double mx = 0;
            for (auto& c : csamples_) mx = std::max(mx, c.bps);
            cest_bps_ = mx;
        }
    }

    const double bur = tr / interval_us;  // fraction of the frame interval the train occupied
    double cap = double(cfg_.max_kbps) * 1000;
    if (cest_bps_ > 0) cap = std::min(cap, cest_bps_ * cfg_.airtime_budget);

    // Per-frame steps (one report per frame, 120/s). Cuts on delay: -15 % (or straight to the capacity budget)
    // at most every 2 frames, but one congestion episode (cuts less than 200 ms apart) may not go below half the
    // rate it started at, unless the capacity estimate itself is lower (stretched trains) or there is loss.
    // Without that floor a Wi-Fi pause (Odin runs: ~107 ms report gap, capacity estimate unchanged at ~280
    // Mbit/s) compounded the cuts down to the 5 Mbit/s minimum, because the frames still in flight keep
    // reporting the old backlog. Recovery: while the queue is clear, close 4 % of the gap to the capacity budget
    // per frame (~0.2 s time constant) or +0.5 %, whichever is larger.
    ++since_cut_;
    const double budget = std::min(cap, double(cfg_.max_kbps) * 1000);
    auto cut = [&](double to, bool hard) {
        if (since_cut_ < 2) return;
        if (since_cut_ >= 24) episode_start_ = rate_bps_;  // new congestion episode
        double floor = hard ? 0.0 : std::min(0.5 * episode_start_, cest_bps_ > 0 ? 0.9 * cest_bps_ * cfg_.airtime_budget : 0.0);
        if (!hard && cest_bps_ <= 0) floor = 0.5 * episode_start_;
        rate_bps_ = std::max(std::min(rate_bps_, to), std::min(floor, rate_bps_));
        since_cut_ = 0;
    };
    if (loss_recent_ && trend_ > 20) {
        cut(std::min(rate_bps_ * 0.85, cest_bps_ > 0 ? 0.7 * cest_bps_ * cfg_.airtime_budget : rate_bps_), true);
        last_ = Action::Congested;
    } else if (qd_ > 2 * cfg_.qd_target_us) {
        // A standing queue: go below what the link delivered (stretched-train capacity estimate) at once.
        cut(std::min(rate_bps_ * 0.85, cest_bps_ > 0 ? 0.9 * cest_bps_ * cfg_.airtime_budget : rate_bps_), false);
        last_ = Action::Congested;
    } else if (qd_ > cfg_.qd_target_us || trend_ > 50) {
        rate_bps_ *= 0.98;
        last_ = Action::Decrease;
    } else if (bur < cfg_.airtime_budget && trend_ < 20) {
        double up = rate_bps_ * 0.005;
        if (qd_ < cfg_.qd_target_us / 2 && rate_bps_ < budget) up = std::max(up, 0.04 * (budget - rate_bps_));
        rate_bps_ += up;
        last_ = Action::Increase;
    } else {
        last_ = Action::Hold;
    }
    counts_[int(last_)]++;
    loss_recent_ = false;
    rate_bps_ = std::clamp(rate_bps_, double(cfg_.min_kbps) * 1000, std::max(cap, double(cfg_.min_kbps) * 1000));
}

}  // namespace swag
