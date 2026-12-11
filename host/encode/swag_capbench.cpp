// SPDX-License-Identifier: MIT
// swag-capbench: run the capture -> CSC -> NVENC pipeline standalone, print per-stage percentiles, write the
// elementary stream (check with ffprobe), optional per-frame CSV and a simulated-loss reference-selection test.
//
//   swag-capbench [--source pattern|kms] [--seconds S | --frames N] [--codec hevc|av1|h264] [--8bit]
//                 [--bitrate KBPS] [--preset 1..7] [--split MODE] [--slices N] [--subframe] [--noise X]
//                 [--fps N] [--poll-hz HZ] [--connector NAME] [--ref optimistic|acked]
//                 [--out FILE] [--csv FILE] [--loss FIRST:COUNT[:EVERY]] [--lossy-out FILE] [--aq]
#include <signal.h>
#include <time.h>

#include <algorithm>
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <string>
#include <vector>

#include "swag/video_pipeline.h"

namespace {
std::atomic<bool> g_stop{false};
void on_sig(int) { g_stop = true; }

int64_t now_ns() {
    timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return int64_t(ts.tv_sec) * 1000000000ll + ts.tv_nsec;
}

struct Row {
    uint64_t id, src_n;
    double acq, csc, enc, total, first_slice;
    size_t bytes;
    bool key;
    uint64_t ref;
};

void pr(const char* name, std::vector<double> v) {
    if (v.empty()) return;
    std::sort(v.begin(), v.end());
    auto q = [&](double p) { return v[std::min(v.size() - 1, size_t(p * double(v.size() - 1) + 0.5))]; };
    double sum = 0;
    for (double x : v) sum += x;
    printf("  %-26s mean %7.3f  p50 %7.3f  p90 %7.3f  p99 %7.3f  max %7.3f ms\n", name, sum / double(v.size()), q(0.5),
           q(0.9), q(0.99), v.back());
}

void usage() {
    fprintf(stderr,
            "usage: swag-capbench [--source pattern|kms] [--seconds S|--frames N] [--codec hevc|av1|h264] [--8bit]\n"
            "  [--bitrate KBPS] [--preset 1..7] [--split MODE] [--slices N] [--subframe] [--noise X] [--fps N]\n"
            "  [--poll-hz HZ] [--connector NAME] [--ref optimistic|acked] [--out FILE] [--csv FILE]\n"
            "  [--loss FIRST:COUNT[:EVERY]] [--lossy-out FILE] [--aq] [--vbv FRAMES] [--size WxH] [--color auto|sdr|hdr] [--cursor]\n"
            "  [--display MAX[:AVG[:MIN[:SDRWHITE]]]] [--display-at FRAME] [--display-live-at FRAME] [--color-at FRAME:MODE] [--phase-at FRAME:US] [--content-max NITS] [--no-tonemap]\n"
            "  [--idle-refresh FPS (KMS, 0 = off)] [--pattern-hdr] [--sdr-white NITS] [--sdr-knee K] [--sdr-inverse auto|nits|pq]   (PQ pattern into an SDR stream: HDR->SDR test)\n");
}
}  // namespace

int main(int argc, char** argv) {
    swag::VideoConfig cfg;
    cfg.source = swag::VideoSource::TestPattern;
    double seconds = 5;
    uint64_t max_frames = 0;
    std::string out_path, csv_path, lossy_path;
    uint64_t loss_first = 0, loss_count = 0, loss_every = 0;
    uint64_t display_at = 0;
    bool display_live = false;
    uint64_t color_at = 0;
    uint64_t phase_at = 0;  // --phase-at FRAME:US -> shift_phase() (test pattern frame clock)
    int64_t phase_us = 0;
    std::vector<int64_t> detect_t;  // per frame, for the --phase-at report  // --color-at FRAME:auto|sdr|hdr -> set_color() mid-stream
    swag::ColorMode late_color = swag::ColorMode::Auto;  // send --display via set_display() after this many frames (mid-stream change)
    for (int i = 1; i < argc; i++) {
        std::string a = argv[i];
        auto next = [&]() -> const char* {
            if (i + 1 >= argc) {
                usage();
                exit(2);
            }
            return argv[++i];
        };
        if (a == "--source") cfg.source = std::string(next()) == "kms" ? swag::VideoSource::Kms : swag::VideoSource::TestPattern;
        else if (a == "--seconds") seconds = atof(next());
        else if (a == "--frames") max_frames = strtoull(next(), nullptr, 10);
        else if (a == "--codec") {
            std::string c = next();
            cfg.codec = c == "av1" ? swag::VideoCodec::AV1 : c == "h264" ? swag::VideoCodec::H264 : swag::VideoCodec::HEVC;
        } else if (a == "--8bit") cfg.ten_bit = false;
        else if (a == "--pattern-hdr") cfg.pattern_hdr = true;
        else if (a == "--idle-refresh") cfg.idle_refresh_fps = std::stod(next());
        else if (a == "--sdr-white") cfg.sdr_white_nits = std::stof(next());
        else if (a == "--sdr-knee") cfg.sdr_knee = std::stof(next());
        else if (a == "--sdr-inverse") {
            std::string m = next();
            cfg.sdr_inverse = m == "nits" ? 1 : m == "pq" ? 2 : 0;
        }
        else if (a == "--bitrate") cfg.bitrate_kbps = uint32_t(atoi(next()));
        else if (a == "--preset") cfg.preset = atoi(next());
        else if (a == "--split") cfg.split_mode = atoi(next());
        else if (a == "--slices") cfg.slices = atoi(next());
        else if (a == "--subframe") cfg.subframe_readback = true;
        else if (a == "--noise") cfg.pattern_noise = float(atof(next()));
        else if (a == "--fps") cfg.fps = uint32_t(atoi(next()));
        else if (a == "--poll-hz") cfg.poll_hz = atof(next());
        else if (a == "--connector") cfg.connector = next();
        else if (a == "--ref") cfg.ref_policy = std::string(next()) == "acked" ? swag::RefPolicy::AckedOnly : swag::RefPolicy::Optimistic;
        else if (a == "--out") out_path = next();
        else if (a == "--lossy-out") lossy_path = next();
        else if (a == "--csv") csv_path = next();
        else if (a == "--aq") cfg.spatial_aq = true;
        else if (a == "--cursor") cfg.pattern_cursor = true;
        else if (a == "--display") {  // MAX[:AVG[:MIN]] nits of the client display
            std::string v = next();  // copy
            float mx = 0, av = 0, mn = 0, sw = 0;
            sscanf(v.c_str(), "%f:%f:%f:%f", &mx, &av, &mn, &sw);
            cfg.display = {mx, av, mn, sw};
        } else if (a == "--color-at") {
            std::string v = next();
            color_at = strtoull(v.c_str(), nullptr, 10);
            std::string m = v.substr(v.find(':') + 1);
            late_color = m == "hdr" ? swag::ColorMode::Hdr : m == "sdr" ? swag::ColorMode::Sdr : swag::ColorMode::Auto;
        } else if (a == "--phase-at") {
            std::string v = next();
            phase_at = strtoull(v.c_str(), nullptr, 10);
            phase_us = strtoll(v.substr(v.find(':') + 1).c_str(), nullptr, 10);
        } else if (a == "--display-at") display_at = strtoull(next(), nullptr, 10);
        else if (a == "--display-live-at") {  // FRAME: switch to --display via set_display_live (no IDR)
            display_at = strtoull(next(), nullptr, 10);
            display_live = true;
        }
        else if (a == "--content-max") cfg.content_max_nits = float(atof(next()));
        else if (a == "--no-tonemap") cfg.tone_map = false;
        else if (a == "--color") {
            std::string c = next();
            cfg.color = c == "hdr" ? swag::ColorMode::Hdr : c == "sdr" ? swag::ColorMode::Sdr : swag::ColorMode::Auto;
        }
        else if (a == "--vbv") cfg.vbv_frames = float(atof(next()));
        else if (a == "--size") {
            if (sscanf(next(), "%ux%u", &cfg.width, &cfg.height) != 2) {
                usage();
                return 2;
            }
        } else if (a == "--loss") {
            unsigned long long f = 0, c = 1, e = 0;
            if (sscanf(next(), "%llu:%llu:%llu", &f, &c, &e) < 1) {
                usage();
                return 2;
            }
            loss_first = f;
            loss_count = c;
            loss_every = e;
        } else {
            usage();
            return 2;
        }
    }
    signal(SIGINT, on_sig);
    signal(SIGTERM, on_sig);

    std::string err;
    swag::DisplayVolume late_display = cfg.display;
    if (display_at) cfg.display = {};
    auto vp = swag::VideoPipeline::create(cfg, &err);
    if (!vp) {
        fprintf(stderr, "create: %s\n", err.c_str());
        return 1;
    }
    printf("%s\n", vp->stats().describe.c_str());

    FILE* out = out_path.empty() ? nullptr : fopen(out_path.c_str(), "wb");
    FILE* lossy = lossy_path.empty() ? nullptr : fopen(lossy_path.c_str(), "wb");
    std::mutex mu;
    std::vector<Row> rows;
    std::vector<int64_t> slice_lat;  // detect -> each slice available (subframe)
    uint64_t total_bytes = 0;
    int64_t first_slice_t = 0;
    std::atomic<uint64_t> done_frames{0};
    swag::VideoPipeline* vpp = vp.get();

    auto is_lost = [&](uint64_t id) {
        if (!loss_first || id < loss_first) return false;
        if (loss_every) {
            uint64_t k = (id - loss_first) % loss_every;
            return k < loss_count;
        }
        return id < loss_first + loss_count;
    };

    auto cb = [&](const swag::EncodedSlice& s) {
        std::lock_guard<std::mutex> l(mu);
        if (out) fwrite(s.data, 1, s.size, out);
        bool lost = is_lost(s.frame_id);
        if (lossy && !lost) fwrite(s.data, 1, s.size, lossy);
        total_bytes += s.size;
        int64_t now = now_ns();
        if (s.slice_index == 0) first_slice_t = now;
        if (cfg.subframe_readback) slice_lat.push_back(now - s.times.detect_ns);
        if (!s.last_in_frame) return;
        const auto& t = s.times;
        Row r{s.frame_id, s.source_frame_number, (t.acquire_ns - t.detect_ns) / 1e6, (t.csc_done_ns - t.acquire_ns) / 1e6,
              (t.encode_done_ns - t.encode_start_ns) / 1e6, (t.encode_done_ns - t.detect_ns) / 1e6,
              (first_slice_t - t.encode_start_ns) / 1e6, 0, s.keyframe, s.ref_frame_id};
        rows.push_back(r);
        // Emulated client: ack every received frame; report a loss once the burst ends (one frame later).
        if (!lost) vpp->ack_frame(s.frame_id);
        if (lost && !is_lost(s.frame_id + 1)) {
            uint64_t first = s.frame_id;
            while (first > 1 && is_lost(first - 1)) first--;
            vpp->lost_frames(first, s.frame_id);
        }
        done_frames++;
        if (display_at && s.frame_id == display_at) {
            if (display_live) vpp->set_display_live(late_display);
            else vpp->set_display(late_display);
        }
        if (color_at && s.frame_id == color_at) vpp->set_color(late_color);
        detect_t.push_back(t.detect_ns);
        if (phase_at && s.frame_id == phase_at)
            printf("shift_phase(%+lld us) -> %s\n", (long long)phase_us, vpp->shift_phase(phase_us * 1000) ? "applied" : "refused");
    };
    if (!vp->start(cb, &err)) {
        fprintf(stderr, "start: %s\n", err.c_str());
        return 1;
    }
    int64_t t0 = now_ns();
    while (!g_stop) {
        timespec ts{0, 20000000};
        nanosleep(&ts, nullptr);
        if (max_frames && done_frames >= max_frames) break;
        if (!max_frames && now_ns() - t0 > int64_t(seconds * 1e9)) break;
        static bool warned = false;
        if (!warned && done_frames == 0 && now_ns() - t0 > 3000000000ll) {
            warned = true;
            fprintf(stderr, "no frames after 3 s (static screen on the plug? nothing moving -> no commits)\n");
        }
    }
    vp->stop();
    double secs = (now_ns() - t0) / 1e9;
    auto st = vp->stats();
    if (out) fclose(out);
    if (lossy) fclose(lossy);

    std::vector<double> acq, csc, enc, tot, first;
    size_t keys = 0;
    for (auto& r : rows) {
        if (r.id <= 2) continue;  // warm-up (first import, IDR)
        acq.push_back(r.acq);
        csc.push_back(r.csc);
        enc.push_back(r.enc);
        tot.push_back(r.total);
        if (cfg.subframe_readback) first.push_back(r.first_slice);
    }
    for (auto& r : rows) keys += r.key;
    printf("frames %zu in %.2f s (%.1f fps), keyframes %zu, dropped %llu, recoveries %llu, avg %.1f kB/frame = %.1f Mbit/s\n",
           rows.size(), secs, rows.size() / secs, keys, (unsigned long long)st.frames_dropped,
           (unsigned long long)st.recoveries, rows.empty() ? 0.0 : total_bytes / 1024.0 / rows.size(),
           total_bytes * 8 / 1e6 / secs);
    printf("  implicit-fence waits %llu, dma-buf imports %llu (cache hits %llu), frames with cursor/overlay %llu, refresh frames %llu\n",
           (unsigned long long)st.implicit_fence_waits, (unsigned long long)st.import_misses,
           (unsigned long long)st.import_hits, (unsigned long long)st.overlay_frames,
           (unsigned long long)st.refresh_frames);
    if (phase_at && detect_t.size() > phase_at + 12) {
        printf("  frame intervals around --phase-at %llu (ms):", (unsigned long long)phase_at);
        for (size_t i = phase_at - 2; i < phase_at + 12; i++) printf(" %.3f", (detect_t[i] - detect_t[i - 1]) / 1e6);
        printf("\n  phase shift applied %+.3f ms\n", st.phase_shift_ns / 1e6);
    }
    printf("  CSC GPU time (last 2 s): p50 %.3f  p99 %.3f ms\n", st.csc_gpu_p50, st.csc_gpu_p99);
    pr("detect -> fds (acquire)", acq);
    pr("fds -> CSC done", csc);
    pr("encode (call -> locked)", enc);
    if (!first.empty()) pr("encode call -> 1st slice", first);
    pr("detect -> encoded (total)", tot);
    if (!csv_path.empty()) {
        FILE* c = fopen(csv_path.c_str(), "w");
        if (c) {
            fprintf(c, "frame_id,source_frame,acquire_ms,csc_ms,encode_ms,total_ms,keyframe,ref\n");
            for (auto& r : rows)
                fprintf(c, "%llu,%llu,%.4f,%.4f,%.4f,%.4f,%d,%llu\n", (unsigned long long)r.id,
                        (unsigned long long)r.src_n, r.acq, r.csc, r.enc, r.total, r.key ? 1 : 0,
                        (unsigned long long)r.ref);
            fclose(c);
        }
    }
    return 0;
}
