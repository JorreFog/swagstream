// cc_replay: feeds a swagstreamd --cc-csv trace (one row per TRAIN_REPORT) through SftCc open-loop and prints the
// decisions it would have made. Open-loop: the recorded trains were shaped by the controller that ran live, so
// pacing effects (e.g. the pacing <-> C_est lock-in) are not reproduced; delay and loss behaviour are.
//
//   cc_replay TRACE.csv|- [--drift-ppm N] [--min-target-p50 MBIT] [--max-below-half SECONDS]
//
// --drift-ppm emulates the client's 20 Hz uplink clock pings with that clock drift (the Odin <-> PC value is 64).
// --min-target-p50 makes it a regression check: exit 1 if the replayed target p50 is below MBIT Mbit/s.
#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <iostream>
#include <map>
#include <sstream>
#include <string>
#include <vector>

#include "swag/congestion.h"

using namespace swag;

int main(int argc, char** argv) {
    if (argc < 2) {
        std::fprintf(stderr, "usage: cc_replay TRACE.csv|- [--drift-ppm N] [--min-target-p50 MBIT] [--max-below-half S]\n");
        return 2;
    }
    double drift_ppm = 0, min_p50 = -1, max_below = -1;
    for (int i = 2; i + 1 < argc; i += 2) {
        std::string a = argv[i];
        if (a == "--drift-ppm") drift_ppm = std::atof(argv[i + 1]);
        else if (a == "--min-target-p50") min_p50 = std::atof(argv[i + 1]);
        else if (a == "--max-below-half") max_below = std::atof(argv[i + 1]);
        else {
            std::fprintf(stderr, "cc_replay: unknown option %s\n", a.c_str());
            return 2;
        }
    }
    std::ifstream file;
    std::istream* in = &std::cin;
    if (std::string(argv[1]) != "-") {
        file.open(argv[1]);
        if (!file) {
            std::fprintf(stderr, "cc_replay: cannot open %s\n", argv[1]);
            return 2;
        }
        in = &file;
    }
    std::string line;
    std::getline(*in, line);  // header: host_us,frame_id,pkts_rx,pkts_sent,bytes_rx,ts_us,tr_us,owd_raw_us,...
    CcConfig c;
    c.start_kbps = 40000;
    SftCc cc(c);
    std::map<int, int> acts;
    std::vector<double> rates, qds;
    uint64_t t0 = 0, next_ping = 0;
    while (std::getline(*in, line)) {
        std::stringstream ss(line);
        std::vector<std::string> v;
        std::string x;
        while (std::getline(ss, x, ',')) v.push_back(x);
        if (v.size() < 8) continue;
        const uint64_t host = std::stoull(v[0]);
        if (!t0) t0 = host;
        TrainReport t;
        t.frame_id = uint32_t(std::stoul(v[1]));
        t.pkts_rx = uint16_t(std::stoi(v[2]));
        t.pkts_sent = uint16_t(std::stoi(v[3]));
        t.bytes_rx = uint32_t(std::stoul(v[4]));
        t.first_send = uint32_t(host);
        t.last_send = t.first_send + uint32_t(std::stoi(v[5]));
        t.first_rx = t.first_send + uint32_t(std::stoll(v[7]));
        t.last_rx = t.first_rx + uint32_t(std::stoi(v[6]));
        if (host >= next_ping) {
            const double dt = double(host - t0);
            cc.on_uplink_sample(host, uint64_t(double(host) + drift_ppm * 1e-6 * dt) - 500);
            next_ping = host + 50000;
        }
        cc.on_train(t);
        acts[int(cc.last_action())]++;
        rates.push_back(cc.target_kbps() / 1000.0);
        qds.push_back(cc.queue_delay_us());
    }
    if (rates.empty()) {
        std::fprintf(stderr, "cc_replay: no reports\n");
        return 2;
    }
    auto pct = [](std::vector<double> a, double p) {
        std::sort(a.begin(), a.end());
        return a[size_t(p * double(a.size() - 1))];
    };
    const double p50 = pct(rates, .5);
    // Recovery: time (s, at one report per frame of 120 fps) the target spent below half its p90.
    const double half = pct(rates, .9) / 2;
    double below_s = 0;
    for (double r : rates) below_s += r < half ? 1.0 / 120 : 0;
    std::printf("%zu reports | hold %d inc %d dec %d cong %d | qd p50 %.0f p90 %.0f p99 %.0f us | "
                "target p10 %.1f p50 %.1f p90 %.1f Mbit/s, final %.1f, %.1f s below half | drift est %.1f ppm\n",
                rates.size(), acts[0], acts[1], acts[2], acts[3], pct(qds, .5), pct(qds, .9), pct(qds, .99),
                pct(rates, .1), p50, pct(rates, .9), rates.back(), below_s, cc.drift_ppm());
    if (min_p50 >= 0 && p50 < min_p50) {
        std::printf("FAIL: target p50 %.1f < %.1f Mbit/s\n", p50, min_p50);
        return 1;
    }
    if (max_below >= 0 && below_s > max_below) {
        std::printf("FAIL: %.1f s below half rate > %.1f s\n", below_s, max_below);
        return 1;
    }
    return 0;
}
