// SPDX-License-Identifier: MIT
// KMS scan-out capture of one connector (the dummy plug, HDMI-A-1 by default).
//
// - poll_fb_id(): DRM_IOCTL_MODE_GETPLANE on the primary plane, unprivileged, ~1 us. The capture trigger:
//   poll at 2-4 kHz, a changed fb id = KWin committed a new frame.
// - acquire(): exports the current fb as dma-buf fds. Needs CAP_SYS_ADMIN (or DRM master) for the GEM
//   handles; done either in-process (if this process has the cap) or through swag-kms-helper.
#pragma once

#include <memory>
#include <string>

#include "swag/capture/frame_desc.h"

namespace swag::capture {

struct KmsCaptureOptions {
    std::string connector = "HDMI-A-1";
    std::string helper_path;  // empty: $SWAG_KMS_HELPER, /usr/local/libexec/swagstream/swag-kms-helper, next to exe
    bool allow_direct = true;  // use GETFB2 in-process if this process can get handles
    bool overlays = true;      // also capture cursor/overlay planes of the crtc (and trigger on cursor moves)
};

// What the compositor is sending to the connector (Colorspace + HDR_OUTPUT_METADATA).
struct HdrInfo {
    bool hdr = false;        // eotf is PQ or HLG
    uint8_t eotf = 0;        // 0 SDR, 2 PQ (SMPTE ST 2084), 3 HLG
    bool bt2020 = false;     // Colorspace BT2020_RGB/YCC
    uint16_t primaries[3][2] = {};  // R,G,B x,y in 0.00002 units
    uint16_t white[2] = {};
    uint16_t max_lum = 0;    // cd/m2
    uint16_t min_lum = 0;    // 0.0001 cd/m2
    uint16_t max_cll = 0, max_fall = 0;
    float edid_max_lum = 0;  // sink EDID peak: what KWin tone-maps to (scan-out can exceed max_lum)
    bool operator==(const HdrInfo&) const = default;
};

struct KmsModeInfo {
    uint32_t crtc_id = 0, plane_id = 0;
    uint32_t width = 0, height = 0;
    double refresh_hz = 0;
};

class KmsCapture {
public:
    static std::unique_ptr<KmsCapture> open(const KmsCaptureOptions& opt, std::string* err);
    ~KmsCapture();

    // Current fb id on the primary plane: >0 fb, 0 none, <0 -errno. Cheap, unprivileged.
    int64_t poll_fb_id();
    // Block (sleep-polling at poll_hz) until the fb id differs from `last`, or (overlays on) a cursor/overlay
    // plane changed since the last acquire(), or timeout. Returns the current fb id, 0 on timeout, <0 on error.
    // *detect_ns = CLOCK_MONOTONIC time of the poll that saw the change.
    int64_t wait_fb_change(int64_t last, double poll_hz, int64_t timeout_ns, int64_t* detect_ns);

    // Export the fb currently on the plane. Fills out.fds and layout; out.fb_id may be newer than the
    // last polled id (newest frame wins).
    bool acquire(FrameDesc& out, std::string* err);

    KmsModeInfo mode() const;
    HdrInfo hdr() const;  // reads connector properties (~10 us, unprivileged)
    bool via_helper() const;
    std::string describe() const;  // human-readable path/privilege summary

    // Last helper/direct export cost in ns (GETPLANE+GETFB2+PRIME+GEM_CLOSE, + IPC if helper).
    int64_t last_export_ns() const;
    int64_t last_export_ipc_ns() const;
    uint64_t overlay_frames() const;  // acquires that carried >= 1 overlay plane

    struct Impl;  // implementation detail (kms_capture.cpp)

private:
    KmsCapture();
    std::unique_ptr<Impl> impl_;
};

int64_t mono_ns();

}  // namespace swag::capture
