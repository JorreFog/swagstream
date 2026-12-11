// Internal helpers shared by the swagstream video sources. Not part of the public API.
#pragma once

#include <android/log.h>
#include <stdint.h>
#include <time.h>

#include <atomic>
#include <string>
#include <vector>

#define SWV_TAG "swagvideo"
#define SWV_LOGI(...) __android_log_print(ANDROID_LOG_INFO, SWV_TAG, __VA_ARGS__)
#define SWV_LOGW(...) __android_log_print(ANDROID_LOG_WARN, SWV_TAG, __VA_ARGS__)
#define SWV_LOGE(...) __android_log_print(ANDROID_LOG_ERROR, SWV_TAG, __VA_ARGS__)

namespace swv {

inline int64_t now_ns() {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (int64_t)ts.tv_sec * 1000000000LL + ts.tv_nsec;
}

// Signal time of a sync_file fence (CLOCK_MONOTONIC ns): >0 signalled at that time, 0 not yet, -1 error/invalid.
int64_t fence_signal_time(int fd);
// Wait up to timeout_ms for a fence; returns as fence_signal_time() afterwards.
int64_t fence_wait(int fd, int timeout_ms);

// Vendor parameter names the codec declares (MediaCodec.getSupportedVendorParameters via JNI). Empty on failure.
std::vector<std::string> query_vendor_params(const char *codec_name);

// Per-frame telemetry record. Fields are written from different threads; each is an independent atomic.
struct FrameRec {
    std::atomic<uint32_t> id{0xffffffffu};
    std::atomic<uint32_t> bytes{0};
    std::atomic<uint32_t> parts{0};
    std::atomic<int64_t> host_capture{0};
    std::atomic<int64_t> rx_first{0}, rx_last{0};
    std::atomic<int64_t> q_first{0}, q_last{0};       // first / last queueInputBuffer
    std::atomic<int64_t> codec_out{0};                // onAsyncOutputAvailable
    std::atomic<int64_t> image{0};                    // AImageReader image available (SC mode)
    std::atomic<int64_t> decoded{0};                  // decoder output fence signalled (or = image if no fence)
    std::atomic<int64_t> txn{0};                      // ASurfaceTransaction_apply (or releaseOutputBuffer in DIRECT)
    std::atomic<int64_t> commit{0};                   // OnCommit callback
    std::atomic<int64_t> latch{0};                    // stats latch time
    std::atomic<int64_t> complete{0};                 // OnComplete callback
    std::atomic<int64_t> present{0};                  // present fence signal time
    std::atomic<int32_t> flags{0};                    // FR_* below
    std::atomic<int32_t> marker_bits{-1};             // harness marker read from the decoded frame
    std::atomic<bool> marker_reported{false};

    void reset(uint32_t new_id) {
        bytes = 0; parts = 0; host_capture = 0; rx_first = 0; rx_last = 0; q_first = 0; q_last = 0;
        codec_out = 0; image = 0; decoded = 0; txn = 0; commit = 0; latch = 0; complete = 0; present = 0;
        flags = 0; marker_bits = -1; marker_reported = false;
        id.store(new_id, std::memory_order_release);
    }
};

enum : int32_t {
    FR_KEY = 1,
    FR_DROPPED_BY_US = 2,    // ONE_IN_FLIGHT replaced it before submission
    FR_HAD_FENCE = 4,        // decoder handed an acquire fence
};

}  // namespace swv
