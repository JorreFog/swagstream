// M3 experiment: front-buffer presentation (SWV_PRESENT_FRONTBUFFER). See swv_frontbuffer.cpp.
#pragma once
#include <android/native_window.h>
#include <media/NdkImage.h>

#include <condition_variable>
#include <functional>
#include <mutex>
#include <thread>

#include "swv_internal.h"

namespace swv {

class FrontBuffer {
public:
    // shown(id, t_submit_ns, gpu_done_fence_fd): called after each frame's draw was submitted; the receiver owns
    // the fd (-1 if none). release(img, fence_fd): give a decoded image back (the session's release path).
    using Shown = std::function<void(uint32_t, int64_t, int)>;
    using Release = std::function<void(AImage *, int)>;
    FrontBuffer(ANativeWindow *win, bool single_buffer, Shown shown, Release release);
    ~FrontBuffer();
    void push(uint32_t id, AImage *img, int fence);  // takes img + fence; latest frame wins
    bool single() const { return single_; }

private:
    struct Gl;
    struct Pending { uint32_t id = 0; AImage *img = nullptr; int fence = -1; };
    bool init(Gl &g);
    void loop();
    static void raise_thread_priority_fb();

    ANativeWindow *win_;
    bool want_single_;
    Shown shown_;
    Release release_;
    std::mutex mu_;
    std::condition_variable cv_;
    Pending pending_;
    bool stop_ = false;
    std::atomic<bool> single_{false};
    std::atomic<uint64_t> dropped_{0};
    std::thread thread_;
};

}  // namespace swv
