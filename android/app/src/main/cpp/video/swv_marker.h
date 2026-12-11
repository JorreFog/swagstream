// GPU marker reader (internal). See swv_marker.cpp.
#pragma once

#include <android/hardware_buffer.h>

#include <condition_variable>
#include <deque>
#include <functional>
#include <mutex>
#include <thread>

#include "swv_internal.h"

namespace swv {

class MarkerReader {
public:
    // done(frame_id, token, bits (-1 = failed/skipped), t_read_ns) is called on the reader thread for every
    // pushed frame, after the reader no longer touches the buffer.
    using Done = std::function<void(uint32_t, void *, int, int64_t)>;
    MarkerReader(int x, int y, int cell_px, int cells, Done done);
    ~MarkerReader();
    // Takes ownership of fence_fd (decoder acquire fence, may be -1); acquires its own ref on ahb.
    void push(uint32_t id, void *token, AHardwareBuffer *ahb, int fence_fd);

private:
    struct Job { uint32_t id; void *token; AHardwareBuffer *ahb; int fence; };
    struct Gl;
    void loop();
    int x_, y_, cell_px_, cells_;
    Done done_;
    std::mutex mu_;
    std::condition_variable cv_;
    std::deque<Job> jobs_;
    bool stop_ = false;
    std::thread thread_;
};

}  // namespace swv
