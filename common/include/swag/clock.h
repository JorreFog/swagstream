// Monotonic time and NTP-style clock sync (PROTOCOL.md §0, §7.6).
#pragma once
#include <cstdint>
#include <deque>

namespace swag {

uint64_t now_us();  // CLOCK_MONOTONIC in µs
uint64_t now_ns();
inline uint32_t ts32(uint64_t us) { return uint32_t(us); }

// Estimates offset (peer - self) and drift from 4-timestamp samples.
class ClockSync {
public:
    struct Sample {
        uint64_t local;  // midpoint (t1 + t4) / 2, local clock
        int64_t offset;  // peer - self, µs
        int64_t rtt;     // µs
    };
    explicit ClockSync(uint64_t window_us = 20'000'000) : window_(window_us) {}
    // t1, t4 on the local clock, t2, t3 on the peer clock (µs).
    void add(uint64_t t1, uint64_t t2, uint64_t t3, uint64_t t4);
    bool valid() const { return count_ >= 3; }
    // Offset (peer - self) in µs at local time `at`.
    double offset_at(uint64_t at) const;
    double drift_ppm() const { return slope_ * 1e6; }
    int64_t min_rtt() const { return min_rtt_; }
    int64_t last_rtt() const { return last_rtt_; }
    double srtt() const { return srtt_; }
    // Spread (max - min) of the offsets of the filtered samples, a rough uncertainty bound.
    double uncertainty_us() const { return spread_; }
    uint64_t peer_to_local(uint64_t peer_us) const;
    uint64_t local_to_peer(uint64_t local_us) const;

private:
    void refit();
    uint64_t window_;
    std::deque<Sample> samples_;
    size_t count_ = 0;
    double base_offset_ = 0, slope_ = 0, spread_ = 0;
    uint64_t base_t_ = 0;
    int64_t min_rtt_ = 0, last_rtt_ = 0;
    double srtt_ = 0;
};

}  // namespace swag
