// SPDX-License-Identifier: MIT
// swag-vblankprobe: relate fb-id changes (KWin commits, seen by GETPLANE polling) to the CRTC's vblanks
// (drmCrtcQueueSequence events, unprivileged). Needs nvidia_drm vblank support.
//
//   swag-vblankprobe [CONNECTOR] [seconds] [poll_hz]
//
// Prints: vblank interval stats (VRR shows up as varying intervals), event wake latency (vblank timestamp ->
// our read() return), and for each fb change the lead time to the next vblank (commit -> scan-out start) and
// whether more than one commit landed in one refresh.
#define _GNU_SOURCE
#include "kms_common.h"

#include <drm/drm.h>
#include <drm/drm_mode.h>
#include <errno.h>
#include <poll.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <time.h>
#include <unistd.h>

// nvidia-drm 620 stamps vblank/sequence events in CLOCK_MONOTONIC_RAW (measured: equal to RAW within the
// ~0.3 ms vblank->scan-out offset, while CLOCK_MONOTONIC differed by 63 ms right after boot under NTP slew),
// so everything here is in RAW.
static int64_t now_ns(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC_RAW, &ts);
    return (int64_t)ts.tv_sec * 1000000000LL + ts.tv_nsec;
}

#define MAXEV 200000
static int64_t vb_ts[MAXEV], vb_wake[MAXEV];
static uint64_t vb_seq[MAXEV];
static int nvb;
static int64_t fb_ts[MAXEV];
static uint32_t fb_id[MAXEV];
static int nfb;
static volatile int stop_flag;

struct poll_args {
    swag_kms_target *t;
    double hz;
};

static void *poll_thread(void *p) {
    struct poll_args *a = p;
    int64_t last = swag_kms_current_fb(a->t, NULL);
    struct timespec t0;
    clock_gettime(CLOCK_MONOTONIC, &t0);
    int64_t period = (int64_t)(1e9 / a->hz), next = (int64_t)t0.tv_sec * 1000000000LL + t0.tv_nsec;
    while (!stop_flag) {
        int64_t fb = swag_kms_current_fb(a->t, NULL);
        if (fb > 0 && fb != last) {
            if (nfb < MAXEV) {
                fb_ts[nfb] = now_ns();
                fb_id[nfb] = (uint32_t)fb;
                nfb++;
            }
            last = fb;
        }
        next += period;
        struct timespec ts = {(time_t)(next / 1000000000LL), (long)(next % 1000000000LL)};
        clock_nanosleep(CLOCK_MONOTONIC, TIMER_ABSTIME, &ts, NULL);
    }
    return NULL;
}

static int queue_seq(int fd, uint32_t crtc, uint64_t user) {
    struct drm_crtc_queue_sequence q;
    memset(&q, 0, sizeof q);
    q.crtc_id = crtc;
    q.flags = DRM_CRTC_SEQUENCE_RELATIVE;
    q.sequence = 1;
    q.user_data = user;
    return ioctl(fd, DRM_IOCTL_CRTC_QUEUE_SEQUENCE, &q);
}

static int cmp64(const void *a, const void *b) {
    int64_t x = *(const int64_t *)a, y = *(const int64_t *)b;
    return x < y ? -1 : x > y;
}
static void stats(const char *name, int64_t *v, int n) {
    if (n <= 0) {
        printf("%-34s n=0\n", name);
        return;
    }
    qsort(v, (size_t)n, sizeof *v, cmp64);
    printf("%-34s n=%-6d min %7.3f  p50 %7.3f  p90 %7.3f  p99 %7.3f  max %7.3f ms\n", name, n, v[0] / 1e6,
           v[n / 2] / 1e6, v[n * 9 / 10] / 1e6, v[(n * 99) / 100] / 1e6, v[n - 1] / 1e6);
}

int main(int argc, char **argv) {
    const char *conn = argc > 1 ? argv[1] : "HDMI-A-1";
    double secs = argc > 2 ? atof(argv[2]) : 5;
    double hz = argc > 3 ? atof(argv[3]) : 4000;
    swag_kms_target t;
    if (swag_kms_open(&t, conn) || swag_kms_resolve(&t) || !t.crtc_id) {
        fprintf(stderr, "cannot open/resolve %s (lit?)\n", conn);
        return 1;
    }
    printf("card=%s connector=%s crtc=%u mode=%ux%u@%.3fHz\n", t.card_path, conn, t.crtc_id, t.mode_w, t.mode_h,
           t.mode_vrefresh_mhz / 1000.0);
    struct drm_crtc_get_sequence gs;
    memset(&gs, 0, sizeof gs);
    gs.crtc_id = t.crtc_id;
    if (ioctl(t.fd, DRM_IOCTL_CRTC_GET_SEQUENCE, &gs)) {
        perror("DRM_IOCTL_CRTC_GET_SEQUENCE (vblank support?)");
        return 1;
    }
    int64_t t0 = now_ns();
    printf("get_sequence: active=%u seq=%llu ns=%lld (now-ns = %.3f ms)\n", gs.active, (unsigned long long)gs.sequence,
           (long long)gs.sequence_ns, (t0 - (int64_t)gs.sequence_ns) / 1e6);
    // A second fd for events so the poll thread's ioctls never contend with read().
    swag_kms_target te = t;
    if (swag_kms_open(&te, conn) || swag_kms_resolve(&te)) return 1;
    struct poll_args pa = {&t, hz};
    pthread_t th;
    pthread_create(&th, NULL, poll_thread, &pa);
    if (queue_seq(te.fd, te.crtc_id, 1)) {
        perror("DRM_IOCTL_CRTC_QUEUE_SEQUENCE");
        return 1;
    }
    int64_t end = t0 + (int64_t)(secs * 1e9);
    char buf[1024];
    while (now_ns() < end && nvb < MAXEV) {
        struct pollfd pf = {te.fd, POLLIN, 0};
        if (poll(&pf, 1, 200) <= 0) continue;
        ssize_t r = read(te.fd, buf, sizeof buf);
        int64_t wake = now_ns();
        for (ssize_t off = 0; off + (ssize_t)sizeof(struct drm_event) <= r;) {
            struct drm_event *e = (struct drm_event *)(buf + off);
            if (e->type == DRM_EVENT_CRTC_SEQUENCE) {
                struct drm_event_crtc_sequence *s = (struct drm_event_crtc_sequence *)e;
                vb_ts[nvb] = s->time_ns;
                vb_seq[nvb] = s->sequence;
                vb_wake[nvb] = wake;
                nvb++;
                queue_seq(te.fd, te.crtc_id, 1);
            }
            off += e->length;
        }
    }
    stop_flag = 1;
    pthread_join(th, NULL);

    static int64_t a[MAXEV];
    int n = 0, missed = 0;
    for (int i = 1; i < nvb; i++) {
        a[n++] = vb_ts[i] - vb_ts[i - 1];
        missed += (int)(vb_seq[i] - vb_seq[i - 1] - 1);
    }
    printf("vblank events %d in %.2f s (%.2f Hz), sequence gaps %d\n", nvb,
           nvb > 1 ? (vb_ts[nvb - 1] - vb_ts[0]) / 1e9 : 0.0,
           nvb > 1 ? (nvb - 1) * 1e9 / (double)(vb_ts[nvb - 1] - vb_ts[0]) : 0.0, missed);
    stats("vblank interval", a, n);
    n = 0;
    for (int i = 0; i < nvb; i++) a[n++] = vb_wake[i] - vb_ts[i];
    stats("vblank ts -> event read (wake)", a, n);
    // fb changes vs vblanks
    n = 0;
    int j = 0, multi = 0, after_last = 0;
    static int64_t b[MAXEV];
    int nb = 0;
    for (int i = 0; i < nfb; i++) {
        while (j < nvb && vb_ts[j] <= fb_ts[i]) j++;
        if (j >= nvb) {
            after_last++;
            continue;
        }
        if (j > 0) b[nb++] = fb_ts[i] - vb_ts[j - 1];
        a[n++] = vb_ts[j] - fb_ts[i];
        if (i > 0 && fb_ts[i - 1] > (j > 0 ? vb_ts[j - 1] : 0) && fb_ts[i - 1] < vb_ts[j]) multi++;
    }
    printf("fb changes %d (%.2f /s); >1 change within one refresh: %d\n", nfb,
           nfb / ((end - t0) / 1e9), multi);
    stats("fb change seen -> next vblank", a, n);
    stats("previous vblank -> fb change seen", b, nb);
    return 0;
}
