// swagstreamd: the swagstream host daemon (UDP 9900, discovery 9901).
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>

#include "../session/server.h"

static swag::host::Server* g_server = nullptr;

static void usage() {
    std::fprintf(stderr,
                 "usage: swagstreamd [options]\n"
                 "  --port N            media port (default 9900; discovery is on 9901)\n"
                 "  --source S          kms | test | synthetic (default kms)\n"
                 "  --connector C       KMS connector (default HDMI-A-1)\n"
                 "  --size WxH          encode size (default: client display)\n"
                 "  --fps N             (default 120)\n"
                 "  --8bit              HEVC Main instead of Main10\n"
                 "  --hdr auto|on|off   HDR10 when the client display supports it (default auto)\n"
                 "  --slices N          slices per frame (default 4)\n"
                 "  --subframe          sub-frame readback (send slices as NVENC finishes them)\n"
                 "  --preset N          NVENC P1..P7 (default 1)\n"
                 "  --bitrate KBPS      start bitrate (default 60000)\n"
                 "  --max-bitrate KBPS  cap (default 150000)\n"
                 "  --no-cc             fixed bitrate (no congestion control)\n"
                 "  --fec R             fixed FEC ratio, e.g. 0.1 (default adaptive)\n"
                 "  --pace MBPS         fixed pacing rate (default from congestion control)\n"
                 "  --no-audio  --no-input  --no-discovery  --no-pairing\n"
                 "  --pin NNNNNN        fixed pairing PIN (testing only)\n"
                 "  --csv FILE          per-frame host timing CSV\n"
                 "  --cc-csv FILE       per-frame congestion-control trace CSV (train, queue delay, rate, action)\n"
                 "  --config DIR        config dir (default ~/.config/swagstream)\n"
                 "  --sdr-white NITS     plug in HDR, stream SDR: nits mapped to SDR white (default: KWin's SDR brightness)\n"
                 "  --sdr-knee K        0.5..1: roll highlights off from K*white instead of clipping (default 1)\n"
                 "  --no-plug-enable    KMS: don't switch the connector on at the client's mode for the session\n"
                 "  --kwin-hdr-follow   KMS: switch KWin's HDR on the connector off while the client wants SDR, restore after\n"
                 "  --no-phase          ignore the client's VSYNC_REPORT (no frame-timing phase alignment)\n"
                 "  --phase-target-us N wanted client present margin (default 500, p10)\n"
                 "  --no-rt             don't ask for SCHED_FIFO on the net/synthetic threads\n"
                 "  -v                  verbose stats every second\n");
}

int main(int argc, char** argv) {
    swag::host::ServerOptions o;
    for (int i = 1; i < argc; ++i) {
        std::string a = argv[i];
        auto next = [&]() -> std::string {
            if (i + 1 >= argc) {
                usage();
                std::exit(2);
            }
            return argv[++i];
        };
        if (a == "--port") o.port = uint16_t(std::stoi(next()));
        else if (a == "--source") {
            std::string s = next();
            o.source = s == "test" ? swag::host::SourceKind::TestPattern
                       : s == "synthetic" ? swag::host::SourceKind::Synthetic
                                          : swag::host::SourceKind::Kms;
        } else if (a == "--connector") o.connector = next();
        else if (a == "--size") {
            std::string s = next();
            if (sscanf(s.c_str(), "%ux%u", &o.width, &o.height) != 2) { usage(); return 2; }
        } else if (a == "--fps") o.fps = uint32_t(std::stoi(next()));
        else if (a == "--8bit") o.ten_bit = false;
        else if (a == "--hdr") {
            std::string s = next();
            o.hdr = s == "on" ? swag::host::HdrMode::On : s == "off" ? swag::host::HdrMode::Off : swag::host::HdrMode::Auto;
        }
        else if (a == "--slices") o.slices = std::stoi(next());
        else if (a == "--subframe") o.subframe = true;
        else if (a == "--preset") o.preset = std::stoi(next());
        else if (a == "--bitrate") o.start_kbps = uint32_t(std::stoul(next()));
        else if (a == "--max-bitrate") o.max_kbps = uint32_t(std::stoul(next()));
        else if (a == "--no-cc") o.cc = false;
        else if (a == "--fec") o.fec_ratio = std::stod(next());
        else if (a == "--pace") o.pace_mbps = std::stod(next());
        else if (a == "--no-audio") o.audio = false;
        else if (a == "--no-input") o.input = false;
        else if (a == "--no-discovery") o.discovery = false;
        else if (a == "--no-pairing") o.allow_pairing = false;
        else if (a == "--pin") o.fixed_pin = next();
        else if (a == "--csv") o.csv_path = next();
        else if (a == "--cc-csv") o.cc_csv_path = next();
        else if (a == "--config") o.config_dir = next();
        else if (a == "-v") o.verbose = true;
        else if (a == "--no-rt") o.rt = false;
        else if (a == "--no-phase") o.phase_align = false;
        else if (a == "--sdr-white") o.sdr_white_nits = std::stof(next());
        else if (a == "--sdr-knee") o.sdr_knee = std::stof(next());
        else if (a == "--kwin-hdr-follow") o.kwin_hdr_follow = true;
        else if (a == "--no-plug-enable") o.plug_enable = false;
        else if (a == "--phase-target-us") o.phase_target_us = std::stoi(next());
        else { usage(); return a == "-h" || a == "--help" ? 0 : 2; }
    }
    if (!o.cc) o.max_kbps = o.start_kbps;
    if (!o.fixed_pin.empty())
        std::fprintf(stderr, "swagstreamd: WARNING fixed pairing PIN in use (testing only)\n");
    swag::host::Server s(o);
    std::string err;
    if (!s.init(&err)) {
        std::fprintf(stderr, "swagstreamd: %s\n", err.c_str());
        return 1;
    }
    g_server = &s;
    struct sigaction sa{};
    sa.sa_handler = [](int) { if (g_server) g_server->stop(); };
    sigaction(SIGINT, &sa, nullptr);
    sigaction(SIGTERM, &sa, nullptr);
    signal(SIGPIPE, SIG_IGN);
    return s.run();
}
