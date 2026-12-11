// Virtual input devices through /dev/uinput (no root needed when the user has an ACL on /dev/uinput,
// as on this host): Xbox 360-style gamepads with rumble, relative + absolute mouse, keyboard, multitouch.
#pragma once
#include <array>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <string>

#include "swag/input.h"
#include "swag/protocol.h"

namespace swag::host {

class UinputDevice;

class InputInjector {
public:
    InputInjector();
    ~InputInjector();
    // Applies one record (call in input_seq order; InputApplier does that).
    void apply(const InputRecord& r);
    // Releases every key/button and lifts all touches (session end).
    void reset_all();
    // Reads force-feedback requests from the gamepads; calls on_rumble. Call often (e.g. every loop pass).
    void poll_ff();
    std::function<void(const Rumble&)> on_rumble;
    // Harness hook: when set, gamepad slot `hook_slot` creates no device and its A button is reported here.
    std::function<void(bool)> marker_hook;
    int hook_slot = 15;
    std::string last_error() const { return err_; }
    uint64_t events() const { return events_; }

private:
    void gamepad(uint8_t idx, const GamepadState& s);
    void mouse(const MouseState& s);
    void keyboard(const KeyboardState& s);
    void touch(const TouchState& s);
    std::array<std::unique_ptr<UinputDevice>, 16> pads_;
    std::array<GamepadState, 16> pad_state_{};
    std::unique_ptr<UinputDevice> mouse_, abs_mouse_, kbd_, touch_;
    bool have_mouse_ = false;
    MouseState mouse_state_{};
    KeyboardState kbd_state_{};
    TouchState touch_state_{};
    std::array<int, 16> touch_slot_id_{};  // contact id per slot, -1 free
    std::string err_;
    uint64_t events_ = 0;
};

bool uinput_available(std::string* why);

}  // namespace swag::host
