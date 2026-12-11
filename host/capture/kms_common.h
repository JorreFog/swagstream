// SPDX-License-Identifier: MIT
// Minimal KMS helpers on raw DRM ioctls (no libdrm), shared by the unprivileged capture code
// and the small privileged swag-kms-helper. C so the helper stays tiny and has no C++ runtime.
#pragma once

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define SWAG_KMS_MAX_PLANES 4

#define SWAG_KMS_MAX_EXTRA 8
enum { SWAG_KMS_P_CRTC_X, SWAG_KMS_P_CRTC_Y, SWAG_KMS_P_CRTC_W, SWAG_KMS_P_CRTC_H, SWAG_KMS_P_SRC_X, SWAG_KMS_P_SRC_Y,
       SWAG_KMS_P_SRC_W, SWAG_KMS_P_SRC_H, SWAG_KMS_P_ZPOS, SWAG_KMS_P_COUNT };

typedef struct swag_kms_target {
    int fd;                  // /dev/dri/cardN, opened O_RDWR|O_CLOEXEC
    char card_path[64];
    char connector_name[32]; // e.g. "HDMI-A-1"
    uint32_t connector_id;
    uint32_t crtc_id;        // 0 if the connector is not lit
    uint32_t crtc_index;
    uint32_t primary_plane_id;
    uint32_t mode_w, mode_h;
    uint32_t mode_vrefresh_mhz; // refresh in milli-Hz computed from the mode timings
    // Non-primary planes (overlay = 0, cursor = 2) that can sit on our crtc, with their property ids.
    uint32_t n_extra;
    struct {
        uint32_t id, type;
        uint32_t prop[SWAG_KMS_P_COUNT];
    } extra[SWAG_KMS_MAX_EXTRA];
} swag_kms_target;

// State of an overlay/cursor plane currently on the target's crtc.
typedef struct swag_kms_plane_state {
    uint32_t plane_id, type, fb_id;
    int32_t crtc_x, crtc_y;     // destination on the crtc (may be negative for a cursor at the left/top edge)
    uint32_t crtc_w, crtc_h;
    uint32_t src_x, src_y, src_w, src_h; // 16.16 fixed point, in the fb
    uint32_t zpos;
} swag_kms_plane_state;

// Overlay/cursor planes currently on our crtc (unprivileged, ~1 us per candidate + ~3 us per active plane).
// Returns the count (sorted by zpos, then type), or -errno.
int swag_kms_extra_planes(const swag_kms_target *t, swag_kms_plane_state *out, int max);

typedef struct swag_kms_fb_info {
    uint32_t fb_id;
    uint32_t width, height;
    uint32_t pixel_format;   // DRM fourcc
    uint64_t modifier;
    uint32_t num_planes;
    uint32_t pitches[SWAG_KMS_MAX_PLANES];
    uint32_t offsets[SWAG_KMS_MAX_PLANES];
    uint32_t handles[SWAG_KMS_MAX_PLANES]; // 0 when not privileged
} swag_kms_fb_info;

// Open the card that has `connector_name` and resolve CRTC + primary plane.
// Returns 0 on success (crtc_id may be 0 if the connector is disabled), -errno otherwise.
int swag_kms_open(swag_kms_target *t, const char *connector_name);
// Re-resolve CRTC/plane (after a mode change or enable). 0 = ok.
int swag_kms_resolve(swag_kms_target *t);
void swag_kms_close(swag_kms_target *t);

// Current fb on the primary plane (DRM_IOCTL_MODE_GETPLANE, no privileges needed).
// Returns fb id (0 = none) or -errno. Also returns the plane's crtc in *crtc_out if non-NULL.
int64_t swag_kms_current_fb(const swag_kms_target *t, uint32_t *crtc_out);

// DRM_IOCTL_MODE_GETFB2. Handles are only filled when the caller is DRM master or has CAP_SYS_ADMIN.
int swag_kms_getfb2(int fd, uint32_t fb_id, swag_kms_fb_info *out);

// Export the fb's GEM handles as dma-buf fds (deduplicated: fds[i] may equal fds[j]) and close the
// GEM handles. fds must hold SWAG_KMS_MAX_PLANES; unused entries are set to -1.
// Returns number of distinct fds opened (>=1) or -errno.
int swag_kms_export_fb(int fd, swag_kms_fb_info *info, int fds[SWAG_KMS_MAX_PLANES], int *num_unique,
                       int fd_index[SWAG_KMS_MAX_PLANES]);

typedef struct swag_kms_hdr_state {
    int valid;          // properties found
    uint32_t colorspace;  // connector "Colorspace" enum value (9 = BT2020_RGB)
    int has_metadata;   // HDR_OUTPUT_METADATA blob set
    uint8_t eotf;       // 0 SDR gamma, 2 = SMPTE ST 2084 (PQ), 3 = HLG
    uint16_t primaries[3][2]; // x,y in 0.00002 units (R,G,B as sent by the compositor)
    uint16_t white[2];
    uint16_t max_lum;   // cd/m2
    uint16_t min_lum;   // 0.0001 cd/m2
    uint16_t max_cll, max_fall; // cd/m2
    // Sink's EDID HDR static metadata block (CTA-861.3): what the compositor tone-maps to, so the real
    // upper bound of the scan-out content (KWin's HDR_OUTPUT_METADATA max can be lower than the pixels).
    float edid_max_lum, edid_max_avg, edid_min_lum; // cd/m2, 0 = not advertised
} swag_kms_hdr_state;

// Read the connector's Colorspace + HDR_OUTPUT_METADATA (unprivileged). 0 = ok.
int swag_kms_hdr(const swag_kms_target *t, swag_kms_hdr_state *out);

// Is this process allowed to see GEM handles (DRM master or CAP_SYS_ADMIN)? Probes with GETFB2.
int swag_kms_can_get_handles(const swag_kms_target *t);

#ifdef __cplusplus
}
#endif
