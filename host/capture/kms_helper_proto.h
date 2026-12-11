// SPDX-License-Identifier: MIT
// Wire protocol between the unprivileged capture code and swag-kms-helper (CAP_SYS_ADMIN).
// Transport: SOCK_SEQPACKET socketpair, helper gets its end as fd 3. One request -> one reply.
// Reply carries dma-buf fds via SCM_RIGHTS (num_fds of them, in fd_index order).
#pragma once

#include <stdint.h>

#define SWAG_KMS_PROTO_MAGIC 0x534b4d53u /* 'SKMS' */
#define SWAG_KMS_PROTO_VERSION 1u

enum swag_kms_op {
    SWAG_KMS_OP_HELLO = 1,          // reply: status + target info (crtc, plane, mode)
    SWAG_KMS_OP_EXPORT_PRIMARY = 2, // export the fb currently on the connector's primary plane
};

enum swag_kms_status {
    SWAG_KMS_OK = 0,
    SWAG_KMS_ERR_NOT_LIT = 1,  // connector has no crtc / plane has no fb
    SWAG_KMS_ERR_NO_HANDLES = 2, // GETFB2 returned no handles (helper lacks CAP_SYS_ADMIN)
    SWAG_KMS_ERR_IO = 3,
    SWAG_KMS_ERR_PROTO = 4,
};

struct swag_kms_request {
    uint32_t magic;
    uint32_t version;
    uint32_t op;
    uint32_t expect_fb_id; // EXPORT_PRIMARY: 0 = whatever is current; else only export if still current
};

struct swag_kms_reply {
    uint32_t magic;
    uint32_t status;
    int32_t err; // -errno detail
    uint32_t crtc_id;
    uint32_t plane_id;
    uint32_t mode_w, mode_h, mode_vrefresh_mhz;
    // EXPORT_PRIMARY:
    uint32_t fb_id;
    uint32_t width, height, pixel_format;
    uint64_t modifier;
    uint32_t num_planes;
    uint32_t pitches[4];
    uint32_t offsets[4];
    int32_t fd_index[4]; // which received fd backs plane i
    uint32_t num_fds;
    int64_t export_ns; // helper-side cost of GETPLANE+GETFB2+PRIME+GEM_CLOSE
};
