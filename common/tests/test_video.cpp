#include <chrono>
#include <cstring>
#include <random>

#include "swag/fec.h"
#include "swag/video.h"
#include "test.h"

using namespace swag;

static std::vector<uint8_t> rand_bytes(size_t n, uint32_t seed) {
    std::mt19937 r(seed);
    std::vector<uint8_t> v(n);
    for (auto& b : v) b = uint8_t(r());
    return v;
}

TEST(fec_recovers_any_k_of_n) {
    const int k = 10, m = 4, S = 100;
    std::vector<std::vector<uint8_t>> shards(k + m, std::vector<uint8_t>(S));
    const uint8_t* data[k];
    for (int i = 0; i < k; ++i) {
        shards[size_t(i)] = rand_bytes(S, uint32_t(i));
        data[i] = shards[size_t(i)].data();
    }
    for (int j = 0; j < m; ++j) fec::encode_parity(k, m, S, data, j, shards[size_t(k + j)].data());
    std::mt19937 rng(1);
    for (int trial = 0; trial < 200; ++trial) {
        std::vector<int> idx(k + m);
        for (int i = 0; i < k + m; ++i) idx[size_t(i)] = i;
        std::shuffle(idx.begin(), idx.end(), rng);
        std::vector<std::vector<uint8_t>> rx(k + m, std::vector<uint8_t>(S));
        uint8_t* sh[k + m];
        uint8_t* outs[k];
        for (int i = 0; i < k + m; ++i) sh[i] = nullptr;
        for (int i = 0; i < k; ++i) {  // keep a random k of the k + m
            int s = idx[size_t(i)];
            rx[size_t(s)] = shards[size_t(s)];
            sh[s] = rx[size_t(s)].data();
        }
        for (int i = 0; i < k; ++i) outs[i] = rx[size_t(i)].data();
        REQUIRE(fec::decode(k, m, S, sh, outs));
        for (int i = 0; i < k; ++i) CHECK(rx[size_t(i)] == shards[size_t(i)]);
    }
}

struct Harness {
    std::vector<std::pair<uint32_t, std::vector<uint8_t>>> frames;
    std::vector<FrameAck> acks;
    std::vector<TrainReport> trains;
    std::vector<std::vector<NackEntry>> nacks;
    std::vector<uint32_t> lost;
    VideoReassembler r;
    Harness()
        : r(VideoReassembler::Callbacks{
              nullptr,
              [this](const CompletedFrame& f) { frames.push_back({f.frame_id, {f.data, f.data + f.size}}); },
              [this](const FrameAck& a) { acks.push_back(a); },
              [this](const TrainReport& t) { trains.push_back(t); },
              [this](const std::vector<NackEntry>& n) { nacks.push_back(n); },
              [this](uint32_t f) { lost.push_back(f); }}) {}
};

static void feed(Harness& h, const PacketizedStripe& ps, uint64_t& now, const std::vector<bool>* drop = nullptr) {
    for (size_t i = 0; i < ps.count; ++i) {
        if (drop && (*drop)[i]) continue;
        OuterHeader oh;
        oh.send_ts = uint32_t(now);
        h.r.on_packet(oh, ps.payload(i), ps.payload_size, now);
        now += 10;
    }
}

TEST(packetize_reassemble_sizes) {
    VideoPacketizer p(1472);
    for (size_t n : {1ul, 100ul, 1411ul, 1412ul, 1413ul, 30000ul, 180000ul, 181000ul, 600000ul}) {
        Harness h;
        auto data = rand_bytes(n, uint32_t(n));
        StripeMeta m;
        m.frame_id = 1;
        PacketizedStripe ps;
        p.packetize(m, data.data(), n, ps);
        CHECK(ps.payload_size <= 1472 - kAeadOverhead);
        uint64_t now = 1000;
        feed(h, ps, now);
        REQUIRE(h.frames.size() == 1);
        CHECK(h.frames[0].second == data);
        CHECK(h.acks.size() == 1 && h.acks[0].newest_valid == 1);
    }
}

TEST(reassemble_with_loss_within_fec) {
    VideoPacketizer p(1472);
    p.policy().ratio = 0.2;
    std::mt19937 rng(7);
    int ok = 0;
    for (uint32_t f = 1; f <= 100; ++f) {
        Harness h;
        auto data = rand_bytes(40000, f);
        StripeMeta m;
        m.frame_id = f;
        PacketizedStripe ps;
        p.packetize(m, data.data(), data.size(), ps);
        // Drop exactly m shards of the (single) block: always recoverable.
        size_t k = ps.data_count, mm = ps.count - ps.data_count;
        std::vector<bool> drop(ps.count, false);
        std::vector<size_t> idx(ps.count);
        for (size_t i = 0; i < ps.count; ++i) idx[i] = i;
        std::shuffle(idx.begin(), idx.end(), rng);
        for (size_t i = 0; i < mm; ++i) drop[idx[i]] = true;
        (void)k;
        uint64_t now = 1000;
        feed(h, ps, now, &drop);
        if (h.frames.size() == 1 && h.frames[0].second == data) ++ok;
    }
    CHECK(ok == 100);
}

TEST(nack_repair_and_ref_validity) {
    VideoPacketizer p(1472);
    p.policy().ratio = 0.0;
    p.policy().min_parity = 0;
    Harness h;
    uint64_t now = 1000;
    // Frame 1: IDR, complete.
    auto d1 = rand_bytes(5000, 1);
    StripeMeta m1;
    m1.frame_id = 1;
    m1.vflags = vflags::kKeyframe;
    PacketizedStripe p1;
    p.packetize(m1, d1.data(), d1.size(), p1);
    feed(h, p1, now);
    REQUIRE(h.frames.size() == 1);
    // Frame 2 refs 1, one shard lost -> NACK after the timeout -> repaired.
    auto d2 = rand_bytes(5000, 2);
    StripeMeta m2;
    m2.frame_id = 2;
    m2.ref_delta = 1;
    PacketizedStripe p2;
    p.packetize(m2, d2.data(), d2.size(), p2);
    std::vector<bool> drop(p2.count, false);
    drop[1] = true;
    feed(h, p2, now, &drop);
    CHECK(h.frames.size() == 1);
    now += 2000;
    h.r.poll(now);
    REQUIRE(h.nacks.size() == 1);
    REQUIRE(h.nacks[0].size() == 1);
    CHECK(h.nacks[0][0].frame_id == 2 && h.nacks[0][0].missing == 2u);
    OuterHeader oh;
    h.r.on_packet(oh, p2.payload(1), p2.payload_size, now);
    REQUIRE(h.frames.size() == 2);
    CHECK(h.frames[1].second == d2);
    // Frame 3 refs 2 but is lost entirely; frame 4 refs 3 -> must never be delivered.
    auto d4 = rand_bytes(3000, 4);
    StripeMeta m4;
    m4.frame_id = 4;
    m4.ref_delta = 1;
    PacketizedStripe p4;
    p.packetize(m4, d4.data(), d4.size(), p4);
    feed(h, p4, now);
    CHECK(h.frames.size() == 2);
    // Frame 5 refs 2 (ACK-based reference selection after the host saw no ACK for 3) -> delivered.
    auto d5 = rand_bytes(3000, 5);
    StripeMeta m5;
    m5.frame_id = 5;
    m5.ref_delta = 3;
    PacketizedStripe p5;
    p.packetize(m5, d5.data(), d5.size(), p5);
    feed(h, p5, now);
    REQUIRE(h.frames.size() == 3);
    CHECK(h.frames[2].first == 5);
    CHECK(h.acks.back().newest_valid == 5);
    // bitmap: bit0 = frame 4 (invalid), bit1 = 3 (invalid), bit2 = 2 (valid), bit3 = 1 (valid)
    CHECK(h.acks.back().valid_bitmap == 0b1100u);
    now += 50000;
    h.r.poll(now);
    CHECK(!h.lost.empty());  // frame 4 declared lost (stale)
}

TEST(multi_stripe_frame) {
    VideoPacketizer p(1472);
    Harness h;
    uint64_t now = 0;
    std::vector<uint8_t> all;
    std::vector<PacketizedStripe> ps(4);
    for (int s = 0; s < 4; ++s) {
        auto d = rand_bytes(7000 + size_t(s) * 1000, uint32_t(s));
        all.insert(all.end(), d.begin(), d.end());
        StripeMeta m;
        m.frame_id = 10;
        m.stripe_id = uint8_t(s);
        m.stripe_count = 4;
        if (s == 3) m.vflags = vflags::kLastStripe;
        p.packetize(m, d.data(), d.size(), ps[size_t(s)]);
    }
    for (int s : {2, 0, 3, 1}) feed(h, ps[size_t(s)], now);  // stripes may arrive in any order
    REQUIRE(h.frames.size() == 1);
    CHECK(h.frames[0].second == all);
}

TEST(fec_and_packetize_throughput) {
    VideoPacketizer p(1472);
    p.policy().ratio = 0.1;
    auto data = rand_bytes(26000, 3);  // one of 4 stripes of a 100 Mbit/s 1080p120 frame
    PacketizedStripe ps;
    StripeMeta m;
    const int N = 4000;
    auto t0 = std::chrono::steady_clock::now();
    for (int i = 0; i < N; ++i) {
        m.frame_id = uint32_t(i);
        p.packetize(m, data.data(), data.size(), ps);
    }
    double us = std::chrono::duration<double, std::micro>(std::chrono::steady_clock::now() - t0).count() / N;
    std::printf("  packetize 26 KB stripe, %zu data + %zu parity: %.1f us\n", ps.data_count, ps.count - ps.data_count,
                us);
    // Reassembly with 2 data shards lost per stripe (FEC decode path).
    t0 = std::chrono::steady_clock::now();
    int done = 0;
    for (int i = 0; i < 1000; ++i) {
        Harness h;
        std::vector<bool> drop(ps.count, false);
        drop[0] = drop[5] = true;
        uint64_t now = 0;
        feed(h, ps, now, &drop);
        done += int(h.frames.size());
    }
    double us2 = std::chrono::duration<double, std::micro>(std::chrono::steady_clock::now() - t0).count() / 1000;
    std::printf("  reassemble + FEC-recover 2 shards of that stripe: %.1f us\n", us2);
    CHECK(done == 1000);
}

TEST(open_stripe_count_subframe) {
    // Sub-frame readback: the host does not know the slice count until the last slice (stripe_count = 0).
    VideoPacketizer p(1472);
    Harness h;
    uint64_t now = 0;
    std::vector<uint8_t> all;
    std::vector<PacketizedStripe> ps(3);
    for (int s = 0; s < 3; ++s) {
        auto d = rand_bytes(3000 + size_t(s) * 500, uint32_t(10 + s));
        all.insert(all.end(), d.begin(), d.end());
        StripeMeta m;
        m.frame_id = 3;
        m.stripe_id = uint8_t(s);
        m.stripe_count = 0;
        if (s == 2) m.vflags = vflags::kLastStripe;
        p.packetize(m, d.data(), d.size(), ps[size_t(s)]);
    }
    feed(h, ps[0], now);
    feed(h, ps[2], now);  // last arrives before the middle one
    CHECK(h.frames.empty());
    feed(h, ps[1], now);
    REQUIRE(h.frames.size() == 1);
    CHECK(h.frames[0].second == all);
}
