#include "swag/clock.h"

#include <time.h>

#include <algorithm>
#include <cmath>
#include <vector>

namespace swag {

uint64_t now_ns() {
    timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return uint64_t(ts.tv_sec) * 1000000000ull + uint64_t(ts.tv_nsec);
}
uint64_t now_us() { return now_ns() / 1000; }

void ClockSync::add(uint64_t t1, uint64_t t2, uint64_t t3, uint64_t t4) {
    int64_t rtt = int64_t(t4 - t1) - int64_t(t3 - t2);
    if (rtt < 0) rtt = 0;
    int64_t off = (int64_t(t2 - t1) + int64_t(t3 - t4)) / 2;
    samples_.push_back({(t1 + t4) / 2, off, rtt});
    last_rtt_ = rtt;
    srtt_ = srtt_ == 0 ? double(rtt) : 0.875 * srtt_ + 0.125 * double(rtt);
    while (!samples_.empty() && samples_.back().local - samples_.front().local > window_) samples_.pop_front();
    count_ = samples_.size();
    refit();
}

void ClockSync::refit() {
    // Keep the lowest-RTT 10 % (at least 3, at most all) and fit offset = a + b * (t - base).
    std::vector<Sample> v(samples_.begin(), samples_.end());
    std::sort(v.begin(), v.end(), [](const Sample& a, const Sample& b) { return a.rtt < b.rtt; });
    min_rtt_ = v.front().rtt;
    size_t keep = std::max<size_t>(std::min<size_t>(3, v.size()), v.size() / 10);
    v.resize(keep);
    base_t_ = samples_.front().local;
    double sx = 0, sy = 0, sxx = 0, sxy = 0;
    double mn = 1e18, mx = -1e18;
    for (auto& s : v) {
        double x = double(int64_t(s.local - base_t_)) * 1e-6;  // seconds
        double y = double(s.offset);
        sx += x, sy += y, sxx += x * x, sxy += x * y;
        mn = std::min(mn, y), mx = std::max(mx, y);
    }
    double n = double(v.size());
    double den = n * sxx - sx * sx;
    // Need enough time spread for a stable drift estimate.
    if (v.size() >= 5 && den > 1e-9 && (samples_.back().local - samples_.front().local) > 2'000'000) {
        double b = (n * sxy - sx * sy) / den;  // µs per second
        b = std::clamp(b, -500.0, 500.0);      // |drift| <= 500 ppm
        slope_ = b * 1e-6;
        base_offset_ = (sy - b * sx) / n;
    } else {
        slope_ = 0;
        base_offset_ = sy / n;
    }
    spread_ = mx - mn;
}

double ClockSync::offset_at(uint64_t at) const {
    return base_offset_ + slope_ * double(int64_t(at - base_t_));
}

uint64_t ClockSync::peer_to_local(uint64_t peer_us) const {
    // local = peer - offset(local) ~ peer - offset(peer - offset)
    double off = offset_at(peer_us - uint64_t(int64_t(base_offset_)));
    return uint64_t(int64_t(peer_us) - int64_t(std::llround(off)));
}
uint64_t ClockSync::local_to_peer(uint64_t local_us) const {
    return uint64_t(int64_t(local_us) + int64_t(std::llround(offset_at(local_us))));
}

}  // namespace swag
