// Unreliable, redundant input (PROTOCOL.md §8). Owner: android-app.
// Keeps the latest 3 states per (kind, index) stream; on every change builds one INPUT payload with the new state
// + the previous 2 states of that stream + the current state of every other active stream, sends it at once from the
// caller's thread, repeats it ~1 ms later, and keeps a keepalive going (8 ms while any state is non-neutral, 100 ms
// otherwise). The payload is handed to a send callback that encrypts and transmits (common/ session).
#pragma once
#include <array>
#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <functional>
#include <map>
#include <mutex>
#include <thread>
#include <vector>

namespace swag::android {

enum InputKind : uint8_t { kGamepad = 1, kMouse = 2, kKeyboard = 3, kTouch = 4, kText = 5 };

struct InputRecord {
    uint8_t kind = 0, index = 0;
    uint32_t seq = 0;
    uint32_t client_ts = 0;           // µs CLOCK_MONOTONIC low 32 bits
    std::vector<uint8_t> body;
    bool neutral = true;
};

class InputSender {
public:
    using SendFn = std::function<void(const uint8_t* payload, size_t len)>;
    explicit InputSender(SendFn send);
    ~InputSender();

    void start();
    void stop();

    // state updates; event_ns = Android event time (uptime = CLOCK_MONOTONIC base), 0 = now
    void gamepad(uint8_t index, uint8_t pad_type, uint32_t buttons, int16_t lx, int16_t ly, int16_t rx, int16_t ry,
                 uint16_t lt, uint16_t rt, int64_t event_ns);
    void mouse(int32_t dx, int32_t dy, uint32_t buttons, int32_t wheel_v, int32_t wheel_h, bool abs_valid,
               uint16_t abs_x, uint16_t abs_y, int64_t event_ns);
    void key(uint16_t linux_code, bool down, int64_t event_ns);
    void touch(const int32_t* contacts /* id,x,y,p */, int count, int64_t event_ns);

    // stats
    uint64_t packets_sent() const { return packets_sent_.load(); }
    uint64_t changes() const { return changes_.load(); }
    // newest change: client µs timestamp (for the latency harness)
    uint32_t last_change_ts() const { return last_change_ts_.load(); }

    // build a payload (exposed for tests)
    static std::vector<uint8_t> build_payload(const std::vector<const InputRecord*>& recs);

private:
    struct Stream {
        std::array<InputRecord, 3> hist;   // [0] newest
        int count = 0;
    };
    void update(uint8_t kind, uint8_t index, std::vector<uint8_t> body, bool neutral, int64_t event_ns);
    void send_locked(uint16_t changed_key);
    void loop();

    SendFn send_;
    std::mutex mu_;
    std::condition_variable cv_;
    std::map<uint16_t, Stream> streams_;   // key = kind << 8 | index
    std::thread thr_;
    bool running_ = false;
    int64_t repeat_at_ns_ = 0;
    uint16_t repeat_key_ = 0;
    int64_t next_keepalive_ns_ = 0;

    // accumulated mouse/keyboard state
    int32_t acc_dx_ = 0, acc_dy_ = 0, acc_wv_ = 0, acc_wh_ = 0;
    std::array<uint8_t, 32> keys_{};

    std::atomic<uint64_t> packets_sent_{0}, changes_{0};
    std::atomic<uint32_t> last_change_ts_{0};
};

int64_t mono_ns();
inline uint32_t mono_us32() { return static_cast<uint32_t>(mono_ns() / 1000); }

}  // namespace swag::android
