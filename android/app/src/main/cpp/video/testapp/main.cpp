// swagstream video test app: plays a local clip through the real swagvideo path at a fixed rate, as if it
// arrived from the network, and writes per-frame telemetry. Launch:
//   adb shell am start -n dev.swagstream.videotest/.TestActivity --es args "mode=sc secs=20"
// Args (space separated key=value): clip=<file in externalDataPath> mode=sc|direct fps=120 secs=20
//   novendor=1 nofence=1 noadpf=1 oneinflight=1 nolldec=1 parts=N (split each AU into N NAL-aligned parts fed
//   over spread_us) spread_us=1000 dim=1|bright=<0..1> (opt-in dimming for unattended runs; default = user brightness, never dimmed with hdr=1) out=<name> (CSV + summary into externalDataPath)
#include <android/choreographer.h>
#include <android/looper.h>
#include <android/native_window_jni.h>
#include <fcntl.h>
#include <media/NdkMediaExtractor.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#include <atomic>
#include <algorithm>
#include <map>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "../swv_internal.h"
#include "swag_video.h"

#define TLOG(...) __android_log_print(ANDROID_LOG_INFO, "swvtest", __VA_ARGS__)

namespace {

ANativeWindow *g_win = nullptr;
std::atomic<bool> g_quit{false};
std::map<std::string, std::string> g_args;
std::string g_dir;

std::string arg(const char *k, const char *def) {
    auto it = g_args.find(k);
    return it == g_args.end() ? def : it->second;
}
int argi(const char *k, int def) { return atoi(arg(k, std::to_string(def).c_str()).c_str()); }

void parse_args(const std::string &s) {
    size_t i = 0;
    while (i < s.size()) {
        size_t j = s.find(' ', i);
        if (j == std::string::npos) j = s.size();
        std::string kv = s.substr(i, j - i);
        size_t e = kv.find('=');
        if (e != std::string::npos) g_args[kv.substr(0, e)] = kv.substr(e + 1);
        i = j + 1;
    }
}

struct Sample { std::vector<uint8_t> d; bool key; };

// marker=1: clip_marker.mp4 has a white 128x128 square top-right on frames (n % 48) < 24, black otherwise.
struct MarkerCheck {
    size_t clip_frames = 1;
    std::atomic<int> ok{0}, bad{0};
    std::atomic<int64_t> first_bad{-1};
};
MarkerCheck g_mk;

// probe=x:y,x:y,... : mean decoded Y'CbCr codes at those points over the run
struct ProbeAcc {
    std::mutex mu;
    std::vector<std::pair<int, int>> pts;
    std::vector<double> sum;  // 3 per point
    std::vector<double> mn, mx;
    int frames = 0;
};
ProbeAcc g_pr;

void on_probe(void *, uint32_t, int n, const float *c) {
    std::lock_guard<std::mutex> l(g_pr.mu);
    for (int i = 0; i < 3 * n; i++) {
        g_pr.sum[i] += c[i];
        g_pr.mn[i] = std::min(g_pr.mn[i], (double)c[i]);
        g_pr.mx[i] = std::max(g_pr.mx[i], (double)c[i]);
    }
    g_pr.frames++;
}

void on_marker(void *, uint32_t id, uint32_t bits, int64_t t_dec, int64_t t_pres) {
    bool expect = ((id % g_mk.clip_frames) % 48) < 24;
    if ((bits & 1) == (uint32_t)expect) g_mk.ok++;
    else if (g_mk.bad++ == 0) g_mk.first_bad = id;
}

// Split an Annex-B access unit into up to n parts at NAL start codes (simulates per-slice arrival).
std::vector<std::pair<size_t, size_t>> split_parts(const std::vector<uint8_t> &d, int n) {
    std::vector<size_t> starts;
    for (size_t i = 0; i + 3 < d.size(); i++) {
        if (d[i] == 0 && d[i + 1] == 0 && d[i + 2] == 1) { starts.push_back(i > 0 && d[i - 1] == 0 ? i - 1 : i); i += 2; }
    }
    std::vector<std::pair<size_t, size_t>> out;
    if (n <= 1 || starts.size() < 2) { out.push_back({0, d.size()}); return out; }
    // group NALs into n parts of roughly equal size
    size_t target = d.size() / n, cur = 0;
    for (size_t k = 1; k < starts.size(); k++) {
        if (starts[k] - cur >= target && (int)out.size() < n - 1) { out.push_back({cur, starts[k] - cur}); cur = starts[k]; }
    }
    out.push_back({cur, d.size() - cur});
    return out;
}

void sleep_until(int64_t t) {
    struct timespec ts{(time_t)(t / 1000000000LL), (long)(t % 1000000000LL)};
    while (clock_nanosleep(CLOCK_MONOTONIC, TIMER_ABSTIME, &ts, nullptr) == EINTR) {}
}

std::string run() {
    std::string clip = g_dir + "/" + arg("clip", "clip_hevc.mp4");
    int fd = open(clip.c_str(), O_RDONLY);
    if (fd < 0) { return "error=no_clip path=" + clip; }
    struct stat sb;
    fstat(fd, &sb);
    AMediaExtractor *ex = AMediaExtractor_new();
    AMediaExtractor_setDataSourceFd(ex, fd, 0, sb.st_size);
    AMediaFormat *tf = AMediaExtractor_getTrackFormat(ex, 0);
    const char *mime = nullptr;
    int32_t w = 0, h = 0;
    AMediaFormat_getString(tf, AMEDIAFORMAT_KEY_MIME, &mime);
    AMediaFormat_getInt32(tf, AMEDIAFORMAT_KEY_WIDTH, &w);
    AMediaFormat_getInt32(tf, AMEDIAFORMAT_KEY_HEIGHT, &h);
    std::string smime = mime ? mime : "";
    std::vector<uint8_t> csd;
    void *cp = nullptr;
    size_t cl = 0;
    if (AMediaFormat_getBuffer(tf, "csd-0", &cp, &cl) && cl) csd.assign((uint8_t *)cp, (uint8_t *)cp + cl);
    AMediaExtractor_selectTrack(ex, 0);
    std::vector<Sample> samples;
    std::vector<uint8_t> buf(4 << 20);
    for (;;) {
        ssize_t n = AMediaExtractor_readSampleData(ex, buf.data(), buf.size());
        if (n < 0) break;
        uint32_t fl = AMediaExtractor_getSampleFlags(ex);
        samples.push_back({std::vector<uint8_t>(buf.begin(), buf.begin() + n), (fl & AMEDIAEXTRACTOR_SAMPLE_FLAG_SYNC) != 0});
        AMediaExtractor_advance(ex);
    }
    AMediaFormat_delete(tf);
    AMediaExtractor_delete(ex);
    close(fd);
    size_t total = 0;
    for (auto &s : samples) total += s.d.size();
    TLOG("clip %s %s %dx%d samples=%zu avg=%zu B csd=%zu", clip.c_str(), smime.c_str(), w, h, samples.size(),
         samples.empty() ? 0 : total / samples.size(), csd.size());
    if (samples.empty()) { return "error=empty_clip"; }

    int fps = argi("fps", 120);
    swv_config cfg{};
    cfg.window = g_win;
    cfg.codec = smime == "video/av01" ? SWV_CODEC_AV1 : smime == "video/avc" ? SWV_CODEC_AVC : SWV_CODEC_HEVC;
    cfg.width = w;
    cfg.height = h;
    cfg.fps = fps;
    cfg.bit_depth = argi("bits", 10);
    cfg.hdr = argi("hdr", 0);
    {
        std::string md = arg("mode", "sc");
        cfg.present_mode = md == "direct" ? SWV_PRESENT_DIRECT : md == "fb" ? SWV_PRESENT_FRONTBUFFER : SWV_PRESENT_SURFACECONTROL;
    }
    if (argi("fbdouble", 0)) cfg.flags |= SWV_F_FB_DOUBLE;
    if (argi("novendor", 0)) cfg.flags |= SWV_F_NO_VENDOR_KEYS;
    if (argi("nofence", 0)) cfg.flags |= SWV_F_NO_FENCE_KEYS;
    if (argi("noadpf", 0)) cfg.flags |= SWV_F_NO_ADPF;
    if (argi("oneinflight", 0)) cfg.flags |= SWV_F_ONE_IN_FLIGHT;
    if (argi("nolldec", 0)) cfg.flags |= SWV_F_NO_LL_DECODER;
    if (argi("prio0", 0)) cfg.flags |= SWV_F_PRIO_REALTIME;
    if (argi("nooprate", 0)) cfg.flags |= SWV_F_NO_OPRATE;
    swv_session *s = swv_create(&cfg);
    if (!s) { return "error=create_failed"; }

    g_mk.clip_frames = samples.size();
    g_mk.ok = 0; g_mk.bad = 0; g_mk.first_bad = -1;
    {
        std::lock_guard<std::mutex> l(g_pr.mu);
        g_pr.pts.clear();
        std::string pl = arg("probe", "");
        size_t i = 0;
        while (i < pl.size()) {
            size_t j = pl.find(',', i);
            if (j == std::string::npos) j = pl.size();
            std::string xy = pl.substr(i, j - i);
            size_t c = xy.find(':');
            if (c != std::string::npos) g_pr.pts.push_back({atoi(xy.c_str()), atoi(xy.c_str() + c + 1)});
            i = j + 1;
        }
        g_pr.sum.assign(3 * g_pr.pts.size(), 0);
        g_pr.mn.assign(3 * g_pr.pts.size(), 1e9);
        g_pr.mx.assign(3 * g_pr.pts.size(), -1e9);
        g_pr.frames = 0;
    }
    if (!g_pr.pts.empty()) {
        std::vector<swv_probe_point> pp;
        for (auto &p : g_pr.pts) pp.push_back({p.first, p.second});
        TLOG("probe armed: %d", swv_set_probe(s, pp.data(), (int)pp.size(), argi("probe_every", 10), on_probe, nullptr));
    }
    if (argi("marker", 0)) TLOG("marker armed: %d", swv_set_marker(s, w - 96, 32, 64, 1, on_marker, nullptr));
    int secs = argi("secs", 20), parts = argi("parts", 1), spread_us = argi("spread_us", 1000);
    int accumulate = argi("accumulate", 0);
    int64_t period = 1000000000LL / fps;
    swv_frame_meta m{};
    if (!csd.empty() && cfg.codec != SWV_CODEC_AV1) {
        m.frame_id = 0;
        swv_submit(s, &m, csd.data(), csd.size(), SWV_IN_CODEC_CFG);
    }
    int64_t t0 = swv::now_ns() + 50000000LL, next_log = t0 + 1000000000LL;
    int64_t frames = (int64_t)secs * fps;
    int fails = 0;
    TLOG("feeding %lld frames at %d fps, parts=%d", (long long)frames, fps, parts);
    int64_t i = 0;
    // pl=1: emulate the host's phase alignment from the client's VSYNC_REPORT data (swv_get_vsync): shift the
    // feed phase so frames reach the present path target_us before SurfaceFlinger's latch.
    int pl = argi("pl", 0), target_us = argi("target_us", 1500);
    int64_t shift = 0;
    for (i = 0; i < frames && !g_quit.load(); i++) {
        if (pl && i > 0 && i % 24 == 0) {
            swv_vsync vs;
            if (swv_get_vsync(s, &vs) == 0 && vs.samples >= 8) {
                int64_t m = argi("pl_low", 0) ? vs.margin_low_us : vs.margin_us;
                int64_t e = m * 1000 - (int64_t)target_us * 1000;
                if (e > vs.period_ns / 2) e -= vs.period_ns;
                shift += e / 2;
            }
        }
        int64_t t = t0 + i * period + shift;
        sleep_until(t);
        const Sample &smp = samples[i % samples.size()];
        m.frame_id = (uint32_t)i;
        m.host_capture_ns = t;
        m.rx_first_ns = swv::now_ns();
        m.rx_last_ns = 0;
        auto ps = split_parts(smp.d, parts);
        for (size_t k = 0; k < ps.size(); k++) {
            bool last = k + 1 == ps.size();
            if (k > 0) sleep_until(t + (int64_t)spread_us * 1000 * (int64_t)k / (int64_t)(ps.size() - 1));
            if (last) m.rx_last_ns = swv::now_ns();
            int r = 0;
            if (accumulate) {
                // same arrival times, but the whole AU is queued only when its last part "arrived"
                if (last) r = swv_submit(s, &m, smp.d.data(), smp.d.size(), smp.key ? SWV_IN_KEYFRAME : 0);
            } else {
                r = swv_submit(s, &m, smp.d.data() + ps[k].first, ps[k].second,
                               (smp.key ? SWV_IN_KEYFRAME : 0) | (last ? 0 : SWV_IN_PARTIAL));
            }
            if (r < 0 && ++fails < 10) TLOG("submit %lld part %zu -> %d", (long long)i, k, r);
        }
        if (t >= next_log) {
            char line[160];
            swv_stats_line(s, line, sizeof line);
            TLOG("%s", line);
            next_log += 1000000000LL;
        }
    }
    TLOG("fed %lld frames (quit=%d)", (long long)i, (int)g_quit.load());
    if (g_quit.load()) { swv_destroy(s); return "aborted"; }
    usleep(300000);  // let the last presents land
    swv_stats st;
    swv_get_stats(s, &st);
    std::string out = arg("out", "run");
    std::string csv = g_dir + "/" + out + ".csv";
    int lines = swv_dump_csv(s, csv.c_str());
    char res[1024];
    snprintf(res, sizeof res,
             "out=%s decoder=%s keys=[%s] in=%llu dec=%llu shown=%llu dropped=%llu fails=%d "
             "decode_ms=%.2f/%.2f/%.2f present_ms=%.2f/%.2f/%.2f total_ms=%.2f/%.2f/%.2f latch_slack_ms=%.2f csv_lines=%d "
             "marker_ok=%d marker_bad=%d first_bad=%lld",
             out.c_str(), st.decoder_name, st.keys_applied, (unsigned long long)st.frames_in,
             (unsigned long long)st.frames_decoded, (unsigned long long)st.frames_presented,
             (unsigned long long)st.frames_dropped, fails, st.decode_p50, st.decode_p95, st.decode_p99, st.present_p50,
             st.present_p95, st.present_p99, st.total_p50, st.total_p95, st.total_p99, st.latch_slack_p50, lines,
             g_mk.ok.load(), g_mk.bad.load(), (long long)g_mk.first_bad.load());
    std::string r = res;
    {
        std::lock_guard<std::mutex> l(g_pr.mu);
        if (!g_pr.pts.empty()) {
            char b[256];
            snprintf(b, sizeof b, " probe_frames=%d", g_pr.frames);
            r += b;
            for (size_t i = 0; i < g_pr.pts.size() && g_pr.frames; i++) {
                snprintf(b, sizeof b, " p%zu@%d:%d=Y%.1f[%.0f-%.0f]/Cb%.1f/Cr%.1f", i, g_pr.pts[i].first,
                         g_pr.pts[i].second, g_pr.sum[3 * i] / g_pr.frames, g_pr.mn[3 * i], g_pr.mx[3 * i],
                         g_pr.sum[3 * i + 1] / g_pr.frames, g_pr.sum[3 * i + 2] / g_pr.frames);
                r += b;
            }
        }
    }
    if (argi("hold_ms", 0)) usleep(argi("hold_ms", 0) * 1000);
    swv_destroy(s);
    return r;
}


// ---- M3 experiment: N vertical stripes, one decoder + one layer each ----------------------------------------
struct Clip { std::vector<Sample> samples; std::vector<uint8_t> csd; int w = 0, h = 0; std::string mime; };

bool load_clip(const std::string &path, Clip &c) {
    int fd = open(path.c_str(), O_RDONLY);
    if (fd < 0) return false;
    struct stat sb;
    fstat(fd, &sb);
    AMediaExtractor *ex = AMediaExtractor_new();
    AMediaExtractor_setDataSourceFd(ex, fd, 0, sb.st_size);
    AMediaFormat *tf = AMediaExtractor_getTrackFormat(ex, 0);
    const char *mime = nullptr;
    AMediaFormat_getString(tf, AMEDIAFORMAT_KEY_MIME, &mime);
    AMediaFormat_getInt32(tf, AMEDIAFORMAT_KEY_WIDTH, &c.w);
    AMediaFormat_getInt32(tf, AMEDIAFORMAT_KEY_HEIGHT, &c.h);
    c.mime = mime ? mime : "";
    void *cp = nullptr;
    size_t cl = 0;
    if (AMediaFormat_getBuffer(tf, "csd-0", &cp, &cl) && cl) c.csd.assign((uint8_t *)cp, (uint8_t *)cp + cl);
    AMediaExtractor_selectTrack(ex, 0);
    std::vector<uint8_t> buf(4 << 20);
    for (;;) {
        ssize_t n = AMediaExtractor_readSampleData(ex, buf.data(), buf.size());
        if (n < 0) break;
        uint32_t fl = AMediaExtractor_getSampleFlags(ex);
        c.samples.push_back({std::vector<uint8_t>(buf.begin(), buf.begin() + n), (fl & AMEDIAEXTRACTOR_SAMPLE_FLAG_SYNC) != 0});
        AMediaExtractor_advance(ex);
    }
    AMediaFormat_delete(tf);
    AMediaExtractor_delete(ex);
    close(fd);
    return !c.samples.empty();
}

// stripes=N stripe_clip=<prefix> (files <prefix>0.mp4 .. <prefix>N-1.mp4, each W/N x H): stripe k is shown at
// x = k*winW/N. stripe_spread_us = arrival spread across the stripes (stripe k at t + spread*k/(N-1)).
std::string run_stripes() {
    int n = argi("stripes", 4);
    std::string prefix = arg("stripe_clip", "clip_st");
    std::vector<Clip> clips(n);
    for (int k = 0; k < n; k++)
        if (!load_clip(g_dir + "/" + prefix + std::to_string(k) + ".mp4", clips[k])) return "error=no_stripe_clip";
    int fps = argi("fps", 120), secs = argi("secs", 10), spread_us = argi("stripe_spread_us", 0);
    int ww = ANativeWindow_getWidth(g_win), wh = ANativeWindow_getHeight(g_win);
    std::vector<swv_session *> ss(n, nullptr);
    for (int k = 0; k < n; k++) {
        swv_config cfg{};
        cfg.window = g_win;
        cfg.codec = clips[k].mime == "video/av01" ? SWV_CODEC_AV1 : SWV_CODEC_HEVC;
        cfg.width = clips[k].w;
        cfg.height = clips[k].h;
        cfg.fps = fps;
        cfg.bit_depth = argi("bits", 10);
        cfg.hdr = argi("hdr", 0);
        cfg.present_mode = SWV_PRESENT_SURFACECONTROL;
        if (argi("noadpf", 0)) cfg.flags |= SWV_F_NO_ADPF;
        cfg.dst_x = k * ww / n;
        cfg.dst_y = 0;
        cfg.dst_w = (k + 1) * ww / n - cfg.dst_x;
        cfg.dst_h = wh;
        ss[k] = swv_create(&cfg);
        if (!ss[k]) {
            for (auto *x : ss) if (x) swv_destroy(x);
            return "error=create_failed stripe=" + std::to_string(k);
        }
        if (!clips[k].csd.empty()) {
            swv_frame_meta m{};
            swv_submit(ss[k], &m, clips[k].csd.data(), clips[k].csd.size(), SWV_IN_CODEC_CFG);
        }
    }
    TLOG("stripes: %d sessions, %dx%d each, window %dx%d", n, clips[0].w, clips[0].h, ww, wh);
    int64_t period = 1000000000LL / fps, t0 = swv::now_ns() + 50000000LL, frames = (int64_t)secs * fps;
    int pl = argi("pl", 0), target_us = argi("target_us", 1000);
    int64_t shift = 0, i = 0;
    for (i = 0; i < frames && !g_quit.load(); i++) {
        if (pl && i > 0 && i % 24 == 0) {
            // control on the LAST stripe to latch: the frame is complete only when all stripes are
            int64_t worst = INT64_MAX, per = 0;
            for (auto *x : ss) {
                swv_vsync vs;
                if (swv_get_vsync(x, &vs) == 0 && vs.samples >= 8) {
                    int64_t m = argi("pl_low", 0) ? vs.margin_low_us : vs.margin_us;
                    worst = std::min(worst, m);
                    per = vs.period_ns;
                }
            }
            if (worst != INT64_MAX) {
                int64_t e = worst * 1000 - (int64_t)target_us * 1000;
                if (e > per / 2) e -= per;
                shift += e / 2;
            }
        }
        int64_t t = t0 + i * period + shift;
        for (int k = 0; k < n; k++) {
            sleep_until(t + (n > 1 ? (int64_t)spread_us * 1000 * k / (n - 1) : 0));
            const Sample &smp = clips[k].samples[i % clips[k].samples.size()];
            swv_frame_meta m{};
            m.frame_id = (uint32_t)i;
            m.host_capture_ns = t;
            m.rx_first_ns = m.rx_last_ns = swv::now_ns();
            swv_submit(ss[k], &m, smp.d.data(), smp.d.size(), smp.key ? SWV_IN_KEYFRAME : 0);
        }
    }
    if (g_quit.load()) { for (auto *x : ss) swv_destroy(x); return "aborted"; }
    usleep(300000);
    std::string out = arg("out", "stripes"), r = "out=" + out + " stripes=" + std::to_string(n);
    for (int k = 0; k < n; k++) {
        swv_stats st;
        swv_get_stats(ss[k], &st);
        int lines = swv_dump_csv(ss[k], (g_dir + "/" + out + "_s" + std::to_string(k) + ".csv").c_str());
        char b[400];
        snprintf(b, sizeof b, " | s%d dec=%llu shown=%llu dropped=%llu decode_ms=%.2f/%.2f/%.2f total_ms=%.2f/%.2f/%.2f csv=%d",
                 k, (unsigned long long)st.frames_decoded, (unsigned long long)st.frames_presented,
                 (unsigned long long)st.frames_dropped, st.decode_p50, st.decode_p95, st.decode_p99, st.total_p50,
                 st.total_p95, st.total_p99, lines);
        r += b;
    }
    for (auto *x : ss) swv_destroy(x);
    return r;
}

// Vsync recorder (vsync=1): AChoreographer frame times on a looper thread, written to <out>_vsync.txt. Gives
// the display refresh grid so SurfaceControl present fences and front-buffer GPU-done times can be compared
// against the same vsyncs.
struct VsyncRec {
    std::thread th;
    std::atomic<bool> stop{false};
    std::atomic<ALooper *> looper{nullptr};
    std::mutex mu;
    std::vector<int64_t> ts;
    static void cb(int64_t t, void *d) {
        VsyncRec *v = (VsyncRec *)d;
        {
            std::lock_guard<std::mutex> l(v->mu);
            v->ts.push_back(t);
        }
        if (!v->stop.load()) AChoreographer_postFrameCallback64(AChoreographer_getInstance(), cb, v);
    }
    void start() {
        th = std::thread([this] {
            ALooper *lp = ALooper_prepare(0);
            ALooper_acquire(lp);
            looper = lp;
            AChoreographer_postFrameCallback64(AChoreographer_getInstance(), cb, this);
            while (!stop.load()) ALooper_pollOnce(100, nullptr, nullptr, nullptr);
            ALooper_release(lp);
        });
    }
    void finish(const std::string &path) {
        stop = true;
        if (ALooper *lp = looper.load()) ALooper_wake(lp);
        if (th.joinable()) th.join();
        FILE *f = fopen(path.c_str(), "w");
        if (!f) return;
        std::lock_guard<std::mutex> l(mu);
        for (int64_t t : ts) fprintf(f, "%lld\n", (long long)t);
        fclose(f);
    }
};

}  // namespace

extern "C" JNIEXPORT jint JNI_OnLoad(JavaVM *vm, void *) {
    swv_global_init(vm);
    return JNI_VERSION_1_6;
}

extern "C" JNIEXPORT jstring JNICALL Java_dev_swagstream_videotest_TestActivity_nativeRun(JNIEnv *env, jclass,
                                                                                          jobject surface,
                                                                                          jstring jargs, jstring jdir) {
    const char *a = env->GetStringUTFChars(jargs, nullptr);
    const char *d = env->GetStringUTFChars(jdir, nullptr);
    g_args.clear();
    parse_args(a);
    g_dir = d;
    env->ReleaseStringUTFChars(jargs, a);
    env->ReleaseStringUTFChars(jdir, d);
    g_quit = false;
    g_win = ANativeWindow_fromSurface(env, surface);
    // seq=clip:hdr:secs,clip:hdr:secs,... : consecutive sessions on the same window (mid-session switch test)
    std::string r;
    std::string seq = arg("seq", "");
    VsyncRec vrec;
    if (argi("vsync", 0)) vrec.start();
    if (argi("stripes", 0) > 0) {
        r = run_stripes();
    } else if (seq.empty()) {
        r = run();
    } else {
        std::string base = arg("out", "run");
        size_t i = 0;
        int k = 0;
        while (i < seq.size() && !g_quit.load()) {
            size_t j = seq.find(',', i);
            if (j == std::string::npos) j = seq.size();
            std::string e = seq.substr(i, j - i);
            size_t c1 = e.find(':'), c2 = e.find(':', c1 + 1);
            g_args["clip"] = e.substr(0, c1);
            g_args["hdr"] = e.substr(c1 + 1, c2 - c1 - 1);
            g_args["secs"] = e.substr(c2 + 1);
            g_args["out"] = base + "_" + std::to_string(k++);
            std::string one = run();
            TLOG("SEQ %s", one.c_str());
            r += (r.empty() ? "" : " || ") + one;
            i = j + 1;
        }
    }
    if (argi("vsync", 0)) vrec.finish(g_dir + "/" + arg("out", "run") + "_vsync.txt");
    ANativeWindow_release(g_win);
    g_win = nullptr;
    return env->NewStringUTF(r.c_str());
}

extern "C" JNIEXPORT void JNICALL Java_dev_swagstream_videotest_TestActivity_nativeStop(JNIEnv *, jclass) {
    g_quit = true;
}
