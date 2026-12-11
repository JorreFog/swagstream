#include <cmath>
#include <random>

#include "swag/clock.h"
#include "swag/client_session.h"
#include "swag/congestion.h"
#include "swag/stats.h"
#include "test.h"

using namespace swag;

TEST(clock_sync_offset_and_drift) {
    // Peer clock = local * (1 + 50 ppm) + 123456 us. Path delay 1 ms each way + random queuing up to 3 ms.
    std::mt19937 rng(3);
    std::exponential_distribution<double> q(1.0 / 800.0);
    ClockSync cs;
    const double drift = 50e-6, off0 = 123456;
    auto peer = [&](double local) { return local * (1 + drift) + off0; };
    double t = 1e6;
    double worst = 0;
    for (int i = 0; i < 400; ++i) {  // 20 s at 20 Hz
        double t1 = t;
        double t2 = peer(t1 + 1000 + std::min(3000.0, q(rng)));
        double t3 = t2 + 30;
        double t4 = (t3 - off0) / (1 + drift) + 1000 + std::min(3000.0, q(rng));
        cs.add(uint64_t(t1), uint64_t(t2), uint64_t(t3), uint64_t(t4));
        t += 50000;
        if (i > 100) {
            double truth = peer(t) - t;
            worst = std::max(worst, std::fabs(cs.offset_at(uint64_t(t)) - truth));
        }
    }
    std::printf("  worst offset error after 5 s: %.1f us, drift est %.1f ppm (true 50), min rtt %lld us\n", worst,
                cs.drift_ppm(), (long long)cs.min_rtt());
    CHECK(worst < 150);
    CHECK(std::fabs(cs.drift_ppm() - 50) < 15);
}

// Bottleneck simulation: FIFO link with capacity C (bit/s) and 1.5 ms base delay. The host paces each frame at
// pacing_bps; the client reports the train.
struct LinkSim {
    double C;
    double busy_until = 0;  // when the link finishes the last queued bit (us)
    double base = 1500;
    double arrive(double depart_us, size_t bytes) {
        double start = std::max(depart_us, busy_until);
        busy_until = start + double(bytes) * 8 / C * 1e6;
        return busy_until + base;
    }
};

static void run_cc(SftCc& cc, LinkSim& link, double& t, int frames, Percentiles* qd, double* avg_rate) {
    const double fps = 120, interval = 1e6 / fps;
    double rate_sum = 0;
    for (int f = 0; f < frames; ++f) {
        double bytes = cc.target_kbps() * 1000.0 / 8 / fps;
        bytes = std::min(bytes, double(cc.max_frame_bytes()));
        int pkts = std::max(1, int(std::ceil(bytes / 1412)));
        double pace = double(cc.pacing_bps());
        double send = t;
        TrainReport tr;
        tr.frame_id = uint32_t(f);
        tr.pkts_rx = uint16_t(pkts);
        tr.pkts_sent = uint16_t(pkts);
        tr.bytes_rx = uint32_t(pkts * 1472);
        for (int p = 0; p < pkts; ++p) {
            double arr = link.arrive(send, 1500);
            if (p == 0) {
                tr.first_send = uint32_t(send);
                tr.first_rx = uint32_t(arr + 777777);  // arbitrary clock offset on the client
                if (qd) qd->add(arr - send - link.base - 1500 * 8 / link.C * 1e6);
            }
            tr.last_send = uint32_t(send);
            tr.last_rx = uint32_t(arr + 777777);
            send += 1500 * 8 / pace * 1e6;
        }
        cc.on_train(tr);
        rate_sum += cc.target_kbps();
        t += interval;
    }
    if (avg_rate) *avg_rate = rate_sum / frames;
}

TEST(cc_converges_and_keeps_queue_small) {
    CcConfig c;
    c.max_kbps = 400000;
    c.start_kbps = 20000;
    SftCc cc(c);
    LinkSim link{300e6};
    double t = 0;
    run_cc(cc, link, t, 600, nullptr, nullptr);  // 5 s warm-up
    Percentiles qd;
    double avg = 0;
    run_cc(cc, link, t, 600, &qd, &avg);
    std::printf("  300 Mbit/s link: rate avg %.1f Mbit/s, C_est %.1f Mbit/s, queue p50 %.0f us p95 %.0f us\n",
                avg / 1000, cc.capacity_kbps() / 1000, qd.pct(0.5), qd.pct(0.95));
    CHECK(avg > 0.30 * 300000 && avg < 0.50 * 300000);
    CHECK(qd.pct(0.95) < 1500);
    // Capacity drops to 100 Mbit/s: the rate must follow within 0.5 s.
    link.C = 100e6;
    Percentiles qd2;
    run_cc(cc, link, t, 60, &qd2, &avg);
    run_cc(cc, link, t, 240, &qd2, &avg);
    std::printf("  after drop to 100 Mbit/s: rate %u kbit/s, C_est %.1f Mbit/s, queue p95 %.0f us\n",
                cc.target_kbps(), cc.capacity_kbps() / 1000, qd2.pct(0.95));
    CHECK(cc.target_kbps() < 0.55 * 100000);
    CHECK(qd2.pct(0.95) < 5000);
}

TEST(cc_loss_without_delay_raises_fec_not_cut) {
    SftCc cc;
    LossReport l;
    cc.on_loss(l);
    double before = cc.target_kbps();
    for (int i = 1; i <= 10; ++i) {
        l.rx_total += 1000;
        l.lost_total += 20;  // 2 % random loss
        cc.on_loss(l);
        TrainReport t;
        t.frame_id = uint32_t(i);
        t.pkts_rx = 10;
        t.bytes_rx = 14000;
        t.first_send = uint32_t(i * 8333);
        t.last_send = t.first_send + 200;
        t.first_rx = t.first_send + 1000;
        t.last_rx = t.first_rx + 200;
        cc.on_train(t);
    }
    std::printf("  2 %% flat-delay loss: fec %.2f, rate %u -> %u kbit/s\n", cc.fec_ratio(), unsigned(before),
                cc.target_kbps());
    CHECK(cc.fec_ratio() > 0.08);
    CHECK(cc.target_kbps() >= before);
}

TEST(loss_tracker_reorder_is_not_loss) {
    LossTracker t;
    // Audio (AC_VO) overtakes 30 queued video packets (AC_VI): 1..10, 41..45, then 11..40 late.
    for (uint32_t s = 1; s <= 10; ++s) t.on_seq(s);
    for (uint32_t s = 41; s <= 45; ++s) t.on_seq(s);
    for (uint32_t s = 11; s <= 40; ++s) t.on_seq(s);
    t.finalize(t.highest + 1);
    CHECK(t.lost() == 0 && t.max_burst == 0 && t.reordered == 30);
    // Real loss: 46..49 never arrive (burst 4), 50..60 do; 70 lost alone.
    for (uint32_t s = 50; s <= 69; ++s) t.on_seq(s);
    for (uint32_t s = 71; s <= 80; ++s) t.on_seq(s);
    t.finalize(75);
    CHECK(t.lost() == 5 && t.max_burst == 4);
    // A packet arriving after its seq was finalized does not change the count.
    t.on_seq(47);
    CHECK(t.lost() == 5 && t.too_late == 1);
}

TEST(cc_ignores_shrinking_lost_total) {
    SftCc cc;
    LossReport l;
    l.rx_total = 1000;
    l.lost_total = 30;
    cc.on_loss(l);
    l.rx_total = 2000;
    l.lost_total = 0;  // old client: late reorders shrank the count
    cc.on_loss(l);
    l.rx_total = 3000;
    cc.on_loss(l);
    CHECK(cc.fec_ratio() < 0.06);
}
