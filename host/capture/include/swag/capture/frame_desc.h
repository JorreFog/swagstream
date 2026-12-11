// SPDX-License-Identifier: MIT
// A captured frame: a dma-buf backed framebuffer plus its layout. Produced by KmsCapture (scan-out fb of
// the dummy plug) or by the test-pattern source; consumed by the GPU import/CSC stage.
#pragma once

#include <cstdint>
#include <memory>
#include <vector>

namespace swag::capture {

constexpr uint64_t kModifierInvalid = 0x00ffffffffffffffull;

// Owns the dma-buf fds (closed on destruction).
struct DmabufFds {
    int fds[4] = {-1, -1, -1, -1};
    int count = 0;
    DmabufFds() = default;
    DmabufFds(const DmabufFds&) = delete;
    DmabufFds& operator=(const DmabufFds&) = delete;
    ~DmabufFds();
};

struct OverlayDesc;

struct FrameDesc {
    uint32_t fb_id = 0;          // KMS fb id (or synthetic id for the test source)
    uint64_t buffer_key = 0;     // identity of the underlying buffer: dma-buf inode of plane 0 (fb ids get reused)
    uint32_t width = 0, height = 0;
    uint32_t fourcc = 0;         // DRM fourcc, e.g. 'AR24', 'AB30', 'AB4H'
    uint64_t modifier = kModifierInvalid;
    uint32_t num_planes = 0;
    uint32_t pitches[4] = {};
    uint32_t offsets[4] = {};
    int fd_index[4] = {-1, -1, -1, -1}; // index into fds->fds
    std::shared_ptr<DmabufFds> fds;     // may be null when the importer already has this buffer cached

    // Timing (CLOCK_MONOTONIC ns)
    int64_t detect_ns = 0;  // poll loop saw the fb id change (commit time + poll quantum)
    int64_t acquire_ns = 0; // fds in hand
    uint64_t frame_number = 0; // test source: pattern frame counter (else 0)

    // Cursor/overlay planes on top of this fb (KMS: planes of the same crtc), bottom to top.
    std::vector<OverlayDesc> overlays;
};

struct OverlayDesc {
    std::shared_ptr<FrameDesc> buf;   // the plane's fb (no nested overlays)
    uint32_t plane_type = 0;          // DRM: 0 overlay, 2 cursor
    float dst_x = 0, dst_y = 0, dst_w = 0, dst_h = 0;  // on the crtc / primary, pixels
    float src_x = 0, src_y = 0, src_w = 0, src_h = 0;  // in buf, pixels
};

}  // namespace swag::capture
