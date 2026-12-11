/*
 * swag_video.h - swagstream Android video core (decode + present + telemetry).
 *
 * Owned by the android-video agent. C API for the app's JNI glue (android-app).
 * Requires API 33 (Android 13): ASurfaceControl, APerformanceHint, AChoreographer vsync callbacks.
 *
 * Threading: swv_submit() may be called from one receive thread. Everything else from any thread,
 * but not concurrently with swv_destroy(). All timestamps are CLOCK_MONOTONIC nanoseconds on the
 * client unless the name says "host".
 */
#ifndef SWAG_VIDEO_H
#define SWAG_VIDEO_H

#include <stddef.h>
#include <stdint.h>
#include <jni.h>
#include <android/native_window.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct swv_session swv_session;

enum swv_codec { SWV_CODEC_HEVC = 0, SWV_CODEC_AV1 = 1, SWV_CODEC_AVC = 2 };

enum swv_present_mode {
    /* MediaCodec -> AImageReader -> ASurfaceControl transaction per frame (decoder fence passed as the
     * acquire fence, present fences read back for telemetry). Default. */
    SWV_PRESENT_SURFACECONTROL = 0,
    /* MediaCodec renders straight into the window (SurfaceView); releaseOutputBuffer(render) on output.
     * Fallback; present times only from dumpsys SurfaceFlinger --latency. */
    SWV_PRESENT_DIRECT = 1,
    /* M3 EXPERIMENT: GPU draws each decoded frame, rotated, into a single-buffered auto-refresh EGL surface on
     * the window (portrait window, must be the only app layer). FrameRec.present = GPU-done time (the pixels
     * are in the scanned-out buffer), not a display present fence. SDR only. */
    SWV_PRESENT_FRONTBUFFER = 2,
};

/* swv_config.flags */
#define SWV_F_NO_VENDOR_KEYS   (1u << 0) /* do not send any vendor.qti-* key, even if declared */
#define SWV_F_NO_FENCE_KEYS    (1u << 1) /* send LL vendor keys but not the output-fence keys */
#define SWV_F_NO_ADPF          (1u << 2) /* no APerformanceHint session */
#define SWV_F_ONE_IN_FLIGHT    (1u << 3) /* SC mode: hold newer frames while a transaction is uncommitted */
#define SWV_F_NO_LL_DECODER    (1u << 4) /* use the default decoder instead of *.low_latency */
#define SWV_F_SW_FALLBACK_OK   (1u << 5) /* allow a software decoder if no hardware one configures */
#define SWV_F_PRIO_REALTIME    (1u << 6) /* also send KEY_PRIORITY=0 (real-time) - experiment */
#define SWV_F_NO_OPRATE        (1u << 7) /* do not send KEY_OPERATING_RATE - experiment */
#define SWV_F_FB_DOUBLE        (1u << 8) /* FRONTBUFFER mode: keep the EGL surface double buffered (control run) */

/* HDR10 static metadata (SMPTE ST 2086 mastering display + CTA-861.3 content light level).
 * Chromaticities are CIE 1931 x,y; luminances in cd/m2. max_cll / max_fall 0 = unknown. */
typedef struct swv_hdr_meta {
    float primaries[3][2];   /* R, G, B */
    float white[2];
    float max_mastering_nits, min_mastering_nits;
    float max_cll, max_fall;
} swv_hdr_meta;

typedef struct swv_config {
    ANativeWindow *window;  /* SurfaceView surface (ANativeWindow_fromSurface). Session acquires a ref. */
    int codec;              /* enum swv_codec */
    int width, height;      /* coded stream size */
    int fps;                /* nominal stream rate, e.g. 120 */
    int bit_depth;          /* 8 or 10 */
    int hdr;                /* 0 = SDR BT.709 (8- or 10-bit), 1 = HDR10 (BT.2020 PQ, needs bit_depth 10) */
    int present_mode;       /* enum swv_present_mode */
    uint32_t flags;         /* SWV_F_* */
    int telemetry_frames;   /* ring size for per-frame records (0 = 65536) */
    int full_range;         /* 0 = limited (default, what NVENC sends), 1 = full */
    /* HDR10 metadata from the host (hdr=1). NULL = defaults: BT.2020 primaries, D65, mastering 0.005-420 nits
     * (the host tone-maps to the Odin panel, docs/design/HDR.md), CLL/FALL unknown. Copied. */
    const swv_hdr_meta *hdr_meta;
    /* Destination rectangle in window pixels (SURFACECONTROL mode). dst_w == 0 = the whole window. Used for the
     * M3 stripe experiment: N sessions on one window, each showing a vertical stripe. */
    int dst_x, dst_y, dst_w, dst_h;
} swv_config;

/* Switching HDR <-> SDR mid-session: swv_destroy() + swv_create() with the new config on the same window
 * (verified by the test app, see docs/results/hdr.md). Metadata changes without a mode change: */
int swv_set_hdr_metadata(swv_session *s, const swv_hdr_meta *m);

/* swv_submit flags */
#define SWV_IN_KEYFRAME   (1u << 0) /* data starts an IDR / key frame (with parameter sets) */
#define SWV_IN_PARTIAL    (1u << 1) /* more data of this frame follows (slice): copied into the decoder's input
                                       buffer now, queued with the last part (PARTIAL_FRAME is broken on c2.qti) */
#define SWV_IN_CODEC_CFG  (1u << 2) /* data is codec config only (VPS/SPS/PPS or AV1 seq header) */

/* Per-frame receive metadata (from the depacketiser in common/). Zero = unknown. */
typedef struct swv_frame_meta {
    uint32_t frame_id;        /* host frame id, increasing */
    int64_t host_capture_ns;  /* host clock: capture time of this frame */
    int64_t rx_first_ns;      /* client mono: first packet of the frame received */
    int64_t rx_last_ns;       /* client mono: last packet received / frame complete */
} swv_frame_meta;

/* Call once per process before swv_create (JavaVM used to query declared vendor parameters). May be NULL. */
void swv_global_init(JavaVM *vm);

swv_session *swv_create(const swv_config *cfg);
void swv_destroy(swv_session *s);

/* Feed one access unit (or a part of one when SWV_IN_PARTIAL is set; the final part has no PARTIAL flag).
 * Copies the data. Returns 0 on success, <0 on error (-1 decoder dead, -2 no input buffer within 20 ms). */
int swv_submit(swv_session *s, const swv_frame_meta *meta, const uint8_t *data, size_t len, uint32_t flags);

/* Clock mapping client CLOCK_MONOTONIC ns -> host clock ns (from common/'s clock sync). NULL = identity. */
typedef int64_t (*swv_to_host_fn)(void *ctx, int64_t client_mono_ns);
void swv_set_clock(swv_session *s, swv_to_host_fn fn, void *ctx);

/* Marker detection for the input->photon harness (03 §7.2): sample a cell grid in each decoded frame.
 * Not implemented yet: returns -1. */
typedef void (*swv_marker_fn)(void *ctx, uint32_t frame_id, uint32_t marker_bits, int64_t t_decoded_ns,
                              int64_t t_present_ns);
int swv_set_marker(swv_session *s, int x, int y, int cell_px, int cells, swv_marker_fn fn, void *ctx);

/* Code-value probe for HDR/SDR pixel-accuracy tests (docs/design/HDR.md tests 3-4): every `every_n`-th decoded
 * frame, the decoder output is read back on the GPU (raw Y'CbCr via GL_EXT_YUV_target, no colour conversion)
 * at up to 32 points; each value is the mean of an 8x8 block centred on the point (luma-plane coordinates).
 * Codes are in the stream bit depth (0..1023 for 10-bit). Calls fn(ctx, frame_id, n, codes[3*n] = Y,Cb,Cr...)
 * on the reader thread. Shares the reader thread with the marker; SC mode only. fn = NULL disables. */
typedef struct swv_probe_point { int x, y; } swv_probe_point;
typedef void (*swv_probe_fn)(void *ctx, uint32_t frame_id, int n, const float *codes);
int swv_set_probe(swv_session *s, const swv_probe_point *pts, int n, int every_n, swv_probe_fn fn, void *ctx);

typedef struct swv_stats {
    uint64_t frames_in, frames_decoded, frames_presented, frames_dropped; /* since create */
    double fps_presented;                 /* over the last second */
    /* percentiles over the recent window (ms). -1 when unknown. */
    double decode_p50, decode_p95, decode_p99;           /* input queued (last part) -> decoded */
    double present_p50, present_p95, present_p99;        /* decoded -> present fence */
    double total_p50, total_p95, total_p99;              /* rx_last (or queued) -> present fence */
    double latch_slack_p50;                              /* txn applied -> latched */
    int window_frames;
    char decoder_name[64];
    char keys_applied[256];
} swv_stats;

int swv_get_stats(swv_session *s, swv_stats *out);

/* Phase information for the host's phase alignment (PROTOCOL VSYNC_REPORT), SC mode only.
 * margin = SurfaceFlinger latch time - decode-complete time (decoder output fence signal) of a frame.
 * Measured on the Odin (Android 13): SF never latched a frame whose fence had not signalled (max observed
 * decoded-latch = -0.11 ms over 4000+ frames at 48-116 Mbit/s), so the deadline is "decoded before the latch"
 * and margin >= 0 for every shown frame. A frame that misses shows up with a margin of ~one period on the
 * next latch, never negative: controllers must treat margin near one period as "late". Aim ~+1 ms. */
typedef struct swv_vsync {
    int64_t last_latch_ns;   /* client mono: SF latch time of the newest latched frame */
    int64_t last_present_ns; /* client mono: present fence time of the newest shown frame */
    int64_t period_ns;       /* measured latch-to-latch period (median) */
    int32_t margin_us;       /* median (latch - decoded) over the last 16 latched frames */
    int32_t samples;         /* frames that contributed (0 = no data yet) */
    int32_t margin_low_us;   /* 10th percentile of the margin over the last 32 latched frames: covers decode
                                jitter; a controller aiming margin_low at ~+0.5 ms keeps >= 90 % of frames safe */
} swv_vsync;
int swv_get_vsync(swv_session *s, swv_vsync *out);
/* One dim overlay line, e.g. "120.0 fps  dec 1.4  pres 12.1  tot 14.2 ms  drop 0" */
int swv_stats_line(swv_session *s, char *buf, size_t n);
/* Write all records in the ring to CSV (header + one line per frame). Returns lines written or <0. */
int swv_dump_csv(swv_session *s, const char *path);


/* ---- HDR brightness (owner eye test 2026-12-11: HDR far darker than SDR) ------------------------------------
 * Measured on the Odin 2 Portal (docs/results/hdr.md, "HDR brightness"): Android 13 here never raises the
 * backlight for HDR, and the display engine renders PQ relative to the current backlight, so at a normal
 * slider position even PQ 1000 is dimmer than SDR white. Fix, in three parts:
 *  1. while an HDR stream is on screen the app sets its window brightness (LayoutParams.screenBrightness)
 *     to hdr_window_brightness (1.0) and restores BRIGHTNESS_OVERRIDE_NONE for SDR / on exit;
 *  2. the host maps SDR / graphics white (203-nit reference) to sdr_white_pq_nits and rolls highlights off
 *     up to peak_pq_nits (client sends both in CLIENT_CAPS, re-sent when the slider moves);
 *  3. the app draws its own SDR overlays (menu, stats) scaled by overlay_scale_* while boosted, so they do not
 *     get brighter than at the user's slider.
 * slider = the user's brightness 0..1 (Settings.System.SCREEN_BRIGHTNESS 0..255 -> (v-1)/254 on Android 13). */
typedef struct swv_hdr_display_target {
    float slider;                /* input echo */
    float hdr_window_brightness; /* window brightness to use while HDR is shown (1.0) */
    float sdr_white_rel;         /* user's SDR white light relative to the panel at hdr_window_brightness */
    float sdr_white_pq_nits;     /* PQ signal level (nits) the boosted panel shows as bright as the user's SDR white */
    float peak_pq_nits;          /* highest PQ level that still gets brighter on this panel (highlight target) */
    float overlay_scale_linear;  /* multiply our SDR overlays' LINEAR-light colour by this while boosted */
    float overlay_scale_srgb;    /* the same as a factor on sRGB-encoded colour / alpha over black (^1/2.2) */
    int model;                   /* 1 = Odin 2 Portal measurements, 0 = generic fallback */
} swv_hdr_display_target;
/* Fills out for the given slider position. Pure function (no device access); cheap, call on every change. */
int swv_hdr_display_target_for(float slider, swv_hdr_display_target *out);

#ifdef __cplusplus
}
#endif
#endif
