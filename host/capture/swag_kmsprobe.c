// SPDX-License-Identifier: MIT
// swag-kmsprobe: read-only probe of a connector's primary plane. Prints CRTC/plane/fb info, whether this
// process can get GEM handles (DRM master or CAP_SYS_ADMIN), and polls the fb id to measure commit cadence.
// Usage: swag-kmsprobe [CONNECTOR] [seconds] [poll_hz]
#define _GNU_SOURCE
#include "kms_common.h"

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

static int64_t now_ns(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (int64_t)ts.tv_sec * 1000000000ll + ts.tv_nsec;
}

static int cmp_i64(const void *a, const void *b) {
    int64_t x = *(const int64_t *)a, y = *(const int64_t *)b;
    return x < y ? -1 : x > y;
}

int main(int argc, char **argv) {
    const char *conn = argc > 1 ? argv[1] : "HDMI-A-1";
    double secs = argc > 2 ? atof(argv[2]) : 3.0;
    double hz = argc > 3 ? atof(argv[3]) : 4000.0;
    swag_kms_target t;
    int r = swag_kms_open(&t, conn);
    if (r) {
        fprintf(stderr, "open %s: %s\n", conn, strerror(-r));
        return 1;
    }
    printf("card=%s connector=%s id=%u crtc=%u plane=%u mode=%ux%u@%.3fHz\n", t.card_path, t.connector_name,
           t.connector_id, t.crtc_id, t.primary_plane_id, t.mode_w, t.mode_h, t.mode_vrefresh_mhz / 1000.0);
    if (!t.crtc_id) {
        printf("connector not lit (no crtc)\n");
        return 2;
    }
    int64_t fb = swag_kms_current_fb(&t, NULL);
    swag_kms_fb_info info;
    if (fb > 0 && swag_kms_getfb2(t.fd, (uint32_t)fb, &info) == 0) {
        printf("fb=%lld %ux%u fourcc=%.4s modifier=0x%016llx planes=%u pitch0=%u offset0=%u\n", (long long)fb,
               info.width, info.height, (const char *)&info.pixel_format, (unsigned long long)info.modifier,
               info.num_planes, info.pitches[0], info.offsets[0]);
    }
    swag_kms_hdr_state hs;
    if (swag_kms_hdr(&t, &hs) == 0)
        printf("colorspace=%u hdr_metadata=%d eotf=%u max_lum=%u min_lum=%u(0.0001) max_cll=%u max_fall=%u "
               "R=(%u,%u) G=(%u,%u) B=(%u,%u) W=(%u,%u)\n",
               hs.colorspace, hs.has_metadata, hs.eotf, hs.max_lum, hs.min_lum, hs.max_cll, hs.max_fall,
               hs.primaries[0][0], hs.primaries[0][1], hs.primaries[1][0], hs.primaries[1][1], hs.primaries[2][0],
               hs.primaries[2][1], hs.white[0], hs.white[1]);
    printf("edid hdr: max %.1f avg %.1f min %.4f nits\n", hs.edid_max_lum, hs.edid_max_avg, hs.edid_min_lum);
    printf("extra planes possible on crtc:");
    for (uint32_t e = 0; e < t.n_extra; e++) printf(" %u(type %u)", t.extra[e].id, t.extra[e].type);
    printf("\n");
    swag_kms_plane_state ps[SWAG_KMS_MAX_EXTRA];
    int np = swag_kms_extra_planes(&t, ps, SWAG_KMS_MAX_EXTRA);
    for (int i = 0; i < np; i++)
        printf("  active plane %u type %u fb %u dst %d,%d %ux%u src %.1f,%.1f %.1fx%.1f zpos %u\n", ps[i].plane_id,
               ps[i].type, ps[i].fb_id, ps[i].crtc_x, ps[i].crtc_y, ps[i].crtc_w, ps[i].crtc_h, ps[i].src_x / 65536.0,
               ps[i].src_y / 65536.0, ps[i].src_w / 65536.0, ps[i].src_h / 65536.0, ps[i].zpos);
    int h = swag_kms_can_get_handles(&t);
    printf("can_get_handles=%d (%s)\n", h, h > 0 ? "master or CAP_SYS_ADMIN" : "no: needs CAP_SYS_ADMIN helper");

    // Poll cadence
    int64_t period = (int64_t)(1e9 / hz);
    int64_t end = now_ns() + (int64_t)(secs * 1e9);
    int64_t last_change = 0, cost_sum = 0, polls = 0;
    int64_t *iv = calloc(100000, sizeof(int64_t));
    size_t niv = 0;
    int64_t prev = fb;
    struct timespec next;
    clock_gettime(CLOCK_MONOTONIC, &next);
    while (now_ns() < end) {
        int64_t t0 = now_ns();
        int64_t cur = swag_kms_current_fb(&t, NULL);
        int64_t t1 = now_ns();
        cost_sum += t1 - t0;
        polls++;
        if (cur != prev) {
            if (last_change && niv < 100000) iv[niv++] = t1 - last_change;
            last_change = t1;
            prev = cur;
        }
        next.tv_nsec += period;
        while (next.tv_nsec >= 1000000000) {
            next.tv_nsec -= 1000000000;
            next.tv_sec++;
        }
        clock_nanosleep(CLOCK_MONOTONIC, TIMER_ABSTIME, &next, NULL);
    }
    printf("polls=%lld avg_getplane_us=%.2f changes=%zu\n", (long long)polls, cost_sum / 1000.0 / polls, niv + 1);
    if (niv) {
        qsort(iv, niv, sizeof(int64_t), cmp_i64);
        printf("change interval ms: min=%.3f p50=%.3f p90=%.3f p99=%.3f max=%.3f\n", iv[0] / 1e6, iv[niv / 2] / 1e6,
               iv[niv * 9 / 10] / 1e6, iv[niv * 99 / 100] / 1e6, iv[niv - 1] / 1e6);
    }
    free(iv);
    swag_kms_close(&t);
    return 0;
}
