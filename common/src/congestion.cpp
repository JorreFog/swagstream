#include "swag/congestion.h"

#include <algorithm>
#include <cmath>

namespace swag {

SftCc::SftCc(CcConfig c) : cfg_(c), rate_bps_(double(c.start_kbps) * 1000) {}

uint64_t SftCc::pacing_bps() const {
    double p = cest_bps_ > 0 ? cfg_.probe_gain * cest_bps_ : double(cfg_.link_cap_bps);
    // Never pace so slowly that a frame cannot leave within the air-time budget.
    p = std::max(p, rate_bps_ / cfg_.airtime_budget);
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

void SftCc::on_train(const TrainReport& t) {
    const double interval_us = 1e6 / cfg_.fps;
    const double ts = double(diff32(t.last_send, t.first_send));
    const double tr = double(diff32(t.last_rx, t.first_rx));
    const int32_t d = diff32(t.first_rx, t.first_send);  // one-way delay + clock offset

    // Windowed min of d over ~10 s (in client µs).
    while (!mins_.empty() && mins_.back().d >= d) mins_.pop_back();
    mins_.push_back({t.first_rx, d});
    while (!mins_.empty() && diff32(t.first_rx, mins_.front().at) > 10'000'000) mins_.pop_front();
    // Jitter filter: a standing queue persists over several frames, jitter does not -> min over the last 4.
    raw_.push_back(double(d - mins_.front().d));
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
    if (t.pkts_rx >= 6 && tr > 0) {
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

    if (loss_recent_ && trend_ > 20) {
        rate_bps_ = std::min(rate_bps_ * 0.85, cest_bps_ > 0 ? 0.7 * cest_bps_ * cfg_.airtime_budget : rate_bps_);
        last_ = Action::Congested;
    } else if (qd_ > 2 * cfg_.qd_target_us) {
        rate_bps_ *= 0.85;
        last_ = Action::Congested;
    } else if (qd_ > cfg_.qd_target_us || trend_ > 50) {
        rate_bps_ *= 0.97;
        last_ = Action::Decrease;
    } else if (bur < cfg_.airtime_budget && trend_ < 20) {
        rate_bps_ *= 1.05;
        last_ = Action::Increase;
    } else {
        last_ = Action::Hold;
    }
    counts_[int(last_)]++;
    loss_recent_ = false;
    rate_bps_ = std::clamp(rate_bps_, double(cfg_.min_kbps) * 1000, std::max(cap, double(cfg_.min_kbps) * 1000));
}

}  // namespace swag
