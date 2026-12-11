// GPU marker reader (internal). See swv_marker.cpp.
#pragma once

#include <android/hardware_buffer.h>

#include <condition_variable>
#include <deque>
#include <functional>
#include <mutex>
#include <thread>
#include <vector>

#include "swv_internal.h"

namespace swv {

class MarkerReader {
public:
    // done(frame_id, token, bits (-1 = failed/skipped), t_read_ns) is called on the reader thread for every
    // pushed frame, after the reader no longer touches the buffer.
    using Done = std::function<void(uint32_t, void *, int, int64_t)>;
    // probe(frame_id, n, codes[3n]) for probe mode
    using ProbeDone = std::function<void(uint32_t, int, const float *)>;
    MarkerReader(int x, int y, int cell_px, int cells, Done done);
    // Probe mode: raw Y'CbCr code values (8x8 mean) at up to 32 points, scaled by code_max (1023 for 10-bit).
    MarkerReader(const std::vector<std::pair<int, int>> &pts, float code_max, Done done, ProbeDone probe);
    ~MarkerReader();
    // Takes ownership of fence_fd (decoder acquire fence, may be -1); acquires its own ref on ahb.
    void push(uint32_t id, void *token, AHardwareBuffer *ahb, int fence_fd);

private:
    struct Job { uint32_t id; void *token; AHardwareBuffer *ahb; int fence; };
    struct Gl;
    void loop();
    int x_ = 0, y_ = 0, cell_px_ = 0, cells_ = 1;
    Done done_;
    bool probe_mode_ = false;
    std::vector<std::pair<int, int>> pts_;
    float code_max_ = 1023.f;
    ProbeDone probe_;
    std::mutex mu_;
    std::condition_variable cv_;
    std::deque<Job> jobs_;
    bool stop_ = false;
    std::thread thread_;
};

}  // namespace swv
