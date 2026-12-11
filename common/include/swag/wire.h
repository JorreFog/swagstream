// Little-endian load/store helpers and bounded byte reader/writer (PROTOCOL.md §0).
#pragma once
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <span>
#include <vector>

namespace swag {

inline void st8(uint8_t* p, uint8_t v) { p[0] = v; }
inline void st16(uint8_t* p, uint16_t v) { p[0] = uint8_t(v); p[1] = uint8_t(v >> 8); }
inline void st32(uint8_t* p, uint32_t v) { for (int i = 0; i < 4; ++i) p[i] = uint8_t(v >> (8 * i)); }
inline void st64(uint8_t* p, uint64_t v) { for (int i = 0; i < 8; ++i) p[i] = uint8_t(v >> (8 * i)); }
inline uint8_t ld8(const uint8_t* p) { return p[0]; }
inline uint16_t ld16(const uint8_t* p) { return uint16_t(p[0] | (p[1] << 8)); }
inline uint32_t ld32(const uint8_t* p) {
    return uint32_t(p[0]) | (uint32_t(p[1]) << 8) | (uint32_t(p[2]) << 16) | (uint32_t(p[3]) << 24);
}
inline uint64_t ld64(const uint8_t* p) { return uint64_t(ld32(p)) | (uint64_t(ld32(p + 4)) << 32); }

// Serial-number comparison for 32-bit wrapping counters/timestamps.
inline int32_t diff32(uint32_t a, uint32_t b) { return int32_t(a - b); }
inline bool newer32(uint32_t a, uint32_t b) { return diff32(a, b) > 0; }

// Appends to a std::vector.
class Writer {
public:
    explicit Writer(std::vector<uint8_t>& out) : out_(out) {}
    void u8(uint8_t v) { out_.push_back(v); }
    void u16(uint16_t v) { size_t o = grow(2); st16(&out_[o], v); }
    void u32(uint32_t v) { size_t o = grow(4); st32(&out_[o], v); }
    void u64(uint64_t v) { size_t o = grow(8); st64(&out_[o], v); }
    void i16(int16_t v) { u16(uint16_t(v)); }
    void i32(int32_t v) { u32(uint32_t(v)); }
    void bytes(const void* p, size_t n) {
        size_t o = grow(n);
        if (n) std::memcpy(&out_[o], p, n);
    }
    void bytes(std::span<const uint8_t> s) { bytes(s.data(), s.size()); }
    void zeros(size_t n) { grow(n); }
    size_t size() const { return out_.size(); }
    std::vector<uint8_t>& vec() { return out_; }

private:
    size_t grow(size_t n) { size_t o = out_.size(); out_.resize(o + n); return o; }
    std::vector<uint8_t>& out_;
};

// Bounded reader. Reading past the end yields zeros and sets the short flag
// (implements the "missing trailing fields are 0" rule).
class Reader {
public:
    Reader(const uint8_t* p, size_t n) : p_(p), n_(n) {}
    explicit Reader(std::span<const uint8_t> s) : p_(s.data()), n_(s.size()) {}
    uint8_t u8() { uint8_t b[1] = {0}; take(b, 1); return b[0]; }
    uint16_t u16() { uint8_t b[2] = {0}; take(b, 2); return ld16(b); }
    uint32_t u32() { uint8_t b[4] = {0}; take(b, 4); return ld32(b); }
    uint64_t u64() { uint8_t b[8] = {0}; take(b, 8); return ld64(b); }
    int16_t i16() { return int16_t(u16()); }
    int32_t i32() { return int32_t(u32()); }
    void bytes(void* dst, size_t n) { take(static_cast<uint8_t*>(dst), n); }
    std::span<const uint8_t> span(size_t n) {
        if (n > remaining()) { short_ = true; n = remaining(); }
        auto s = std::span<const uint8_t>(p_ + o_, n);
        o_ += n;
        return s;
    }
    void skip(size_t n) { if (n > remaining()) { short_ = true; o_ = n_; } else o_ += n; }
    size_t remaining() const { return n_ - o_; }
    size_t offset() const { return o_; }
    bool short_read() const { return short_; }

private:
    void take(uint8_t* dst, size_t n) {
        size_t avail = remaining() < n ? remaining() : n;
        if (avail) std::memcpy(dst, p_ + o_, avail);
        if (avail < n) { std::memset(dst + avail, 0, n - avail); short_ = true; }
        o_ += avail;
    }
    const uint8_t* p_;
    size_t n_;
    size_t o_ = 0;
    bool short_ = false;
};

}  // namespace swag
