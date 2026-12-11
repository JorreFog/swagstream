// SPDX-License-Identifier: MIT
// swag-kms-helper: the only swagstream binary that needs a privilege (CAP_SYS_ADMIN, file capability).
// It exports the framebuffer currently scanned out on ONE connector's primary plane as dma-buf fds and
// hands them to its parent over the socket on fd 3. Nothing else: no modesetting, no master, no other
// planes/connectors, no arbitrary fb ids. Exits when the parent closes the socket.
//
// Why a capability: DRM_IOCTL_MODE_GETFB2 only fills GEM handles for the DRM master or CAP_SYS_ADMIN
// (drivers/gpu/drm/drm_framebuffer.c). KWin is master on the card, so a capture client needs the cap.
//
// Usage (normally spawned by the capture library):  swag-kms-helper CONNECTOR   (socket on fd 3)
//        swag-kms-helper --check CONNECTOR  -> prints whether handles can be obtained, exit 0 if yes.
#define _GNU_SOURCE
#include "kms_common.h"
#include "kms_helper_proto.h"

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/prctl.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

static int64_t now_ns(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (int64_t)ts.tv_sec * 1000000000ll + ts.tv_nsec;
}

static void fill_target(struct swag_kms_reply *rep, const swag_kms_target *t) {
    rep->crtc_id = t->crtc_id;
    rep->plane_id = t->primary_plane_id;
    rep->mode_w = t->mode_w;
    rep->mode_h = t->mode_h;
    rep->mode_vrefresh_mhz = t->mode_vrefresh_mhz;
}

static int send_reply(int sock, const struct swag_kms_reply *rep, const int *fds, int nfds) {
    struct iovec iov = {(void *)rep, sizeof *rep};
    struct msghdr msg;
    memset(&msg, 0, sizeof msg);
    msg.msg_iov = &iov;
    msg.msg_iovlen = 1;
    char cbuf[CMSG_SPACE(sizeof(int) * SWAG_KMS_MAX_PLANES)];
    if (nfds > 0) {
        memset(cbuf, 0, sizeof cbuf);
        msg.msg_control = cbuf;
        msg.msg_controllen = CMSG_SPACE(sizeof(int) * nfds);
        struct cmsghdr *c = CMSG_FIRSTHDR(&msg);
        c->cmsg_level = SOL_SOCKET;
        c->cmsg_type = SCM_RIGHTS;
        c->cmsg_len = CMSG_LEN(sizeof(int) * nfds);
        memcpy(CMSG_DATA(c), fds, sizeof(int) * nfds);
    }
    ssize_t n;
    do {
        n = sendmsg(sock, &msg, MSG_NOSIGNAL);
    } while (n < 0 && errno == EINTR);
    return n == (ssize_t)sizeof *rep ? 0 : -1;
}

static void export_fb(swag_kms_target *t, uint32_t fb, struct swag_kms_reply *rep, int fds[4], int *nfds,
                      int64_t t0);

static void do_export(swag_kms_target *t, uint32_t expect, struct swag_kms_reply *rep, int fds[4], int *nfds) {
    int64_t t0 = now_ns();
    *nfds = 0;
    uint32_t crtc = 0;
    int64_t fb = swag_kms_current_fb(t, &crtc);
    if (fb <= 0 || crtc != t->crtc_id || !t->crtc_id) {
        // Mode change / enable / disable: re-resolve once.
        swag_kms_resolve(t);
        fb = swag_kms_current_fb(t, &crtc);
    }
    fill_target(rep, t);
    if (fb <= 0 || !t->crtc_id) {
        rep->status = SWAG_KMS_ERR_NOT_LIT;
        rep->err = fb < 0 ? (int32_t)fb : 0;
        return;
    }
    (void)expect; // newest frame wins
    export_fb(t, (uint32_t)fb, rep, fds, nfds, t0);
}

// Cursor/overlay plane fb: exported only while it is on a plane of the target crtc, so the helper can never be
// used to read other outputs' buffers.
static void do_export_plane_fb(swag_kms_target *t, uint32_t want, struct swag_kms_reply *rep, int fds[4],
                               int *nfds) {
    int64_t t0 = now_ns();
    *nfds = 0;
    fill_target(rep, t);
    swag_kms_plane_state ps[SWAG_KMS_MAX_EXTRA];
    int n = swag_kms_extra_planes(t, ps, SWAG_KMS_MAX_EXTRA);
    int ok = 0;
    for (int i = 0; i < n; i++)
        if (ps[i].fb_id == want) ok = 1;
    if (!want || !ok) {
        rep->status = SWAG_KMS_ERR_NOT_OURS;
        return;
    }
    export_fb(t, want, rep, fds, nfds, t0);
}

static void export_fb(swag_kms_target *t, uint32_t fb, struct swag_kms_reply *rep, int fds[4], int *nfds,
                      int64_t t0) {
    swag_kms_fb_info info;
    int r = swag_kms_getfb2(t->fd, (uint32_t)fb, &info);
    if (r) {
        rep->status = SWAG_KMS_ERR_IO;
        rep->err = r;
        return;
    }
    if (!info.num_planes || !info.handles[0]) {
        rep->status = SWAG_KMS_ERR_NO_HANDLES;
        rep->err = -EPERM;
        return;
    }
    int idx[4], uniq = 0;
    r = swag_kms_export_fb(t->fd, &info, fds, &uniq, idx);
    if (r < 0) {
        rep->status = SWAG_KMS_ERR_IO;
        rep->err = r;
        return;
    }
    rep->status = SWAG_KMS_OK;
    rep->fb_id = info.fb_id;
    rep->width = info.width;
    rep->height = info.height;
    rep->pixel_format = info.pixel_format;
    rep->modifier = info.modifier;
    rep->num_planes = info.num_planes;
    for (int i = 0; i < 4; i++) {
        rep->pitches[i] = info.pitches[i];
        rep->offsets[i] = info.offsets[i];
        rep->fd_index[i] = idx[i];
    }
    rep->num_fds = (uint32_t)uniq;
    *nfds = uniq;
    rep->export_ns = now_ns() - t0;
}

int main(int argc, char **argv) {
    prctl(PR_SET_NO_NEW_PRIVS, 1, 0, 0, 0);
    prctl(PR_SET_DUMPABLE, 0, 0, 0, 0);
    if (argc == 3 && strcmp(argv[1], "--check") == 0) {
        swag_kms_target t;
        int r = swag_kms_open(&t, argv[2]);
        if (r) {
            fprintf(stderr, "swag-kms-helper: open %s: %s\n", argv[2], strerror(-r));
            return 2;
        }
        int h = swag_kms_can_get_handles(&t);
        printf("connector=%s crtc=%u plane=%u can_get_handles=%d\n", argv[2], t.crtc_id, t.primary_plane_id, h);
        return h > 0 ? 0 : 1;
    }
    if (argc != 2) {
        fprintf(stderr, "usage: swag-kms-helper CONNECTOR  (socket on fd 3) | --check CONNECTOR\n");
        return 2;
    }
    const int sock = 3;
    int type = 0;
    socklen_t tl = sizeof type;
    if (getsockopt(sock, SOL_SOCKET, SO_TYPE, &type, &tl) || type != SOCK_SEQPACKET) {
        fprintf(stderr, "swag-kms-helper: fd 3 must be a SOCK_SEQPACKET socket\n");
        return 2;
    }
    // Close everything else we may have inherited, except stderr for diagnostics.
    for (int fd = 4; fd < 1024; fd++) close(fd);

    swag_kms_target t;
    int r = swag_kms_open(&t, argv[1]);
    for (;;) {
        struct swag_kms_request req;
        ssize_t n;
        do {
            n = recv(sock, &req, sizeof req, 0);
        } while (n < 0 && errno == EINTR);
        if (n <= 0) break; // parent gone
        struct swag_kms_reply rep;
        memset(&rep, 0, sizeof rep);
        rep.magic = SWAG_KMS_PROTO_MAGIC;
        int fds[4] = {-1, -1, -1, -1}, nfds = 0;
        if (n != (ssize_t)sizeof req || req.magic != SWAG_KMS_PROTO_MAGIC || req.version != SWAG_KMS_PROTO_VERSION) {
            rep.status = SWAG_KMS_ERR_PROTO;
        } else if (r) {
            rep.status = SWAG_KMS_ERR_IO;
            rep.err = r;
            r = swag_kms_open(&t, argv[1]); // retry next time
        } else if (req.op == SWAG_KMS_OP_HELLO) {
            if (!t.crtc_id) swag_kms_resolve(&t);
            fill_target(&rep, &t);
            int h = swag_kms_can_get_handles(&t);
            rep.status = h > 0 ? SWAG_KMS_OK : (h == 0 ? SWAG_KMS_ERR_NO_HANDLES : SWAG_KMS_ERR_NOT_LIT);
            rep.err = h < 0 ? h : 0;
        } else if (req.op == SWAG_KMS_OP_EXPORT_PRIMARY) {
            do_export(&t, req.expect_fb_id, &rep, fds, &nfds);
        } else if (req.op == SWAG_KMS_OP_EXPORT_PLANE_FB) {
            do_export_plane_fb(&t, req.expect_fb_id, &rep, fds, &nfds);
        } else {
            rep.status = SWAG_KMS_ERR_PROTO;
        }
        int sr = send_reply(sock, &rep, fds, nfds);
        for (int i = 0; i < nfds; i++) close(fds[i]);
        if (sr) break;
    }
    swag_kms_close(&t);
    return 0;
}
