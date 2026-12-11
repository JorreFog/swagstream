#include "swag/input.h"

#include <algorithm>

#include "swag/wire.h"

namespace swag {

std::vector<uint8_t> encode_gamepad(const GamepadState& s) {
    std::vector<uint8_t> v;
    Writer w(v);
    w.u8(uint8_t(s.type));
    w.u8(s.pflags);
    w.u16(0);
    w.u32(s.buttons);
    w.i16(s.lx);
    w.i16(s.ly);
    w.i16(s.rx);
    w.i16(s.ry);
    w.u16(s.lt);
    w.u16(s.rt);
    if (s.pflags & 1) {
        for (auto g : s.gyro) w.i16(g);
        for (auto a : s.accel) w.i16(a);
    }
    return v;
}
GamepadState decode_gamepad(const std::vector<uint8_t>& b) {
    Reader r(b.data(), b.size());
    GamepadState s;
    s.type = PadType(r.u8());
    s.pflags = r.u8();
    r.u16();
    s.buttons = r.u32();
    s.lx = r.i16();
    s.ly = r.i16();
    s.rx = r.i16();
    s.ry = r.i16();
    s.lt = r.u16();
    s.rt = r.u16();
    if (s.pflags & 1) {
        for (auto& g : s.gyro) g = r.i16();
        for (auto& a : s.accel) a = r.i16();
    }
    return s;
}

std::vector<uint8_t> encode_mouse(const MouseState& s) {
    std::vector<uint8_t> v;
    Writer w(v);
    w.i32(s.acc_dx);
    w.i32(s.acc_dy);
    w.u32(s.buttons);
    w.i32(s.acc_wheel_v);
    w.i32(s.acc_wheel_h);
    w.u8(s.abs_valid ? 1 : 0);
    w.u8(0);
    w.u16(s.abs_x);
    w.u16(s.abs_y);
    return v;
}
MouseState decode_mouse(const std::vector<uint8_t>& b) {
    Reader r(b.data(), b.size());
    MouseState s;
    s.acc_dx = r.i32();
    s.acc_dy = r.i32();
    s.buttons = r.u32();
    s.acc_wheel_v = r.i32();
    s.acc_wheel_h = r.i32();
    s.abs_valid = r.u8() != 0;
    r.u8();
    s.abs_x = r.u16();
    s.abs_y = r.u16();
    return s;
}

std::vector<uint8_t> encode_keyboard(const KeyboardState& s) {
    return std::vector<uint8_t>(s.pressed.begin(), s.pressed.end());
}
KeyboardState decode_keyboard(const std::vector<uint8_t>& b) {
    KeyboardState s;
    Reader r(b.data(), b.size());
    r.bytes(s.pressed.data(), 32);
    return s;
}

std::vector<uint8_t> encode_touch(const TouchState& s) {
    std::vector<uint8_t> v;
    Writer w(v);
    size_t n = std::min<size_t>(s.contacts.size(), 16);
    w.u8(uint8_t(n));
    w.zeros(3);
    for (size_t i = 0; i < n; ++i) {
        auto& c = s.contacts[i];
        w.u8(c.id);
        w.u8(c.flags);
        w.u16(c.x);
        w.u16(c.y);
        w.u16(c.pressure);
    }
    return v;
}
TouchState decode_touch(const std::vector<uint8_t>& b) {
    Reader r(b.data(), b.size());
    TouchState s;
    uint8_t n = r.u8();
    r.skip(3);
    for (unsigned i = 0; i < n && r.remaining() >= 8; ++i) {
        TouchContact c;
        c.id = r.u8();
        c.flags = r.u8();
        c.x = r.u16();
        c.y = r.u16();
        c.pressure = r.u16();
        s.contacts.push_back(c);
    }
    return s;
}

std::vector<uint8_t> encode_input_payload(const std::vector<InputRecord>& recs) {
    std::vector<uint8_t> v;
    Writer w(v);
    size_t n = std::min<size_t>(recs.size(), 255);
    w.u8(uint8_t(n));
    for (size_t i = 0; i < n; ++i) {
        auto& r = recs[i];
        w.u8(uint8_t(r.kind));
        w.u8(r.index);
        w.u16(uint16_t(r.body.size()));
        w.u32(r.input_seq);
        w.u32(r.client_ts);
        w.bytes(r.body.data(), r.body.size());
    }
    return v;
}

bool decode_input_payload(const uint8_t* p, size_t n, std::vector<InputRecord>& out) {
    Reader r(p, n);
    if (n < 1) return false;
    uint8_t count = r.u8();
    for (unsigned i = 0; i < count; ++i) {
        if (r.remaining() < 12) return false;
        InputRecord rec;
        rec.kind = InputKind(r.u8());
        rec.index = r.u8();
        uint16_t len = r.u16();
        rec.input_seq = r.u32();
        rec.client_ts = r.u32();
        if (r.remaining() < len) return false;
        auto s = r.span(len);
        rec.body.assign(s.begin(), s.end());
        out.push_back(std::move(rec));
    }
    return true;
}

// ---------------------------------------------------------------- sender
std::vector<uint8_t> InputSender::update(InputKind kind, uint8_t index, std::vector<uint8_t> body,
                                         uint32_t client_ts) {
    Key key{uint8_t(kind), index};
    auto& st = streams_[key];
    InputRecord rec;
    rec.kind = kind;
    rec.index = index;
    rec.input_seq = ++st.seq;
    rec.client_ts = client_ts;
    rec.body = std::move(body);
    st.recent.push_back(std::move(rec));
    while (int(st.recent.size()) > history_ + 1) st.recent.pop_front();

    std::vector<InputRecord> out;
    // Changed stream: its last history_+1 states (oldest first).
    for (auto& r : st.recent) out.push_back(r);
    // Every other stream: current state only.
    for (auto& [k, s] : streams_) {
        if (k == key || s.recent.empty()) continue;
        if (InputKind(k.first) == InputKind::Text) continue;  // events are not repeated as state
        out.push_back(s.recent.back());
    }
    return encode_input_payload(out);
}

std::vector<uint8_t> InputSender::keepalive() const {
    std::vector<InputRecord> out;
    for (auto& [k, s] : streams_) {
        if (s.recent.empty() || InputKind(k.first) == InputKind::Text) continue;
        out.push_back(s.recent.back());
    }
    return encode_input_payload(out);
}

bool InputSender::any_non_neutral() const {
    for (auto& [k, s] : streams_) {
        if (s.recent.empty()) continue;
        auto& b = s.recent.back().body;
        switch (InputKind(k.first)) {
            case InputKind::Gamepad: {
                auto g = decode_gamepad(b);
                if (g.buttons || g.lt || g.rt || std::abs(g.lx) > 2000 || std::abs(g.ly) > 2000 ||
                    std::abs(g.rx) > 2000 || std::abs(g.ry) > 2000)
                    return true;
                break;
            }
            case InputKind::Mouse:
                if (decode_mouse(b).buttons) return true;
                break;
            case InputKind::Keyboard: {
                auto kb = decode_keyboard(b);
                for (auto x : kb.pressed)
                    if (x) return true;
                break;
            }
            case InputKind::Touch:
                if (!decode_touch(b).contacts.empty()) return true;
                break;
            default:
                break;
        }
    }
    return false;
}

void InputSender::remove(InputKind kind, uint8_t index) { streams_.erase(Key{uint8_t(kind), index}); }

// ---------------------------------------------------------------- applier
int InputApplier::on_payload(const uint8_t* p, size_t n) {
    std::vector<InputRecord> recs;
    if (!decode_input_payload(p, n, recs)) return 0;
    std::stable_sort(recs.begin(), recs.end(), [](const InputRecord& a, const InputRecord& b) {
        if (a.kind != b.kind) return a.kind < b.kind;
        if (a.index != b.index) return a.index < b.index;
        return diff32(a.input_seq, b.input_seq) < 0;
    });
    int applied = 0;
    for (auto& r : recs) {
        auto key = std::make_pair(uint8_t(r.kind), r.index);
        auto it = last_.find(key);
        if (it != last_.end() && !newer32(r.input_seq, it->second)) {
            ++dups_;
            continue;
        }
        last_[key] = r.input_seq;
        fn_(r);
        ++applied;
        ++applied_;
    }
    return applied;
}

}  // namespace swag
