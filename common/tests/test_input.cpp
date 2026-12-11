#include "swag/input.h"
#include "test.h"

using namespace swag;

TEST(input_redundancy_survives_loss) {
    InputSender tx(2);
    std::vector<std::pair<uint32_t, uint32_t>> applied;  // (seq, buttons)
    InputApplier rx([&](const InputRecord& r) {
        if (r.kind == InputKind::Gamepad) applied.push_back({r.input_seq, decode_gamepad(r.body).buttons});
    });
    GamepadState g;
    g.type = PadType::Xbox;
    std::vector<std::vector<uint8_t>> pkts;
    for (uint32_t b : {0u, btn::A, 0u, btn::B, 0u}) {  // two quick taps
        g.buttons = b;
        pkts.push_back(tx.update(InputKind::Gamepad, 0, encode_gamepad(g), 0));
    }
    // Lose packets 1 and 2 (A press and its release); packet 3 carries both as history.
    rx.on_payload(pkts[0].data(), pkts[0].size());
    rx.on_payload(pkts[3].data(), pkts[3].size());
    rx.on_payload(pkts[3].data(), pkts[3].size());  // duplicate (the 1 ms repeat)
    rx.on_payload(pkts[4].data(), pkts[4].size());
    REQUIRE(applied.size() == 5);
    CHECK(applied[1].second == btn::A && applied[2].second == 0 && applied[3].second == btn::B);
    for (size_t i = 1; i < applied.size(); ++i) CHECK(applied[i].first == applied[i - 1].first + 1);
    CHECK(rx.duplicates() > 0);
}

TEST(input_states_roundtrip) {
    MouseState m;
    m.acc_dx = -5;
    m.acc_dy = 100000;
    m.buttons = 3;
    m.abs_valid = true;
    m.abs_x = 65535;
    CHECK(decode_mouse(encode_mouse(m)) == m);
    KeyboardState k;
    k.set(30, true);
    k.set(255, true);
    CHECK(decode_keyboard(encode_keyboard(k)) == k);
    CHECK(k.down(30) && !k.down(31));
    TouchState t;
    t.contacts.push_back({1, 0, 100, 200, 300});
    t.contacts.push_back({2, 0, 65535, 0, 1});
    CHECK(decode_touch(encode_touch(t)) == t);
    GamepadState g;
    g.type = PadType::DualSense;
    g.pflags = 1;
    g.gyro = {1, -2, 3};
    g.accel = {4096, 0, -4096};
    g.lx = -32768;
    g.rt = 65535;
    CHECK(decode_gamepad(encode_gamepad(g)) == g);
}

TEST(input_keepalive_and_neutral) {
    InputSender tx;
    GamepadState g;
    g.type = PadType::Xbox;
    tx.update(InputKind::Gamepad, 0, encode_gamepad(g), 0);
    CHECK(!tx.any_non_neutral());
    g.rt = 30000;
    tx.update(InputKind::Gamepad, 0, encode_gamepad(g), 0);
    CHECK(tx.any_non_neutral());
    auto ka = tx.keepalive();
    std::vector<InputRecord> recs;
    REQUIRE(decode_input_payload(ka.data(), ka.size(), recs));
    CHECK(recs.size() == 1 && decode_gamepad(recs[0].body).rt == 30000);
}
