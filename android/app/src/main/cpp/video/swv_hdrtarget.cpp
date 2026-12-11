// HDR brightness target (see swag_video.h, swv_hdr_display_target). Odin 2 Portal panel model from display-
// power measurements (docs/results/hdr.md "HDR brightness"; raw data docs/results/android-video/hdr_brightness/).
#include <math.h>

#include "swag_video.h"

namespace {
// SDR white light vs the backlight register: light ~ (DBV/255)^kGamma (DBV = slider * 255 on Android 13 here).
constexpr float kGamma = 2.4f;
// Full-field PQ level (nits in the signal) -> light relative to SDR white, both at window brightness 1.0.
// Measured 2026-12-11 (power proxy, full-field, means of 3 shuffled repeats; 50 nits and 4000 nits from one sweep):
// PQ 100 -> 0.17, 150 -> 0.19, 203 -> 0.29, 250 -> 0.34, 300 -> 0.42, 420 -> 0.58, 1000 -> 0.85, 4000 -> 1.03.
// The 50-150 nit region is flat within the noise (+-0.05); values are monotone-smoothed there.
struct Pt { float pq_nits, rel; };
constexpr Pt kOdinPq[] = {
    {0.f, 0.f},     {50.f, 0.11f},  {100.f, 0.16f}, {150.f, 0.20f},  {203.f, 0.29f},
    {250.f, 0.34f}, {300.f, 0.42f}, {420.f, 0.58f}, {1000.f, 0.85f}, {4000.f, 1.0f},
};
constexpr int kN = sizeof(kOdinPq) / sizeof(kOdinPq[0]);

float pq_for_rel(float rel) {
    if (rel <= 0) return 0;
    for (int i = 1; i < kN; i++) {
        if (rel <= kOdinPq[i].rel) {
            const Pt &a = kOdinPq[i - 1], &b = kOdinPq[i];
            float t = (rel - a.rel) / (b.rel - a.rel);
            if (a.pq_nits <= 0) return b.pq_nits * t;
            return expf(logf(a.pq_nits) + t * (logf(b.pq_nits) - logf(a.pq_nits)));  // log-nits interpolation
        }
    }
    return kOdinPq[kN - 1].pq_nits;
}
}  // namespace

extern "C" int swv_hdr_display_target_for(float slider, swv_hdr_display_target *o) {
    if (!o) return -1;
    if (slider < 0) slider = 0;
    if (slider > 1) slider = 1;
    float dbv = roundf(slider * 255.f);
    if (dbv < 1) dbv = 1;
    float rel = powf(dbv / 255.f, kGamma);
    o->slider = slider;
    o->hdr_window_brightness = 1.0f;
    o->sdr_white_rel = rel;
    o->sdr_white_pq_nits = pq_for_rel(rel);
    o->peak_pq_nits = kOdinPq[kN - 1].pq_nits;
    o->overlay_scale_linear = rel;
    o->overlay_scale_srgb = powf(rel, 1.f / 2.2f);
    o->model = 1;
    return 0;
}
