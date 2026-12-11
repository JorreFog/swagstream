// Input records (PROTOCOL.md §8): full-state, unreliable, redundant.
#pragma once
#include <array>
#include <cstdint>
#include <deque>
#include <functional>
#include <map>
#include <optional>
#include <string>
#include <vector>

namespace swag {

enum class InputKind : uint8_t { Gamepad = 1, Mouse = 2, Keyboard = 3, Touch = 4, Text = 5 };

namespace btn {
constexpr uint32_t A = 1u << 0, B = 1u << 1, X = 1u << 2, Y = 1u << 3, LB = 1u << 4, RB = 1u << 5,
                   Back = 1u << 6, Start = 1u << 7, Guide = 1u << 8, LS = 1u << 9, RS = 1u << 10,
                   DpadUp = 1u << 11, DpadDown = 1u << 12, DpadLeft = 1u << 13, DpadRight = 1u << 14,
                   Misc = 1u << 15, TouchpadClick = 1u << 16, P1 = 1u << 17, P2 = 1u << 18, P3 = 1u << 19,
                   P4 = 1u << 20;
}

enum class PadType : uint8_t { Disconnected = 0, Xbox = 1, DualSense = 2 };

struct GamepadState {
    PadType type = PadType::Disconnected;
    uint8_t pflags = 0;  // bit0 has motion
    uint32_t buttons = 0;
    int16_t lx = 0, ly = 0, rx = 0, ry = 0;
    uint16_t lt = 0, rt = 0;
    std::array<int16_t, 3> gyro{};   // 1/16 deg/s
    std::array<int16_t, 3> accel{};  // 1/4096 g
    bool operator==(const GamepadState&) const = default;
};

struct MouseState {
    int32_t acc_dx = 0, acc_dy = 0;
    uint32_t buttons = 0;
    int32_t acc_wheel_v = 0, acc_wheel_h = 0;
    bool abs_valid = false;
    uint16_t abs_x = 0, abs_y = 0;
    bool operator==(const MouseState&) const = default;
};

struct KeyboardState {
    std::array<uint8_t, 32> pressed{};  // bitmap of evdev codes 0..255
    bool down(unsigned code) const { return code < 256 && (pressed[code >> 3] >> (code & 7)) & 1; }
    void set(unsigned code, bool d) {
        if (code >= 256) return;
        if (d) pressed[code >> 3] |= uint8_t(1u << (code & 7));
        else pressed[code >> 3] &= uint8_t(~(1u << (code & 7)));
    }
    bool operator==(const KeyboardState&) const = default;
};

struct TouchContact {
    uint8_t id = 0, flags = 0;
    uint16_t x = 0, y = 0, pressure = 0;
    bool operator==(const TouchContact&) const = default;
};
struct TouchState {
    std::vector<TouchContact> contacts;
    bool operator==(const TouchState&) const = default;
};

struct InputRecord {
    InputKind kind = InputKind::Gamepad;
    uint8_t index = 0;
    uint32_t input_seq = 0;
    uint32_t client_ts = 0;
    std::vector<uint8_t> body;
};

std::vector<uint8_t> encode_gamepad(const GamepadState& s);
GamepadState decode_gamepad(const std::vector<uint8_t>& b);
std::vector<uint8_t> encode_mouse(const MouseState& s);
MouseState decode_mouse(const std::vector<uint8_t>& b);
std::vector<uint8_t> encode_keyboard(const KeyboardState& s);
KeyboardState decode_keyboard(const std::vector<uint8_t>& b);
std::vector<uint8_t> encode_touch(const TouchState& s);
TouchState decode_touch(const std::vector<uint8_t>& b);

std::vector<uint8_t> encode_input_payload(const std::vector<InputRecord>& recs);
bool decode_input_payload(const uint8_t* p, size_t n, std::vector<InputRecord>& out);

// Client side: keeps per-stream history and builds INPUT payloads with redundancy.
class InputSender {
public:
    explicit InputSender(int history = 2) : history_(history) {}
    // Record a new state for a stream; returns the payload to send now (also send it again ~1 ms later).
    std::vector<uint8_t> update(InputKind kind, uint8_t index, std::vector<uint8_t> body, uint32_t client_ts);
    // Payload with the current state of every stream (keepalive).
    std::vector<uint8_t> keepalive() const;
    bool any_non_neutral() const;
    void remove(InputKind kind, uint8_t index);

private:
    struct Stream {
        uint32_t seq = 0;
        std::deque<InputRecord> recent;  // newest at back, up to history_+1
    };
    using Key = std::pair<uint8_t, uint8_t>;
    int history_;
    std::map<Key, Stream> streams_;
};

// Host side: de-duplicates and orders records per stream, calls apply() for each new one in seq order.
class InputApplier {
public:
    using ApplyFn = std::function<void(const InputRecord&)>;
    explicit InputApplier(ApplyFn fn) : fn_(std::move(fn)) {}
    // Returns number of records applied.
    int on_payload(const uint8_t* p, size_t n);
    void reset() { last_.clear(); }
    uint64_t applied() const { return applied_; }
    uint64_t duplicates() const { return dups_; }

private:
    ApplyFn fn_;
    std::map<std::pair<uint8_t, uint8_t>, uint32_t> last_;
    uint64_t applied_ = 0, dups_ = 0;
};

}  // namespace swag
