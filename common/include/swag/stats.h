// Small statistics helpers: percentile over a sliding sample window, rate meter.
#pragma once
#include <algorithm>
#include <cstdint>
#include <vector>

namespace swag {

class Percentiles {
public:
    explicit Percentiles(size_t cap = 4096) : cap_(cap) { v_.reserve(cap); }
    void add(double x) {
        if (v_.size() < cap_) v_.push_back(x);
        else v_[pos_++ % cap_] = x;
        ++n_;
    }
    double pct(double p) const {
        if (v_.empty()) return 0;
        std::vector<double> s(v_);
        size_t i = size_t(std::clamp(p, 0.0, 1.0) * double(s.size() - 1) + 0.5);
        std::nth_element(s.begin(), s.begin() + long(i), s.end());
        return s[i];
    }
    double mean() const {
        if (v_.empty()) return 0;
        double t = 0;
        for (double x : v_) t += x;
        return t / double(v_.size());
    }
    size_t size() const { return v_.size(); }
    uint64_t total() const { return n_; }
    void clear() { v_.clear(); pos_ = 0; }

private:
    size_t cap_;
    std::vector<double> v_;
    size_t pos_ = 0;
    uint64_t n_ = 0;
};

}  // namespace swag
