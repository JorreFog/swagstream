// swagstream video session: AMediaCodec (async) -> AImageReader -> ASurfaceControl, or direct-to-window.
#include <android/hardware_buffer.h>
#include <android/data_space.h>
#include <android/hdr_metadata.h>
#include <android/performance_hint.h>
#include <math.h>
#include <android/surface_control.h>
#include <media/NdkImage.h>
#include <media/NdkImageReader.h>
#include <media/NdkMediaCodec.h>
#include <media/NdkMediaFormat.h>
#include <string.h>
#include <sys/resource.h>
#include <unistd.h>

#include <algorithm>
#include <condition_variable>
#include <deque>
#include <map>
#include <memory>
#include <mutex>
#include <thread>

#include "swag_video.h"
#include "swv_internal.h"
#include "swv_marker.h"
#include "swv_frontbuffer.h"

using namespace swv;

namespace {

const char *mime_of(int codec) {
    switch (codec) {
        case SWV_CODEC_AV1: return "video/av01";
        case SWV_CODEC_AVC: return "video/avc";
        default: return "video/hevc";
    }
}
const char *ll_name_of(int codec) {
    switch (codec) {
        case SWV_CODEC_AV1: return "c2.qti.av1.decoder.low_latency";
        case SWV_CODEC_AVC: return "c2.qti.avc.decoder.low_latency";
        default: return "c2.qti.hevc.decoder.low_latency";
    }
}

// Dataspace of the decoded buffers. Note: the NDK's ADATASPACE_BT2020_PQ is FULL range (0x09c60000); streams
// are limited range unless STREAM_CONFIG.full_range, so build the value from its parts.
int32_t stream_dataspace(const swv_config &c) {
    const int32_t range = c.full_range ? ADATASPACE_RANGE_FULL : ADATASPACE_RANGE_LIMITED;
    if (c.hdr) return ADATASPACE_STANDARD_BT2020 | ADATASPACE_TRANSFER_ST2084 | range;
    return ADATASPACE_STANDARD_BT709 | ADATASPACE_TRANSFER_SMPTE_170M | range;
}

void raise_thread_priority(const char *what) {
    // -10 is what Android's THREAD_PRIORITY_URGENT_DISPLAY (-8) / audio (-16..-19) range allows for apps.
    int r = setpriority(PRIO_PROCESS, 0, -10);
    SWV_LOGI("thread %s tid=%d nice -10: %s", what, gettid(), r == 0 ? "ok" : strerror(errno));
}

struct TxnCtx;

}  // namespace

struct swv_session {
    swv_config cfg{};
    ANativeWindow *window = nullptr;
    AMediaCodec *codec = nullptr;
    AImageReader *reader = nullptr;
    ANativeWindow *reader_window = nullptr;  // owned by reader
    ASurfaceControl *sc = nullptr;
    swv::FrontBuffer *fb = nullptr;  // SWV_PRESENT_FRONTBUFFER
    int win_w = 0, win_h = 0;

    std::string decoder_name;
    std::string keys_applied;
    bool fence_keys_sent = false;

    // input buffer indices handed to us by the codec
    std::mutex in_mu;
    std::condition_variable in_cv;
    std::deque<int32_t> free_inputs;
    std::atomic<bool> dead{false};
    int32_t pend_idx = -1;   // input buffer being filled with the parts of frame pend_id (submit thread only)
    uint32_t pend_id = 0;
    size_t pend_len = 0;

    // telemetry ring
    std::vector<FrameRec> recs;
    std::atomic<uint64_t> frames_in{0}, frames_decoded{0}, frames_presented{0}, frames_dropped{0};
    std::atomic<uint32_t> last_id{0};

    // output release thread
    struct OutJob { int32_t index; uint32_t id; uint32_t flags; };
    std::mutex o_mu;
    std::condition_variable o_cv;
    std::deque<OutJob> o_jobs;
    std::thread o_thread;
    void out_loop();

    // present chain (SC mode)
    std::mutex sc_mu;
    AImage *last_submitted = nullptr;      // image of the newest submitted transaction
    AImage *stash = nullptr;               // ONE_IN_FLIGHT: newest image waiting for the commit
    int stash_fence = -1;
    uint32_t stash_id = 0;
    int uncommitted = 0;
    std::atomic<int> outstanding_cb{0};
    std::atomic<bool> geometry_set{false};

    // fence thread
    struct FenceJob { uint32_t id; int fd; int kind; };  // kind 0 = decoded, 1 = present
    std::mutex f_mu;
    std::condition_variable f_cv;
    std::deque<FenceJob> f_jobs;
    std::thread f_thread;
    std::atomic<bool> stop{false};

    // ADPF
    APerformanceHintSession *hint = nullptr;
    std::atomic<int32_t> tid_codec{0}, tid_image{0}, tid_submit{0};
    std::mutex hint_mu;

    // clock + marker
    swv_to_host_fn to_host = nullptr;
    void *to_host_ctx = nullptr;
    std::atomic<MarkerReader *> marker{nullptr};
    swv_marker_fn marker_fn = nullptr;
    void *marker_ctx = nullptr;
    struct Hold { int refs; bool release_requested; int fence; };
    std::atomic<MarkerReader *> probe{nullptr};
    swv_probe_fn probe_fn = nullptr;
    void *probe_ctx = nullptr;
    int probe_every = 1;
    std::atomic<uint32_t> probe_count{0};
    // HDR metadata (hdr=1)
    std::mutex hdr_mu;
    swv_hdr_meta hdr_meta{};
    std::atomic<bool> hdr_dirty{true};
    std::mutex img_mu;
    std::map<AImage *, Hold> marker_hold;  // images the marker reader still reads; release deferred

    // Release an image back to the decoder once SurfaceFlinger's release fence allows it (and the marker
    // reader, if any, is done with it).
    // Image-reader starvation recovery (freeze after a network gap, android-app 2026-12-11): when a burst leaves
    // maxImages images in flight, acquireNextImage fails with MAX_IMAGES_ACQUIRED and the reader's listener never
    // fires again for buffers that are already queued -> permanent freeze. The next image release re-runs the drain.
    std::mutex drain_mu;
    std::atomic<bool> starved{false}, drain_req{false};
    std::atomic<uint64_t> starved_events{0}, burst_dropped{0};
    void request_drain() {
        if (!starved.exchange(false)) return;
        { std::lock_guard<std::mutex> l(o_mu); drain_req = true; }
        o_cv.notify_one();
    }
    std::atomic<int64_t> dbg_acq{0}, dbg_del{0};  // images acquired / given back (starvation log)
    void dbg_delete(AImage *img, int fence) {
        dbg_del++;
        AImage_deleteAsync(img, fence);
        request_drain();
    }
    void release_image(AImage *img, int fence) {
        {
            std::lock_guard<std::mutex> l(img_mu);
            auto it = marker_hold.find(img);
            if (it != marker_hold.end()) {
                it->second.release_requested = true;
                it->second.fence = fence;
                return;
            }
        }
        dbg_delete(img, fence);
    }
    void marker_done(uint32_t id, AImage *img, int bits) {
        {
            std::lock_guard<std::mutex> l(img_mu);
            auto it = marker_hold.find(img);
            if (it != marker_hold.end() && --it->second.refs <= 0) {
                if (it->second.release_requested) dbg_delete(img, it->second.fence);
                marker_hold.erase(it);
            }
        }
        if (bits == -2) return;  // probe job: no marker bookkeeping
        if (FrameRec *r = rec_if(id)) {
            r->marker_bits = bits;
            try_report_marker(id);
        }
    }
    void try_report_marker(uint32_t id) {
        FrameRec *r = rec_if(id);
        if (!r || !marker_fn) return;
        int bits = r->marker_bits.load();
        int64_t p = r->present.load();
        if (bits < 0 || p <= 0) return;
        if (r->marker_reported.exchange(true)) return;
        marker_fn(marker_ctx, id, (uint32_t)bits, r->decoded.load(), p);
    }

    FrameRec &rec(uint32_t id) { return recs[id % recs.size()]; }
    FrameRec *rec_if(uint32_t id) {
        FrameRec &r = rec(id);
        return r.id.load(std::memory_order_acquire) == id ? &r : nullptr;
    }

    void fence_push(uint32_t id, int fd, int kind) {
        if (fd < 0) return;
        std::lock_guard<std::mutex> l(f_mu);
        f_jobs.push_back({id, fd, kind});
        f_cv.notify_one();
    }
    void fence_loop();
    void maybe_create_hint();
    void present_image(uint32_t id, AImage *img, int fence);
};

namespace {

struct TxnCtx {
    swv_session *s;
    uint32_t id;
    AImage *prev;  // image this transaction's buffer replaces (released with the previous-release fence)
};

void on_commit(void *ctx, ASurfaceTransactionStats *stats) {
    auto *c = (TxnCtx *)ctx;
    swv_session *s = c->s;
    if (FrameRec *r = s->rec_if(c->id)) r->commit = now_ns();
    std::unique_lock<std::mutex> l(s->sc_mu);
    s->uncommitted--;
    if (s->stash && s->uncommitted == 0) {
        AImage *img = s->stash;
        int fence = s->stash_fence;
        uint32_t id = s->stash_id;
        s->stash = nullptr;
        s->stash_fence = -1;
        l.unlock();
        s->present_image(id, img, fence);
    }
    (void)stats;
}

void on_complete(void *ctx, ASurfaceTransactionStats *stats) {
    auto *c = (TxnCtx *)ctx;
    swv_session *s = c->s;
    int64_t t = now_ns();
    FrameRec *r = s->rec_if(c->id);
    int64_t latch = ASurfaceTransactionStats_getLatchTime(stats);
    int present_fd = ASurfaceTransactionStats_getPresentFenceFd(stats);
    int release_fd = -1;
    ASurfaceControl **scs = nullptr;
    size_t n = 0;
    ASurfaceTransactionStats_getASurfaceControls(stats, &scs, &n);
    for (size_t i = 0; i < n; i++) {
        if (scs[i] == s->sc) release_fd = ASurfaceTransactionStats_getPreviousReleaseFenceFd(stats, scs[i]);
    }
    if (scs) ASurfaceTransactionStats_releaseASurfaceControls(scs);
    if (r) {
        r->complete = t;
        r->latch = latch;
    }
    if (c->prev) s->release_image(c->prev, release_fd);
    else if (release_fd >= 0) close(release_fd);
    if (present_fd >= 0) {
        if (r) s->fence_push(c->id, present_fd, 1);
        else close(present_fd);
    }
    delete c;
    s->outstanding_cb--;
}

void on_image(void *ctx, AImageReader *reader) {
    swv_session *s = (swv_session *)ctx;
    if (s->tid_image.load() == 0) {
        s->tid_image = gettid();
        raise_thread_priority("image");
    }
    // Drain everything available; the newest wins, older ones are dropped here (latest-frame-wins): after a
    // network gap the burst would otherwise put one transaction per frame into SurfaceFlinger, SF drops all but one
    // per vsync anyway, and every in-flight transaction pins an image until the next one completes.
    std::lock_guard<std::mutex> drain_lock(s->drain_mu);
    struct Got { AImage *img; int fence; };
    Got pending{nullptr, -1};
    bool retried = false;
    for (;;) {
        AImage *img = nullptr;
        int fence = -1;
        media_status_t st = AImageReader_acquireNextImageAsync(reader, &img, &fence);
        if (st == AMEDIA_IMGREADER_MAX_IMAGES_ACQUIRED) {
            // Arm the wake-up first, then try once more: a release between the failed acquire and the flag
            // would otherwise be lost.
            s->starved = true;
            if (!retried) { retried = true; continue; }
            s->starved_events++;
            static std::atomic<int> acq_logs{0};
            if (acq_logs++ < 5)
                SWV_LOGW("image reader starved (max images in flight): resuming on the next release (acq %lld del %lld)",
                         (long long)s->dbg_acq.load(), (long long)s->dbg_del.load());
            break;
        }
        if (st != AMEDIA_OK || !img) break;
        s->dbg_acq++;
        if (pending.img) {  // an older image of this drain: drop it now (it was decoded; never presented)
            int64_t ts0 = 0;
            AImage_getTimestamp(pending.img, &ts0);
            if (FrameRec *r = s->rec_if((uint32_t)(ts0 / 1000))) { r->image = now_ns(); r->flags |= FR_DROPPED_BY_US; }
            s->frames_decoded++;
            s->frames_dropped++;
            s->burst_dropped++;
            s->release_image(pending.img, pending.fence);
        }
        pending = {img, fence};
    }
    if (pending.img) {
        AImage *img = pending.img;
        int fence = pending.fence;
        int64_t t = now_ns();
        int64_t ts = 0;
        AImage_getTimestamp(img, &ts);
        uint32_t id = (uint32_t)(ts / 1000);
        if (FrameRec *r = s->rec_if(id)) {
            if (r->image.load() > 0) {
                static std::atomic<int> dup_logs{0};
                if (dup_logs++ < 10)
                    SWV_LOGW("frame %u: another output image %.2f ms after the first (q_first->now %.2f ms)", id,
                             (t - r->image.load()) / 1e6, (t - r->q_first.load()) / 1e6);
            }
            r->image = t;
            if (fence >= 0) {
                r->flags |= FR_HAD_FENCE;
                s->fence_push(id, dup(fence), 0);
            } else {
                r->decoded = t;
            }
        }
        s->frames_decoded++;
        MarkerReader *mk = s->marker.load();
        MarkerReader *pr = s->probe.load();
        if (pr && (s->probe_count++ % (uint32_t)s->probe_every) != 0) pr = nullptr;
        if (mk || pr) {
            AHardwareBuffer *ahb = nullptr;
            if (AImage_getHardwareBuffer(img, &ahb) == AMEDIA_OK && ahb) {
                {
                    std::lock_guard<std::mutex> l(s->img_mu);
                    s->marker_hold[img] = {(mk ? 1 : 0) + (pr ? 1 : 0), false, -1};
                }
                if (mk) mk->push(id, img, ahb, fence >= 0 ? dup(fence) : -1);
                if (pr) pr->push(id, img, ahb, fence >= 0 ? dup(fence) : -1);
            }
        }
        s->present_image(id, img, fence);
    }
    s->maybe_create_hint();
}

void on_input(AMediaCodec *, void *ud, int32_t index) {
    swv_session *s = (swv_session *)ud;
    static thread_local bool raised = false;
    if (!raised) { raised = true; raise_thread_priority("codec-cb"); }
    std::lock_guard<std::mutex> l(s->in_mu);
    s->free_inputs.push_back(index);
    s->in_cv.notify_one();
}

// NDK async callbacks run on the same looper as MediaCodec's own handler, so calling
// AMediaCodec_releaseOutputBuffer() from inside a callback deadlocks (measured on the Odin: the call never
// returns and every later queueInputBuffer blocks). Output buffers are therefore released on our own thread.
void on_output(AMediaCodec *, void *ud, int32_t index, AMediaCodecBufferInfo *info) {
    swv_session *s = (swv_session *)ud;
    int64_t t = now_ns();
    uint32_t id = (uint32_t)info->presentationTimeUs;
    if (FrameRec *r = s->rec_if(id)) r->codec_out = t;
    std::lock_guard<std::mutex> l(s->o_mu);
    s->o_jobs.push_back({index, id, info->flags});
    s->o_cv.notify_one();
}

void on_format(AMediaCodec *, void *, AMediaFormat *fmt) {
    SWV_LOGI("output format: %s", AMediaFormat_toString(fmt));
}

void on_error(AMediaCodec *, void *ud, media_status_t err, int32_t code, const char *detail) {
    swv_session *s = (swv_session *)ud;
    SWV_LOGE("codec error %d code %d: %s", err, code, detail ? detail : "");
    if (err != AMEDIA_OK) s->dead = true;
    s->in_cv.notify_all();
}

}  // namespace

void swv_session::present_image(uint32_t id, AImage *img, int fence) {
    if (fb) {
        if (FrameRec *r = rec_if(id)) r->txn = now_ns();
        fb->push(id, img, fence);
        return;
    }
    std::unique_lock<std::mutex> l(sc_mu);
    if ((cfg.flags & SWV_F_ONE_IN_FLIGHT) && uncommitted > 0) {
        if (stash) {
            if (FrameRec *r = rec_if(stash_id)) r->flags |= FR_DROPPED_BY_US;
            release_image(stash, stash_fence);
            frames_dropped++;
        }
        stash = img;
        stash_fence = fence;
        stash_id = id;
        return;
    }
    AHardwareBuffer *ahb = nullptr;
    AImage_getHardwareBuffer(img, &ahb);
    ASurfaceTransaction *txn = ASurfaceTransaction_create();
    if (!geometry_set.load()) {
        AImageCropRect crop{0, 0, cfg.width, cfg.height};
        AImage_getCropRect(img, &crop);
        ARect src{crop.left, crop.top, crop.right, crop.bottom};
        ARect dst{0, 0, win_w, win_h};
        if (cfg.dst_w > 0) dst = {cfg.dst_x, cfg.dst_y, cfg.dst_x + cfg.dst_w, cfg.dst_y + cfg.dst_h};
        ASurfaceTransaction_setGeometry(txn, sc, src, dst, 0);
        ASurfaceTransaction_setVisibility(txn, sc, ASURFACE_TRANSACTION_VISIBILITY_SHOW);
        ASurfaceTransaction_setZOrder(txn, sc, 1);
        ASurfaceTransaction_setBufferTransparency(txn, sc, ASURFACE_TRANSACTION_TRANSPARENCY_OPAQUE);
        ASurfaceTransaction_setBufferDataSpace(txn, sc, (ADataSpace)stream_dataspace(cfg));
        ASurfaceTransaction_setFrameRateWithChangeStrategy(txn, sc, (float)cfg.fps,
                                                           ANATIVEWINDOW_FRAME_RATE_COMPATIBILITY_FIXED_SOURCE,
                                                           ANATIVEWINDOW_CHANGE_FRAME_RATE_ALWAYS);
        geometry_set = true;
        SWV_LOGI("SC geometry src %d,%d-%d,%d dst %d,%d-%d,%d", crop.left, crop.top, crop.right, crop.bottom, dst.left,
                 dst.top, dst.right, dst.bottom);
    }
    if (cfg.hdr && hdr_dirty.exchange(false)) {
        swv_hdr_meta m;
        {
            std::lock_guard<std::mutex> hl(hdr_mu);
            m = hdr_meta;
        }
        AHdrMetadata_smpte2086 st{{m.primaries[0][0], m.primaries[0][1]}, {m.primaries[1][0], m.primaries[1][1]},
                                  {m.primaries[2][0], m.primaries[2][1]}, {m.white[0], m.white[1]},
                                  m.max_mastering_nits, m.min_mastering_nits};
        AHdrMetadata_cta861_3 cta{m.max_cll, m.max_fall};
        // Android 13's NDK builds a fresh HdrMetadata in each setHdrMetadata_* call, so the second call replaces
        // the first (measured: SF showed "hdr metadata types=2" with both set). Only one type can reach the
        // layer: keep SMPTE 2086 (mastering luminance is what HWC tone-mapping uses); CTA-861.3 goes first.
        ASurfaceTransaction_setHdrMetadata_cta861_3(txn, sc, &cta);
        ASurfaceTransaction_setHdrMetadata_smpte2086(txn, sc, &st);
        SWV_LOGI("HDR metadata set: mastering %.4f-%.0f nits, CLL %.0f FALL %.0f", m.min_mastering_nits,
                 m.max_mastering_nits, m.max_cll, m.max_fall);
    }
    ASurfaceTransaction_setBuffer(txn, sc, ahb, fence);  // takes ownership of fence
    auto *c = new TxnCtx{this, id, last_submitted};
    last_submitted = img;
    uncommitted++;
    outstanding_cb += 2;
    // OnCommit context must outlive both callbacks: use a separate tiny ctx for commit.
    auto *cc = new TxnCtx{this, id, nullptr};
    ASurfaceTransaction_setOnCommit(txn, cc, [](void *ctx, ASurfaceTransactionStats *st) {
        on_commit(ctx, st);
        auto *x = (TxnCtx *)ctx;
        x->s->outstanding_cb--;
        delete x;
    });
    ASurfaceTransaction_setOnComplete(txn, c, on_complete);
    l.unlock();
    int64_t t = now_ns();
    ASurfaceTransaction_apply(txn);
    ASurfaceTransaction_delete(txn);
    if (FrameRec *r = rec_if(id)) {
        r->txn = t;
        if (hint && r->q_last.load() > 0) APerformanceHint_reportActualWorkDuration(hint, t - r->q_last.load());
    }
}

void swv_session::out_loop() {
    tid_codec = gettid();
    raise_thread_priority("output");
    for (;;) {
        OutJob j;
        {
            std::unique_lock<std::mutex> l(o_mu);
            o_cv.wait(l, [&] { return stop.load() || !o_jobs.empty() || drain_req.load(); });
            if (drain_req.exchange(false) && reader && !stop.load()) {
                l.unlock();
                on_image(this, reader);   // re-run the reader drain after a starvation (see request_drain)
                continue;
            }
            if (o_jobs.empty()) { if (stop.load()) return; continue; }
            j = o_jobs.front();
            o_jobs.pop_front();
        }
        if (!codec) continue;
        if (j.flags & AMEDIACODEC_BUFFER_FLAG_CODEC_CONFIG) {
            AMediaCodec_releaseOutputBuffer(codec, j.index, false);
            continue;
        }
        AMediaCodec_releaseOutputBuffer(codec, j.index, true);
        if (cfg.present_mode == SWV_PRESENT_DIRECT) {
            int64_t t2 = now_ns();
            FrameRec *r = rec_if(j.id);
            if (r) { r->decoded = r->codec_out.load(); r->txn = t2; }
            frames_decoded++;
            frames_presented++;
            maybe_create_hint();
            if (hint && r && r->q_last.load() > 0) APerformanceHint_reportActualWorkDuration(hint, t2 - r->q_last.load());
        }
    }
}

void swv_session::fence_loop() {
    raise_thread_priority("fence");
    for (;;) {
        FenceJob j;
        {
            std::unique_lock<std::mutex> l(f_mu);
            f_cv.wait(l, [&] { return stop.load() || !f_jobs.empty(); });
            if (f_jobs.empty()) return;
            j = f_jobs.front();
            f_jobs.pop_front();
        }
        int64_t t = fence_wait(j.fd, 200);
        close(j.fd);
        FrameRec *r = rec_if(j.id);
        if (!r || t <= 0) continue;
        if (j.kind == 0) {
            r->decoded = t;
        } else {
            r->present = t;
            try_report_marker(j.id);
        }
    }
}

void swv_session::maybe_create_hint() {
    if (hint || (cfg.flags & SWV_F_NO_ADPF)) return;
    int32_t tids[3];
    int n = 0;
    if (tid_codec.load()) tids[n++] = tid_codec.load();
    if (tid_image.load()) tids[n++] = tid_image.load();
    if (tid_submit.load()) tids[n++] = tid_submit.load();
    int need = cfg.present_mode == SWV_PRESENT_SURFACECONTROL ? 3 : 2;
    if (n < need) return;
    std::lock_guard<std::mutex> l(hint_mu);
    if (hint) return;
    APerformanceHintManager *m = APerformanceHint_getManager();
    if (!m) { cfg.flags |= SWV_F_NO_ADPF; SWV_LOGW("ADPF: no manager"); return; }
    int64_t target = 1000000000LL / std::max(1, cfg.fps) / 2;  // half a frame period for submit->present-submit
    hint = APerformanceHint_createSession(m, tids, n, target);
    if (!hint) {
        cfg.flags |= SWV_F_NO_ADPF;
        SWV_LOGW("ADPF: createSession failed (fallback: none)");
    } else {
        SWV_LOGI("ADPF: session with %d threads, target %lld ns, preferred rate %lld ns", n, (long long)target,
                 (long long)APerformanceHint_getPreferredUpdateRateNanos(m));
    }
}

// MediaFormat KEY_HDR_STATIC_INFO: CTA-861.3 "Static Metadata Descriptor Type 1", 25 bytes little endian:
// u8 0, then u16 R.x R.y G.x G.y B.x B.y W.x W.y (units 0.00002), max lum (1 cd/m2), min lum (0.0001 cd/m2),
// MaxCLL, MaxFALL (1 cd/m2).
static void hdr_static_info(const swv_hdr_meta &m, uint8_t out[25]) {
    auto put = [&](int i, float v) {
        long x = lroundf(v);
        if (x < 0) x = 0;
        if (x > 65535) x = 65535;
        out[1 + 2 * i] = (uint8_t)(x & 0xff);
        out[2 + 2 * i] = (uint8_t)(x >> 8);
    };
    out[0] = 0;
    for (int c = 0; c < 3; c++) {
        put(2 * c, m.primaries[c][0] / 0.00002f);
        put(2 * c + 1, m.primaries[c][1] / 0.00002f);
    }
    put(6, m.white[0] / 0.00002f);
    put(7, m.white[1] / 0.00002f);
    put(8, m.max_mastering_nits);
    put(9, m.min_mastering_nits / 0.0001f);
    put(10, m.max_cll);
    put(11, m.max_fall);
}

static swv_hdr_meta default_hdr_meta() {
    swv_hdr_meta m{};
    m.primaries[0][0] = 0.708f; m.primaries[0][1] = 0.292f;  // BT.2020
    m.primaries[1][0] = 0.170f; m.primaries[1][1] = 0.797f;
    m.primaries[2][0] = 0.131f; m.primaries[2][1] = 0.046f;
    m.white[0] = 0.3127f; m.white[1] = 0.3290f;              // D65
    m.max_mastering_nits = 420.f;                            // host tone-maps to the Odin panel
    m.min_mastering_nits = 0.005f;
    return m;
}

static bool has_key(const std::vector<std::string> &v, const char *k) {
    return std::find(v.begin(), v.end(), std::string(k)) != v.end();
}

static bool configure_codec(swv_session *s, const std::vector<std::string> &declared, ANativeWindow *out_window,
                            bool vendor) {
    const swv_config &c = s->cfg;
    AMediaFormat *f = AMediaFormat_new();
    AMediaFormat_setString(f, AMEDIAFORMAT_KEY_MIME, mime_of(c.codec));
    AMediaFormat_setInt32(f, AMEDIAFORMAT_KEY_WIDTH, c.width);
    AMediaFormat_setInt32(f, AMEDIAFORMAT_KEY_HEIGHT, c.height);
    AMediaFormat_setInt32(f, AMEDIAFORMAT_KEY_FRAME_RATE, c.fps);
    AMediaFormat_setInt32(f, AMEDIAFORMAT_KEY_MAX_INPUT_SIZE, std::max(2 << 20, c.width * c.height));
    AMediaFormat_setInt32(f, AMEDIAFORMAT_KEY_LOW_LATENCY, 1);
    std::string applied = "low-latency=1";
    if (!(c.flags & SWV_F_NO_OPRATE)) {
        AMediaFormat_setInt32(f, AMEDIAFORMAT_KEY_OPERATING_RATE, 32767);
        applied += " operating-rate=32767";
    }
    if (c.flags & SWV_F_PRIO_REALTIME) {
        AMediaFormat_setInt32(f, AMEDIAFORMAT_KEY_PRIORITY, 0);
        applied += " priority=0";
    }
    AMediaFormat_setInt32(f, AMEDIAFORMAT_KEY_COLOR_STANDARD, c.hdr ? 6 : 1);   // BT2020 : BT709
    AMediaFormat_setInt32(f, AMEDIAFORMAT_KEY_COLOR_TRANSFER, c.hdr ? 6 : 3);   // ST2084 : SDR_VIDEO
    AMediaFormat_setInt32(f, AMEDIAFORMAT_KEY_COLOR_RANGE, c.full_range ? 1 : 2);  // full : limited
    if (c.hdr) {
        uint8_t info[25];
        hdr_static_info(s->hdr_meta, info);
        AMediaFormat_setBuffer(f, AMEDIAFORMAT_KEY_HDR_STATIC_INFO, info, sizeof info);  // never null
    }
    s->fence_keys_sent = false;
    if (vendor) {
        struct { const char *k; bool fence; } keys[] = {
            {"vendor.qti-ext-dec-low-latency.enable", false},
            {"vendor.qti-ext-dec-picture-order.enable", false},
            {"vendor.qti-ext-output-sw-fence-enable.value", true},
            {"vendor.qti-ext-output-fence.enable", true},
            {"vendor.qti-ext-output-fence.fence_type", true},
        };
        for (auto &k : keys) {
            if (k.fence && (c.flags & SWV_F_NO_FENCE_KEYS)) continue;
            if (!has_key(declared, k.k)) continue;
            AMediaFormat_setInt32(f, k.k, 1);
            applied += " ";
            applied += k.k;
            applied += "=1";
            if (k.fence) s->fence_keys_sent = true;
        }
    }
    media_status_t st = AMediaCodec_configure(s->codec, f, out_window, nullptr, 0);
    SWV_LOGI("configure %s [%s] -> %d", s->decoder_name.c_str(), applied.c_str(), st);
    AMediaFormat_delete(f);
    if (st == AMEDIA_OK) s->keys_applied = applied;
    return st == AMEDIA_OK;
}

extern "C" swv_session *swv_create(const swv_config *cfg) {
    if (!cfg || !cfg->window || cfg->width <= 0 || cfg->height <= 0) return nullptr;
    auto *s = new swv_session();
    s->cfg = *cfg;
    if (s->cfg.fps <= 0) s->cfg.fps = 120;
    s->hdr_meta = cfg->hdr_meta ? *cfg->hdr_meta : default_hdr_meta();
    s->cfg.hdr_meta = nullptr;
    s->recs = std::vector<FrameRec>(cfg->telemetry_frames > 0 ? cfg->telemetry_frames : 65536);
    s->window = cfg->window;
    ANativeWindow_acquire(s->window);
    s->win_w = ANativeWindow_getWidth(s->window);
    s->win_h = ANativeWindow_getHeight(s->window);

    ANativeWindow *out_window = s->window;
    if (s->cfg.present_mode == SWV_PRESENT_SURFACECONTROL || s->cfg.present_mode == SWV_PRESENT_FRONTBUFFER) {
        uint64_t usage = AHARDWAREBUFFER_USAGE_GPU_SAMPLED_IMAGE | AHARDWAREBUFFER_USAGE_COMPOSER_OVERLAY;
        media_status_t st = AImageReader_newWithUsage(cfg->width, cfg->height, AIMAGE_FORMAT_PRIVATE, usage, 8,
                                                      &s->reader);
        if (st != AMEDIA_OK) { SWV_LOGE("AImageReader_newWithUsage %d", st); swv_destroy(s); return nullptr; }
        AImageReader_getWindow(s->reader, &s->reader_window);
        AImageReader_ImageListener l{s, on_image};
        AImageReader_setImageListener(s->reader, &l);
        out_window = s->reader_window;
        if (s->cfg.present_mode == SWV_PRESENT_FRONTBUFFER) {
            ANativeWindow_setFrameRateWithChangeStrategy(s->window, (float)s->cfg.fps,
                                                         ANATIVEWINDOW_FRAME_RATE_COMPATIBILITY_FIXED_SOURCE,
                                                         ANATIVEWINDOW_CHANGE_FRAME_RATE_ALWAYS);
            s->fb = new swv::FrontBuffer(
                s->window, !(cfg->flags & SWV_F_FB_DOUBLE),
                [s](uint32_t id, int64_t t, int fd) {
                    if (FrameRec *r = s->rec_if(id)) { r->commit = t; r->latch = t; }
                    s->frames_presented++;
                    if (fd >= 0) s->fence_push(id, fd, 1);
                },
                [s](AImage *img, int fence) { s->release_image(img, fence); });
        } else {
            s->sc = ASurfaceControl_createFromWindow(s->window, "swagvideo");
            if (!s->sc) { SWV_LOGE("ASurfaceControl_createFromWindow failed"); swv_destroy(s); return nullptr; }
        }
    } else {
        ANativeWindow_setBuffersDataSpace(s->window, stream_dataspace(*cfg));
        ANativeWindow_setFrameRateWithChangeStrategy(s->window, (float)s->cfg.fps,
                                                     ANATIVEWINDOW_FRAME_RATE_COMPATIBILITY_FIXED_SOURCE,
                                                     ANATIVEWINDOW_CHANGE_FRAME_RATE_ALWAYS);
    }

    bool want_vendor = !(cfg->flags & SWV_F_NO_VENDOR_KEYS);
    std::vector<std::string> names;
    if (!(cfg->flags & SWV_F_NO_LL_DECODER)) names.push_back(ll_name_of(cfg->codec));
    bool ok = false;
    for (int attempt = 0; attempt < 3 && !ok; attempt++) {
        if (attempt < (int)names.size()) {
            s->decoder_name = names[attempt];
            s->codec = AMediaCodec_createCodecByName(names[attempt].c_str());
        } else {
            s->codec = AMediaCodec_createDecoderByType(mime_of(cfg->codec));
            char *nm = nullptr;
            if (s->codec && AMediaCodec_getName(s->codec, &nm) == AMEDIA_OK && nm) {
                s->decoder_name = nm;
                AMediaCodec_releaseName(s->codec, nm);
            }
        }
        if (!s->codec) continue;
        std::vector<std::string> declared = want_vendor ? query_vendor_params(s->decoder_name.c_str())
                                                        : std::vector<std::string>();
        {
            std::string all;
            for (auto &d : declared) { all += d; all += ' '; }
            SWV_LOGI("%s declares %zu vendor params: %s", s->decoder_name.c_str(), declared.size(), all.c_str());
        }
        AMediaCodecOnAsyncNotifyCallback cb{on_input, on_output, on_format, on_error};
        ok = configure_codec(s, declared, out_window, want_vendor);
        if (!ok && want_vendor) ok = (AMediaCodec_stop(s->codec), configure_codec(s, declared, out_window, false));
        if (ok) ok = AMediaCodec_setAsyncNotifyCallback(s->codec, cb, s) == AMEDIA_OK;
        if (ok) ok = AMediaCodec_start(s->codec) == AMEDIA_OK;
        if (!ok) { AMediaCodec_delete(s->codec); s->codec = nullptr; }
    }
    if (!ok) { SWV_LOGE("no decoder configured"); swv_destroy(s); return nullptr; }
    s->f_thread = std::thread([s] { s->fence_loop(); });
    s->o_thread = std::thread([s] { s->out_loop(); });
    SWV_LOGI("session up: %s %dx%d@%d %d-bit mode=%s window %dx%d", s->decoder_name.c_str(), cfg->width,
             cfg->height, s->cfg.fps, cfg->bit_depth,
             cfg->present_mode == SWV_PRESENT_DIRECT ? "direct" : "surfacecontrol", s->win_w, s->win_h);
    return s;
}

extern "C" int swv_submit(swv_session *s, const swv_frame_meta *meta, const uint8_t *data, size_t len,
                          uint32_t flags) {
    if (!s || !meta || s->dead.load()) return -1;
    if (s->tid_submit.load() == 0) s->tid_submit = gettid();
    int64_t t0 = now_ns();
    uint32_t id = meta->frame_id;
    FrameRec &r = s->rec(id);
    if (!(flags & SWV_IN_CODEC_CFG)) {
        if (r.id.load(std::memory_order_acquire) != id) {
            r.reset(id);
            r.host_capture = meta->host_capture_ns;
            r.rx_first = meta->rx_first_ns;
            s->frames_in++;
            s->last_id = id;
        }
        if (meta->rx_last_ns) r.rx_last = meta->rx_last_ns;
        if (flags & SWV_IN_KEYFRAME) r.flags |= FR_KEY;
    }
    // Parts of one access unit are copied into ONE input buffer as they arrive and queued with the last part.
    // Queueing them as separate BUFFER_FLAG_PARTIAL_FRAME buffers is broken on c2.qti (SM8550): the decoder
    // emits a picture per input buffer and the output is visibly corrupt (docs/results/android-video.md).
    if (s->pend_idx >= 0 && (s->pend_id != id || (flags & SWV_IN_CODEC_CFG))) {
        // previous frame never got its last part: drop it
        SWV_LOGW("frame %u incomplete (%zu bytes), dropped", s->pend_id, s->pend_len);
        AMediaCodec_queueInputBuffer(s->codec, s->pend_idx, 0, 0, (uint64_t)s->pend_id, 0);
        s->pend_idx = -1;
    }
    if (s->pend_idx < 0) {
        std::unique_lock<std::mutex> l(s->in_mu);
        if (!s->in_cv.wait_for(l, std::chrono::milliseconds(20),
                               [&] { return !s->free_inputs.empty() || s->dead.load(); }))
            return -2;
        if (s->dead.load()) return -1;
        s->pend_idx = s->free_inputs.front();
        s->free_inputs.pop_front();
        s->pend_id = id;
        s->pend_len = 0;
    }
    int32_t idx = s->pend_idx;
    size_t cap = 0;
    uint8_t *buf = AMediaCodec_getInputBuffer(s->codec, idx, &cap);
    if (!buf || cap < s->pend_len + len) {
        SWV_LOGE("input buffer %d too small (%zu < %zu)", idx, cap, s->pend_len + len);
        AMediaCodec_queueInputBuffer(s->codec, idx, 0, 0, (uint64_t)id, 0);
        s->pend_idx = -1;
        return -1;
    }
    memcpy(buf + s->pend_len, data, len);
    s->pend_len += len;
    if (!(flags & SWV_IN_CODEC_CFG)) {
        r.bytes += (uint32_t)len;
        r.parts++;
        if (r.q_first.load() == 0) r.q_first = now_ns();  // first part copied into the decoder's buffer
    }
    if (flags & SWV_IN_PARTIAL) return 0;
    uint32_t qf = (flags & SWV_IN_CODEC_CFG) ? AMEDIACODEC_BUFFER_FLAG_CODEC_CONFIG : 0;
    int64_t tq = now_ns();
    media_status_t st = AMediaCodec_queueInputBuffer(s->codec, idx, 0, s->pend_len, (uint64_t)id, qf);
    s->pend_idx = -1;
    if (st != AMEDIA_OK) { SWV_LOGE("queueInputBuffer %d", st); return -1; }
    if (!(flags & SWV_IN_CODEC_CFG)) {
        r.q_last = tq;
        if (r.rx_last.load() == 0) r.rx_last = t0;
    }
    return 0;
}

extern "C" void swv_set_clock(swv_session *s, swv_to_host_fn fn, void *ctx) {
    if (!s) return;
    s->to_host = fn;
    s->to_host_ctx = ctx;
}

extern "C" int swv_set_marker(swv_session *s, int x, int y, int cell_px, int cells, swv_marker_fn fn, void *ctx) {
    if (!s || s->cfg.present_mode != SWV_PRESENT_SURFACECONTROL) return -1;
    MarkerReader *old = s->marker.exchange(nullptr);
    delete old;
    if (!fn) return 0;
    s->marker_fn = fn;
    s->marker_ctx = ctx;
    s->marker = new MarkerReader(x, y, cell_px, cells,
                                 [s](uint32_t id, void *tok, int bits, int64_t) { s->marker_done(id, (AImage *)tok, bits); });
    return 0;
}

extern "C" int swv_set_hdr_metadata(swv_session *s, const swv_hdr_meta *m) {
    if (!s || !m) return -1;
    {
        std::lock_guard<std::mutex> l(s->hdr_mu);
        s->hdr_meta = *m;
    }
    s->hdr_dirty = true;
    if (s->codec && s->cfg.hdr) {
        uint8_t info[25];
        hdr_static_info(*m, info);
        AMediaFormat *f = AMediaFormat_new();
        AMediaFormat_setBuffer(f, AMEDIAFORMAT_KEY_HDR_STATIC_INFO, info, sizeof info);
        AMediaCodec_setParameters(s->codec, f);
        AMediaFormat_delete(f);
    }
    return 0;
}

extern "C" int swv_set_probe(swv_session *s, const swv_probe_point *pts, int n, int every_n, swv_probe_fn fn,
                             void *ctx) {
    if (!s || s->cfg.present_mode != SWV_PRESENT_SURFACECONTROL) return -1;
    delete s->probe.exchange(nullptr);
    if (!fn || !pts || n <= 0) return 0;
    s->probe_fn = fn;
    s->probe_ctx = ctx;
    s->probe_every = every_n < 1 ? 1 : every_n;
    std::vector<std::pair<int, int>> v;
    for (int i = 0; i < n && i < 32; i++) v.push_back({pts[i].x, pts[i].y});
    float code_max = s->cfg.bit_depth >= 10 ? 1023.f : 255.f;
    s->probe = new MarkerReader(
        v, code_max, [s](uint32_t id, void *tok, int, int64_t) { s->marker_done(id, (AImage *)tok, -2); },
        [s](uint32_t id, int n, const float *codes) { s->probe_fn(s->probe_ctx, id, n, codes); });
    return 0;
}

extern "C" void swv_destroy(swv_session *s) {
    if (!s) return;
    s->stop = true;
    s->o_cv.notify_all();
    if (s->o_thread.joinable()) s->o_thread.join();
    if (s->codec) {
        AMediaCodec_stop(s->codec);
        AMediaCodec_delete(s->codec);
        s->codec = nullptr;
    }
    if (s->fb) {
        delete s->fb;  // joins its GL thread, gives the pending image back
        s->fb = nullptr;
    }
    if (s->sc) {
        // hide the layer, wait for outstanding callbacks
        ASurfaceTransaction *t = ASurfaceTransaction_create();
        ASurfaceTransaction_reparent(t, s->sc, nullptr);
        ASurfaceTransaction_apply(t);
        ASurfaceTransaction_delete(t);
        for (int i = 0; i < 100 && s->outstanding_cb.load() > 0; i++) usleep(10000);
        if (s->outstanding_cb.load() > 0) SWV_LOGW("destroy: %d callbacks still outstanding", s->outstanding_cb.load());
    }
    delete s->marker.exchange(nullptr);
    delete s->probe.exchange(nullptr);
    {
        std::lock_guard<std::mutex> l(s->sc_mu);
        if (s->stash) { AImage_delete(s->stash); s->stash = nullptr; }
        if (s->stash_fence >= 0) close(s->stash_fence);
        if (s->last_submitted) { AImage_delete(s->last_submitted); s->last_submitted = nullptr; }
    }
    if (s->f_thread.joinable()) {
        s->f_cv.notify_all();
        s->f_thread.join();
    }
    for (auto &j : s->f_jobs) close(j.fd);
    if (s->sc) ASurfaceControl_release(s->sc);
    if (s->reader) AImageReader_delete(s->reader);
    if (s->hint) APerformanceHint_closeSession(s->hint);
    if (s->window) ANativeWindow_release(s->window);
    delete s;
}

// ---------------------------------------------------------------------------------------------------------
// Stats / CSV

namespace {

double pct(std::vector<double> &v, double p) {
    if (v.empty()) return -1;
    size_t k = (size_t)std::min<double>(v.size() - 1, p * (v.size() - 1) + 0.5);
    std::nth_element(v.begin(), v.begin() + k, v.end());
    return v[k];
}

// A frame counts as shown when its buffer was latched and the next frame's buffer was not latched in the
// same SurfaceFlinger commit (otherwise SF replaced it before it reached the screen).
bool shown(swv_session *s, uint32_t id, const FrameRec &r) {
    int64_t latch = r.latch.load();
    if (latch <= 0 || r.present.load() <= 0) return false;
    FrameRec *n = s->rec_if(id + 1);
    if (n && n->latch.load() == latch) return false;
    return true;
}

}  // namespace

extern "C" int swv_get_stats(swv_session *s, swv_stats *o) {
    if (!s || !o) return -1;
    memset(o, 0, sizeof(*o));
    std::vector<double> dec, pres, tot, slack;
    uint32_t last = s->last_id.load();
    uint64_t n_in = s->frames_in.load();
    int window = (int)std::min<uint64_t>(n_in, std::min<size_t>(1200, s->recs.size()));
    int64_t now = now_ns();
    int shown_1s = 0, shown_total = 0, sf_dropped = 0;
    for (int i = 0; i < window; i++) {
        uint32_t id = last - (uint32_t)i;
        FrameRec *r = s->rec_if(id);
        if (!r) continue;
        int64_t ql = r->q_last.load(), d = r->decoded.load(), p = r->present.load(), tx = r->txn.load();
        int64_t start = r->rx_last.load() > 0 ? r->rx_last.load() : ql;
        if (ql > 0 && d > 0) dec.push_back((d - ql) / 1e6);
        if (r->latch.load() > 0 && tx > 0) slack.push_back((r->latch.load() - tx) / 1e6);
        if (r->latch.load() < 0 && r->complete.load() > 0) sf_dropped++;  // SF replaced it before latch: never shown
        if (s->cfg.present_mode == SWV_PRESENT_SURFACECONTROL) {
            if (shown(s, id, *r)) {
                shown_total++;
                if (now - p < 1000000000LL) shown_1s++;
                if (d > 0) pres.push_back((p - d) / 1e6);
                if (start > 0) tot.push_back((p - start) / 1e6);
            }
        } else if (tx > 0 && now - tx < 1000000000LL) {
            shown_1s++;
        }
    }
    o->frames_in = n_in;
    o->frames_decoded = s->frames_decoded.load();
    o->frames_presented = s->cfg.present_mode == SWV_PRESENT_SURFACECONTROL ? (uint64_t)shown_total
                                                                            : s->frames_presented.load();
    // SC: frames latched but replaced in the same SF commit (never on screen) + frames we dropped ourselves
    o->frames_dropped = s->frames_dropped.load() + (uint64_t)sf_dropped;
    o->fps_presented = shown_1s;
    o->decode_p50 = pct(dec, .5); o->decode_p95 = pct(dec, .95); o->decode_p99 = pct(dec, .99);
    o->present_p50 = pct(pres, .5); o->present_p95 = pct(pres, .95); o->present_p99 = pct(pres, .99);
    o->total_p50 = pct(tot, .5); o->total_p95 = pct(tot, .95); o->total_p99 = pct(tot, .99);
    o->latch_slack_p50 = pct(slack, .5);
    o->window_frames = window;
    snprintf(o->decoder_name, sizeof(o->decoder_name), "%s", s->decoder_name.c_str());
    snprintf(o->keys_applied, sizeof(o->keys_applied), "%s", s->keys_applied.c_str());
    return 0;
}

extern "C" int swv_stats_line(swv_session *s, char *buf, size_t n) {
    swv_stats st;
    if (swv_get_stats(s, &st) < 0 || !buf || n == 0) return -1;
    return snprintf(buf, n, "%.0f fps  dec %.1f  pres %.1f  tot %.1f ms  drop %llu", st.fps_presented,
                    st.decode_p50, st.present_p50, st.total_p50, (unsigned long long)st.frames_dropped);
}

extern "C" int swv_dump_csv(swv_session *s, const char *path) {
    if (!s || !path) return -1;
    FILE *f = fopen(path, "w");
    if (!f) return -1;
    fprintf(f, "frame_id,bytes,parts,flags,host_capture_ns,rx_first_ns,rx_last_ns,q_first_ns,q_last_ns,codec_out_ns,"
               "image_ns,decoded_ns,txn_ns,commit_ns,latch_ns,complete_ns,present_ns,shown,present_host_ns\n");
    uint32_t last = s->last_id.load();
    uint64_t n_in = s->frames_in.load();
    uint32_t count = (uint32_t)std::min<uint64_t>(n_in, s->recs.size());
    int lines = 0;
    for (uint32_t i = 0; i < count; i++) {
        uint32_t id = last - (count - 1) + i;
        FrameRec *r = s->rec_if(id);
        if (!r) continue;
        int64_t p = r->present.load();
        int64_t ph = (p > 0 && s->to_host) ? s->to_host(s->to_host_ctx, p) : 0;
        fprintf(f, "%u,%u,%u,%d,%lld,%lld,%lld,%lld,%lld,%lld,%lld,%lld,%lld,%lld,%lld,%lld,%lld,%d,%lld\n", id,
                r->bytes.load(), r->parts.load(), r->flags.load(), (long long)r->host_capture.load(),
                (long long)r->rx_first.load(), (long long)r->rx_last.load(), (long long)r->q_first.load(),
                (long long)r->q_last.load(), (long long)r->codec_out.load(), (long long)r->image.load(),
                (long long)r->decoded.load(), (long long)r->txn.load(), (long long)r->commit.load(),
                (long long)r->latch.load(), (long long)r->complete.load(), (long long)p,
                s->cfg.present_mode == SWV_PRESENT_SURFACECONTROL ? (int)shown(s, id, *r) : -1, (long long)ph);
        lines++;
    }
    fclose(f);
    return lines;
}


extern "C" int swv_get_vsync(swv_session *s, swv_vsync *o) {
    if (!s || !o) return -1;
    memset(o, 0, sizeof(*o));
    if (s->cfg.present_mode != SWV_PRESENT_SURFACECONTROL) return -1;
    uint32_t last = s->last_id.load();
    std::vector<double> margins, periods;
    int64_t prev_latch = 0;
    for (int i = 0; i < 96 && (int)margins.size() < 32; i++) {
        FrameRec *r = s->rec_if(last - (uint32_t)i);
        if (!r) continue;
        int64_t l = r->latch.load(), tx = r->decoded.load();
        if (l <= 0 || tx <= 0) continue;
        if (!o->last_latch_ns) o->last_latch_ns = l;
        if (!o->last_present_ns && r->present.load() > 0) o->last_present_ns = r->present.load();
        margins.push_back((double)(l - tx));
        if (prev_latch && prev_latch != l) periods.push_back((double)(prev_latch - l));
        prev_latch = l;
    }
    if (margins.empty()) return 0;
    o->samples = (int32_t)margins.size();
    {
        std::vector<double> recent(margins.begin(), margins.begin() + std::min<size_t>(16, margins.size()));
        o->margin_us = (int32_t)(pct(recent, .5) / 1000.0);
    }
    o->margin_low_us = (int32_t)(pct(margins, .1) / 1000.0);
    // consecutive latches are 1 (or more) periods apart: take the median of the 1-period ones
    double nominal = 1e9 / std::max(1, s->cfg.fps);
    std::vector<double> one;
    for (double p : periods) if (p > nominal * 0.5 && p < nominal * 1.5) one.push_back(p);
    o->period_ns = one.empty() ? (int64_t)nominal : (int64_t)pct(one, .5);
    return 0;
}
