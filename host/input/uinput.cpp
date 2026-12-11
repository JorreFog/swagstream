#include "uinput.h"

#include <errno.h>
#include <fcntl.h>
#include <linux/uinput.h>
#include <sys/ioctl.h>
#include <unistd.h>

#include <cstring>
#include <map>
#include <vector>

namespace swag::host {

bool uinput_available(std::string* why) {
    int fd = open("/dev/uinput", O_WRONLY | O_NONBLOCK | O_CLOEXEC);
    if (fd < 0) {
        if (why) *why = std::string("/dev/uinput: ") + strerror(errno);
        return false;
    }
    close(fd);
    return true;
}

class UinputDevice {
public:
    struct Abs {
        int code, min, max, fuzz, flat;
    };
    static std::unique_ptr<UinputDevice> create(const std::string& name, uint16_t vendor, uint16_t product,
                                                uint16_t version, const std::vector<int>& keys,
                                                const std::vector<int>& rels, const std::vector<Abs>& abs,
                                                const std::vector<int>& props, bool rumble, std::string* err) {
        int fd = open("/dev/uinput", O_RDWR | O_NONBLOCK | O_CLOEXEC);
        if (fd < 0) {
            if (err) *err = std::string("open /dev/uinput: ") + strerror(errno);
            return nullptr;
        }
        auto bail = [&](const char* what) {
            if (err) *err = std::string(what) + ": " + strerror(errno);
            close(fd);
            return std::unique_ptr<UinputDevice>();
        };
        if (!keys.empty()) {
            if (ioctl(fd, UI_SET_EVBIT, EV_KEY) < 0) return bail("EV_KEY");
            for (int k : keys) ioctl(fd, UI_SET_KEYBIT, k);
        }
        if (!rels.empty()) {
            ioctl(fd, UI_SET_EVBIT, EV_REL);
            for (int r : rels) ioctl(fd, UI_SET_RELBIT, r);
        }
        if (!abs.empty()) {
            ioctl(fd, UI_SET_EVBIT, EV_ABS);
            for (auto& a : abs) ioctl(fd, UI_SET_ABSBIT, a.code);
        }
        for (int p : props) ioctl(fd, UI_SET_PROPBIT, p);
        if (rumble) {
            ioctl(fd, UI_SET_EVBIT, EV_FF);
            ioctl(fd, UI_SET_FFBIT, FF_RUMBLE);
        }
        ioctl(fd, UI_SET_EVBIT, EV_SYN);
        uinput_setup us{};
        us.id.bustype = BUS_USB;
        us.id.vendor = vendor;
        us.id.product = product;
        us.id.version = version;
        std::snprintf(us.name, sizeof us.name, "%s", name.c_str());
        us.ff_effects_max = rumble ? 16 : 0;
        if (ioctl(fd, UI_DEV_SETUP, &us) < 0) return bail("UI_DEV_SETUP");
        for (auto& a : abs) {
            uinput_abs_setup as{};
            as.code = uint16_t(a.code);
            as.absinfo.minimum = a.min;
            as.absinfo.maximum = a.max;
            as.absinfo.fuzz = a.fuzz;
            as.absinfo.flat = a.flat;
            if (ioctl(fd, UI_ABS_SETUP, &as) < 0) return bail("UI_ABS_SETUP");
        }
        if (ioctl(fd, UI_DEV_CREATE) < 0) return bail("UI_DEV_CREATE");
        auto d = std::unique_ptr<UinputDevice>(new UinputDevice());
        d->fd_ = fd;
        return d;
    }
    ~UinputDevice() {
        if (fd_ >= 0) {
            ioctl(fd_, UI_DEV_DESTROY);
            close(fd_);
        }
    }
    void emit(int type, int code, int value) {
        input_event ev{};
        ev.type = uint16_t(type);
        ev.code = uint16_t(code);
        ev.value = value;
        if (write(fd_, &ev, sizeof ev) != sizeof ev) { /* dropped; nothing sensible to do */ }
    }
    void syn() { emit(EV_SYN, SYN_REPORT, 0); }
    int fd() const { return fd_; }
    // Force feedback state
    std::map<int, ff_effect> effects;

private:
    UinputDevice() = default;
    int fd_ = -1;
};

InputInjector::InputInjector() { touch_slot_id_.fill(-1); }
InputInjector::~InputInjector() { reset_all(); }

static int axis_trigger(uint16_t v) { return v >> 8; }  // 0..255 like the 360 pad

void InputInjector::gamepad(uint8_t idx, const GamepadState& s) {
    if (idx >= 16) return;
    if (marker_hook && idx == hook_slot) {
        marker_hook((s.buttons & btn::A) != 0);
        return;
    }
    auto& dev = pads_[idx];
    if (s.type == PadType::Disconnected) {
        dev.reset();
        pad_state_[idx] = {};
        return;
    }
    if (!dev) {
        std::vector<int> keys = {BTN_A,      BTN_B,      BTN_X,      BTN_Y,      BTN_TL,   BTN_TR,
                                 BTN_SELECT, BTN_START,  BTN_MODE,   BTN_THUMBL, BTN_THUMBR};
        std::vector<UinputDevice::Abs> abs = {
            {ABS_X, -32768, 32767, 16, 128}, {ABS_Y, -32768, 32767, 16, 128}, {ABS_RX, -32768, 32767, 16, 128},
            {ABS_RY, -32768, 32767, 16, 128}, {ABS_Z, 0, 255, 0, 0},           {ABS_RZ, 0, 255, 0, 0},
            {ABS_HAT0X, -1, 1, 0, 0},         {ABS_HAT0Y, -1, 1, 0, 0}};
        // Microsoft X-Box 360 pad identity so SDL / Steam / games map it like a real one.
        dev = UinputDevice::create("swagstream X-Box 360 pad " + std::to_string(idx), 0x045e, 0x028e, 0x0114, keys,
                                   {}, abs, {}, true, &err_);
        if (!dev) return;
        pad_state_[idx] = {};
        pad_state_[idx].type = s.type;
    }
    GamepadState& o = pad_state_[idx];
    static const std::pair<uint32_t, int> map[] = {
        {btn::A, BTN_A},          {btn::B, BTN_B},         {btn::X, BTN_X},          {btn::Y, BTN_Y},
        {btn::LB, BTN_TL},        {btn::RB, BTN_TR},       {btn::Back, BTN_SELECT},  {btn::Start, BTN_START},
        {btn::Guide, BTN_MODE},   {btn::LS, BTN_THUMBL},   {btn::RS, BTN_THUMBR}};
    for (auto& [b, code] : map)
        if ((o.buttons ^ s.buttons) & b) dev->emit(EV_KEY, code, (s.buttons & b) ? 1 : 0);
    int hx = ((s.buttons & btn::DpadRight) ? 1 : 0) - ((s.buttons & btn::DpadLeft) ? 1 : 0);
    int hy = ((s.buttons & btn::DpadDown) ? 1 : 0) - ((s.buttons & btn::DpadUp) ? 1 : 0);
    int ohx = ((o.buttons & btn::DpadRight) ? 1 : 0) - ((o.buttons & btn::DpadLeft) ? 1 : 0);
    int ohy = ((o.buttons & btn::DpadDown) ? 1 : 0) - ((o.buttons & btn::DpadUp) ? 1 : 0);
    if (hx != ohx) dev->emit(EV_ABS, ABS_HAT0X, hx);
    if (hy != ohy) dev->emit(EV_ABS, ABS_HAT0Y, hy);
    if (s.lx != o.lx) dev->emit(EV_ABS, ABS_X, s.lx);
    if (s.ly != o.ly) dev->emit(EV_ABS, ABS_Y, s.ly);
    if (s.rx != o.rx) dev->emit(EV_ABS, ABS_RX, s.rx);
    if (s.ry != o.ry) dev->emit(EV_ABS, ABS_RY, s.ry);
    if (axis_trigger(s.lt) != axis_trigger(o.lt)) dev->emit(EV_ABS, ABS_Z, axis_trigger(s.lt));
    if (axis_trigger(s.rt) != axis_trigger(o.rt)) dev->emit(EV_ABS, ABS_RZ, axis_trigger(s.rt));
    dev->syn();
    o = s;
    ++events_;
}

void InputInjector::mouse(const MouseState& s) {
    if (!mouse_) {
        std::vector<int> keys = {BTN_LEFT, BTN_RIGHT, BTN_MIDDLE, BTN_SIDE, BTN_EXTRA};
        std::vector<int> rels = {REL_X, REL_Y, REL_WHEEL, REL_HWHEEL, REL_WHEEL_HI_RES, REL_HWHEEL_HI_RES};
        mouse_ = UinputDevice::create("swagstream mouse", 0x1209, 0x5701, 1, keys, rels, {}, {}, false, &err_);
        if (!mouse_) return;
    }
    if (!have_mouse_) {  // first state: take the accumulators as the baseline
        have_mouse_ = true;
        MouseState base = s;
        base.buttons = 0;
        mouse_state_ = base;
    }
    MouseState& o = mouse_state_;
    int32_t dx = int32_t(uint32_t(s.acc_dx) - uint32_t(o.acc_dx));
    int32_t dy = int32_t(uint32_t(s.acc_dy) - uint32_t(o.acc_dy));
    int32_t wv = int32_t(uint32_t(s.acc_wheel_v) - uint32_t(o.acc_wheel_v));
    int32_t wh = int32_t(uint32_t(s.acc_wheel_h) - uint32_t(o.acc_wheel_h));
    if (dx) mouse_->emit(EV_REL, REL_X, dx);
    if (dy) mouse_->emit(EV_REL, REL_Y, dy);
    if (wv) {
        mouse_->emit(EV_REL, REL_WHEEL_HI_RES, wv);
        // Legacy notches: emit whenever a 120 boundary is crossed.
        int32_t before = o.acc_wheel_v / 120, after = s.acc_wheel_v / 120;
        if (after != before) mouse_->emit(EV_REL, REL_WHEEL, after - before);
    }
    if (wh) {
        mouse_->emit(EV_REL, REL_HWHEEL_HI_RES, wh);
        int32_t before = o.acc_wheel_h / 120, after = s.acc_wheel_h / 120;
        if (after != before) mouse_->emit(EV_REL, REL_HWHEEL, after - before);
    }
    static const int bmap[] = {BTN_LEFT, BTN_RIGHT, BTN_MIDDLE, BTN_SIDE, BTN_EXTRA};
    UinputDevice* bdev = mouse_.get();
    if (s.abs_valid) {
        if (!abs_mouse_) {
            std::vector<int> keys = {BTN_LEFT, BTN_RIGHT, BTN_MIDDLE};
            std::vector<UinputDevice::Abs> abs = {{ABS_X, 0, 65535, 0, 0}, {ABS_Y, 0, 65535, 0, 0}};
            abs_mouse_ = UinputDevice::create("swagstream absolute pointer", 0x1209, 0x5702, 1, keys, {}, abs,
                                              {INPUT_PROP_POINTER}, false, &err_);
        }
        if (abs_mouse_) {
            if (s.abs_x != o.abs_x || !o.abs_valid) abs_mouse_->emit(EV_ABS, ABS_X, s.abs_x);
            if (s.abs_y != o.abs_y || !o.abs_valid) abs_mouse_->emit(EV_ABS, ABS_Y, s.abs_y);
            bdev = abs_mouse_.get();
        }
    }
    for (int i = 0; i < 5; ++i) {
        uint32_t b = 1u << i;
        if ((o.buttons ^ s.buttons) & b) bdev->emit(EV_KEY, bmap[i], (s.buttons & b) ? 1 : 0);
    }
    mouse_->syn();
    if (bdev != mouse_.get()) bdev->syn();
    o = s;
    ++events_;
}

void InputInjector::keyboard(const KeyboardState& s) {
    if (!kbd_) {
        std::vector<int> keys;
        for (int k = 1; k < 256; ++k) keys.push_back(k);
        kbd_ = UinputDevice::create("swagstream keyboard", 0x1209, 0x5703, 1, keys, {}, {}, {}, false, &err_);
        if (!kbd_) return;
    }
    bool any = false;
    for (int k = 1; k < 256; ++k) {
        if (s.down(unsigned(k)) != kbd_state_.down(unsigned(k))) {
            kbd_->emit(EV_KEY, k, s.down(unsigned(k)) ? 1 : 0);
            any = true;
        }
    }
    if (any) kbd_->syn();
    kbd_state_ = s;
    ++events_;
}

void InputInjector::touch(const TouchState& s) {
    if (!touch_) {
        std::vector<UinputDevice::Abs> abs = {{ABS_X, 0, 65535, 0, 0},
                                              {ABS_Y, 0, 65535, 0, 0},
                                              {ABS_MT_SLOT, 0, 9, 0, 0},
                                              {ABS_MT_TRACKING_ID, 0, 65535, 0, 0},
                                              {ABS_MT_POSITION_X, 0, 65535, 0, 0},
                                              {ABS_MT_POSITION_Y, 0, 65535, 0, 0},
                                              {ABS_MT_PRESSURE, 0, 65535, 0, 0}};
        touch_ = UinputDevice::create("swagstream touchscreen", 0x1209, 0x5704, 1, {BTN_TOUCH}, {}, abs,
                                      {INPUT_PROP_DIRECT}, false, &err_);
        if (!touch_) return;
    }
    // Lift slots whose contact disappeared.
    for (int slot = 0; slot < 10; ++slot) {
        if (touch_slot_id_[size_t(slot)] < 0) continue;
        bool still = false;
        for (auto& c : s.contacts) still |= c.id == touch_slot_id_[size_t(slot)];
        if (!still) {
            touch_->emit(EV_ABS, ABS_MT_SLOT, slot);
            touch_->emit(EV_ABS, ABS_MT_TRACKING_ID, -1);
            touch_slot_id_[size_t(slot)] = -1;
        }
    }
    static int next_tracking = 1;
    bool first = true;
    for (auto& c : s.contacts) {
        int slot = -1;
        for (int i = 0; i < 10; ++i)
            if (touch_slot_id_[size_t(i)] == c.id) slot = i;
        bool fresh = false;
        if (slot < 0) {
            for (int i = 0; i < 10 && slot < 0; ++i)
                if (touch_slot_id_[size_t(i)] < 0) slot = i;
            if (slot < 0) continue;
            touch_slot_id_[size_t(slot)] = c.id;
            fresh = true;
        }
        touch_->emit(EV_ABS, ABS_MT_SLOT, slot);
        if (fresh) touch_->emit(EV_ABS, ABS_MT_TRACKING_ID, (next_tracking++) & 0xffff);
        touch_->emit(EV_ABS, ABS_MT_POSITION_X, c.x);
        touch_->emit(EV_ABS, ABS_MT_POSITION_Y, c.y);
        touch_->emit(EV_ABS, ABS_MT_PRESSURE, c.pressure);
        if (first) {
            touch_->emit(EV_ABS, ABS_X, c.x);
            touch_->emit(EV_ABS, ABS_Y, c.y);
            first = false;
        }
    }
    bool was = !touch_state_.contacts.empty(), now = !s.contacts.empty();
    if (was != now) touch_->emit(EV_KEY, BTN_TOUCH, now ? 1 : 0);
    touch_->syn();
    touch_state_ = s;
    ++events_;
}

void InputInjector::apply(const InputRecord& r) {
    switch (r.kind) {
        case InputKind::Gamepad:
            gamepad(r.index, decode_gamepad(r.body));
            break;
        case InputKind::Mouse:
            mouse(decode_mouse(r.body));
            break;
        case InputKind::Keyboard:
            keyboard(decode_keyboard(r.body));
            break;
        case InputKind::Touch:
            touch(decode_touch(r.body));
            break;
        default:
            break;  // Text: not injected in v0
    }
}

void InputInjector::reset_all() {
    for (size_t i = 0; i < pads_.size(); ++i) {
        if (!pads_[i]) continue;
        GamepadState n;
        n.type = pad_state_[i].type;
        gamepad(uint8_t(i), n);
    }
    if (mouse_) {
        MouseState n = mouse_state_;
        n.buttons = 0;
        mouse(n);
    }
    if (kbd_) keyboard(KeyboardState{});
    if (touch_) touch(TouchState{});
    if (marker_hook) marker_hook(false);
    have_mouse_ = false;
}

void InputInjector::poll_ff() {
    for (size_t i = 0; i < pads_.size(); ++i) {
        auto& dev = pads_[i];
        if (!dev) continue;
        input_event ev;
        while (read(dev->fd(), &ev, sizeof ev) == sizeof ev) {
            if (ev.type == EV_UINPUT && ev.code == UI_FF_UPLOAD) {
                uinput_ff_upload up{};
                up.request_id = uint32_t(ev.value);
                if (ioctl(dev->fd(), UI_BEGIN_FF_UPLOAD, &up) == 0) {
                    dev->effects[up.effect.id] = up.effect;
                    up.retval = 0;
                    ioctl(dev->fd(), UI_END_FF_UPLOAD, &up);
                }
            } else if (ev.type == EV_UINPUT && ev.code == UI_FF_ERASE) {
                uinput_ff_erase er{};
                er.request_id = uint32_t(ev.value);
                if (ioctl(dev->fd(), UI_BEGIN_FF_ERASE, &er) == 0) {
                    dev->effects.erase(int(er.effect_id));
                    er.retval = 0;
                    ioctl(dev->fd(), UI_END_FF_ERASE, &er);
                }
            } else if (ev.type == EV_FF) {
                auto it = dev->effects.find(ev.code);
                Rumble r;
                r.pad_index = uint8_t(i);
                if (ev.value && it != dev->effects.end() && it->second.type == FF_RUMBLE) {
                    r.low = it->second.u.rumble.strong_magnitude;
                    r.high = it->second.u.rumble.weak_magnitude;
                    r.duration_ms = it->second.replay.length;
                }
                if (on_rumble) on_rumble(r);
            }
        }
    }
}

}  // namespace swag::host
