#include "input_sender.h"

#include <ctime>
#include <cstring>

namespace swag::android {

int64_t mono_ns() {
    timespec ts{};
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return int64_t(ts.tv_sec) * 1000000000LL + ts.tv_nsec;
}

namespace {
template <typename T>
void put(std::vector<uint8_t>& v, T x) {
    uint8_t b[sizeof(T)];
    std::memcpy(b, &x, sizeof(T));   // little-endian host (arm64 Android)
    v.insert(v.end(), b, b + sizeof(T));
}
constexpr int64_t kRepeatNs = 1'000'000;      // repeat each change once ~1 ms later
constexpr int64_t kActiveKeepNs = 8'000'000;  // 8 ms keepalive while non-neutral
constexpr int64_t kIdleKeepNs = 100'000'000;  // 100 ms otherwise
constexpr size_t kMaxPayload = 1472 - 32 - 8;  // datagram - AEAD framing - slack
}  // namespace

InputSender::InputSender(SendFn send) : send_(std::move(send)) {}
InputSender::~InputSender() { stop(); }

void InputSender::start() {
    std::lock_guard lk(mu_);
    if (running_) return;
    running_ = true;
    next_keepalive_ns_ = mono_ns() + kIdleKeepNs;
    thr_ = std::thread([this] { loop(); });
}

void InputSender::stop() {
    {
        std::lock_guard lk(mu_);
        if (!running_) return;
        running_ = false;
    }
    cv_.notify_all();
    if (thr_.joinable()) thr_.join();
}

std::vector<uint8_t> InputSender::build_payload(const std::vector<const InputRecord*>& recs) {
    std::vector<uint8_t> out;
    out.reserve(256);
    out.push_back(0);
    uint8_t n = 0;
    for (const InputRecord* r : recs) {
        if (out.size() + 12 + r->body.size() > kMaxPayload || n == 255) break;
        put<uint8_t>(out, r->kind);
        put<uint8_t>(out, r->index);
        put<uint16_t>(out, static_cast<uint16_t>(r->body.size()));
        put<uint32_t>(out, r->seq);
        put<uint32_t>(out, r->client_ts);
        out.insert(out.end(), r->body.begin(), r->body.end());
        ++n;
    }
    out[0] = n;
    return out;
}

void InputSender::update(uint8_t kind, uint8_t index, std::vector<uint8_t> body, bool neutral, int64_t event_ns) {
    const uint16_t key = uint16_t(kind) << 8 | index;
    const uint32_t ts = static_cast<uint32_t>((event_ns > 0 ? event_ns : mono_ns()) / 1000);
    std::unique_lock lk(mu_);
    Stream& s = streams_[key];
    const uint32_t seq = s.count ? s.hist[0].seq + 1 : 1;
    s.hist[2] = std::move(s.hist[1]);
    s.hist[1] = std::move(s.hist[0]);
    s.hist[0] = InputRecord{kind, index, seq, ts, std::move(body), neutral};
    if (s.count < 3) ++s.count;
    ++changes_;
    last_change_ts_ = ts;
    send_locked(key);
    repeat_at_ns_ = mono_ns() + kRepeatNs;
    repeat_key_ = key;
    lk.unlock();
    cv_.notify_all();
}

void InputSender::send_locked(uint16_t changed_key) {
    std::vector<const InputRecord*> recs;
    bool any_active = false;
    auto it = streams_.find(changed_key);
    if (it != streams_.end()) {
        for (int i = 0; i < it->second.count; ++i) recs.push_back(&it->second.hist[i]);
    }
    for (auto& [k, s] : streams_) {
        if (s.count == 0) continue;
        if (!s.hist[0].neutral) any_active = true;
        if (k != changed_key && s.hist[0].kind != kText) recs.push_back(&s.hist[0]);
    }
    auto p = build_payload(recs);
    if (send_) send_(p.data(), p.size());
    ++packets_sent_;
    next_keepalive_ns_ = mono_ns() + (any_active ? kActiveKeepNs : kIdleKeepNs);
}

void InputSender::loop() {
    std::unique_lock lk(mu_);
    while (running_) {
        const int64_t now = mono_ns();
        if (repeat_at_ns_ && now >= repeat_at_ns_) {
            repeat_at_ns_ = 0;
            send_locked(repeat_key_);
            continue;
        }
        if (now >= next_keepalive_ns_) {
            send_locked(0xffff);  // no "changed" stream: newest state of every stream
            continue;
        }
        int64_t wake = next_keepalive_ns_;
        if (repeat_at_ns_ && repeat_at_ns_ < wake) wake = repeat_at_ns_;
        cv_.wait_for(lk, std::chrono::nanoseconds(wake - now));
    }
}

void InputSender::gamepad(uint8_t index, uint8_t pad_type, uint32_t buttons, int16_t lx, int16_t ly, int16_t rx,
                          int16_t ry, uint16_t lt, uint16_t rt, int64_t event_ns) {
    std::vector<uint8_t> b;
    b.reserve(20);
    put<uint8_t>(b, pad_type);
    put<uint8_t>(b, 0);
    put<uint16_t>(b, 0);
    put<uint32_t>(b, buttons);
    put<int16_t>(b, lx); put<int16_t>(b, ly); put<int16_t>(b, rx); put<int16_t>(b, ry);
    put<uint16_t>(b, lt); put<uint16_t>(b, rt);
    const bool neutral = !buttons && !lt && !rt && !lx && !ly && !rx && !ry;
    update(kGamepad, index, std::move(b), neutral, event_ns);
}

void InputSender::mouse(int32_t dx, int32_t dy, uint32_t buttons, int32_t wheel_v, int32_t wheel_h, bool abs_valid,
                        uint16_t abs_x, uint16_t abs_y, int64_t event_ns) {
    std::vector<uint8_t> b;
    {
        std::lock_guard lk(mu_);
        acc_dx_ += dx; acc_dy_ += dy; acc_wv_ += wheel_v; acc_wh_ += wheel_h;
        put<int32_t>(b, acc_dx_); put<int32_t>(b, acc_dy_);
        put<uint32_t>(b, buttons);
        put<int32_t>(b, acc_wv_); put<int32_t>(b, acc_wh_);
        put<uint8_t>(b, abs_valid ? 1 : 0); put<uint8_t>(b, 0);
        put<uint16_t>(b, abs_x); put<uint16_t>(b, abs_y);
    }
    update(kMouse, 0, std::move(b), buttons == 0, event_ns);
}

void InputSender::key(uint16_t code, bool down, int64_t event_ns) {
    if (code == 0 || code > 255) return;
    std::vector<uint8_t> b;
    bool any = false;
    {
        std::lock_guard lk(mu_);
        if (down) keys_[code >> 3] |= uint8_t(1u << (code & 7));
        else keys_[code >> 3] &= uint8_t(~(1u << (code & 7)));
        b.assign(keys_.begin(), keys_.end());
        for (uint8_t k : keys_) any |= k != 0;
    }
    update(kKeyboard, 0, std::move(b), !any, event_ns);
}

void InputSender::touch(const int32_t* c, int count, int64_t event_ns) {
    if (count < 0) count = 0;
    if (count > 10) count = 10;
    std::vector<uint8_t> b;
    put<uint8_t>(b, uint8_t(count));
    put<uint8_t>(b, 0); put<uint16_t>(b, 0);
    for (int i = 0; i < count; ++i) {
        put<uint8_t>(b, uint8_t(c[i * 4]));
        put<uint8_t>(b, 0);
        put<uint16_t>(b, uint16_t(c[i * 4 + 1]));
        put<uint16_t>(b, uint16_t(c[i * 4 + 2]));
        put<uint16_t>(b, uint16_t(c[i * 4 + 3]));
    }
    update(kTouch, 0, std::move(b), count == 0, event_ns);
}

}  // namespace swag::android
