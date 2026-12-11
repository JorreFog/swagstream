// swag-netem: user-space UDP impairment proxy (no tc/root). Client -> :LISTEN -> proxy -> HOST:PORT and back.
// Downlink (host -> client): rate limit with a FIFO queue (drop-tail at --queue-ms), Gilbert-Elliott bursty
// loss, base delay + in-order jitter. Uplink: same delay/jitter and random loss.
//   swag-netem --listen 9910 --to 127.0.0.1:9900 [--loss 0.01] [--burst 1] [--delay-ms 1.5] [--jitter-ms 0.5]
//              [--rate-mbps 0] [--queue-ms 20] [--seed N] [--gap-every-s S --gap-ms M]
//   --gap-every-s/--gap-ms: every S seconds hold all downlink packets for M ms, then release them as one burst
//   (a Wi-Fi stall: nothing is lost, everything arrives late and back-to-back).
#include <poll.h>

#include <cstdio>
#include <cstring>
#include <queue>
#include <random>
#include <string>
#include <vector>

#include "swag/clock.h"
#include "swag/net.h"

using namespace swag;

struct Pkt {
    uint64_t t;
    uint64_t order;
    bool down;  // host -> client
    std::vector<uint8_t> data;
    bool operator>(const Pkt& o) const { return t != o.t ? t > o.t : order > o.order; }
};

int main(int argc, char** argv) {
    uint16_t listen = 9910;
    std::string to = "127.0.0.1:9900";
    double gap_every_s = 0, gap_ms = 0;
    double loss = 0, burst = 1, delay_ms = 1.5, jitter_ms = 0, rate_mbps = 0, queue_ms = 20;
    unsigned seed = 1;
    for (int i = 1; i + 1 < argc; i += 2) {
        std::string a = argv[i];
        std::string v = argv[i + 1];
        if (a == "--listen") listen = uint16_t(std::stoi(v));
        else if (a == "--to") to = v;
        else if (a == "--loss") loss = std::stod(v);
        else if (a == "--burst") burst = std::max(1.0, std::stod(v));
        else if (a == "--delay-ms") delay_ms = std::stod(v);
        else if (a == "--jitter-ms") jitter_ms = std::stod(v);
        else if (a == "--rate-mbps") rate_mbps = std::stod(v);
        else if (a == "--queue-ms") queue_ms = std::stod(v);
        else if (a == "--seed") seed = unsigned(std::stoul(v));
        else if (a == "--gap-every-s") gap_every_s = std::stod(v);
        else if (a == "--gap-ms") gap_ms = std::stod(v);
    }
    auto c = to.rfind(':');
    SockAddr host;
    if (c == std::string::npos || !SockAddr::parse(to.substr(0, c), uint16_t(std::stoi(to.substr(c + 1))), host)) {
        std::fprintf(stderr, "bad --to\n");
        return 2;
    }
    UdpOptions lo;
    lo.bind_port = listen;
    lo.reuse_addr = true;
    auto front = make_posix_udp(lo);
    auto back = make_posix_udp(UdpOptions{});
    if (!front || !back) {
        std::fprintf(stderr, "socket setup failed\n");
        return 1;
    }
    std::mt19937_64 rng(seed);
    std::uniform_real_distribution<double> U(0, 1);
    std::priority_queue<Pkt, std::vector<Pkt>, std::greater<Pkt>> q;
    SockAddr client;
    bool have_client = false;
    bool bad = false;
    uint64_t order = 0, last_down_t = 0, link_busy = 0, last_arrival_down = 0, last_arrival_up = 0;
    uint64_t stats_t = now_us(), n_down = 0, d_down = 0, q_down = 0, n_up = 0, d_up = 0;
    const double p_gb = 1.0 / burst, p_bg = loss / (burst * (1 - loss) + 1e-12);
    std::fprintf(stderr, "swag-netem :%u -> %s loss %.3f burst %.1f delay %.2f ms jitter %.2f ms rate %.0f Mbit/s\n",
                 listen, to.c_str(), loss, burst, delay_ms, jitter_ms, rate_mbps);
    uint8_t buf[65536];
    const uint64_t start_us = now_us();
    uint64_t next_gap = gap_every_s > 0 ? start_us + uint64_t(gap_every_s * 1e6) : UINT64_MAX, gap_end = 0, n_gaps = 0;
    for (;;) {
        uint64_t now = now_us();
        int timeout = 5;
        if (!q.empty()) timeout = q.top().t > now ? int((q.top().t - now) / 1000) : 0;
        pollfd pf[2] = {{front->fd(), POLLIN, 0}, {back->fd(), POLLIN, 0}};
        if (timeout > 0) poll(pf, 2, std::min(timeout, 5));
        now = now_us();
        SockAddr from;
        long n;
        while ((n = front->recv_from(buf, sizeof buf, from, 0)) > 0) {  // uplink
            client = from;
            have_client = true;
            ++n_up;
            if (U(rng) < loss) {
                ++d_up;
                continue;
            }
            uint64_t t = now + uint64_t(delay_ms * 1000 + U(rng) * jitter_ms * 1000);
            t = std::max(t, last_arrival_up);
            last_arrival_up = t;
            q.push({t, ++order, false, std::vector<uint8_t>(buf, buf + n)});
        }
        while ((n = back->recv_from(buf, sizeof buf, from, 0)) > 0) {  // downlink
            ++n_down;
            if (now - last_down_t > 1000) bad = false;  // bursts are episodes in time
            last_down_t = now;
            bad = bad ? U(rng) > p_gb : U(rng) < p_bg;
            if (bad) {
                ++d_down;
                continue;
            }
            uint64_t ready = now;
            if (rate_mbps > 0) {
                uint64_t start = std::max(now, link_busy);
                if (start - now > uint64_t(queue_ms * 1000)) {  // drop-tail
                    ++q_down;
                    continue;
                }
                link_busy = start + uint64_t(double(n + 28) * 8 / rate_mbps);
                ready = link_busy;
            }
            uint64_t t = ready + uint64_t(delay_ms * 1000 + U(rng) * jitter_ms * 1000);
            if (now >= next_gap) {  // start a stall: everything until gap_end leaves at gap_end, in order
                gap_end = now + uint64_t(gap_ms * 1000);
                next_gap += uint64_t(gap_every_s * 1e6);
                std::fprintf(stderr, "swag-netem: gap %lu: holding downlink %.0f ms\n", (unsigned long)++n_gaps, gap_ms);
            }
            if (now < gap_end) t = std::max(t, gap_end);
            t = std::max(t, last_arrival_down);
            last_arrival_down = t;
            q.push({t, ++order, true, std::vector<uint8_t>(buf, buf + n)});
        }
        now = now_us();
        while (!q.empty() && q.top().t <= now) {
            const Pkt& p = q.top();
            if (p.down) {
                if (have_client) front->send_to(p.data.data(), p.data.size(), client);
            } else {
                back->send_to(p.data.data(), p.data.size(), host);
            }
            q.pop();
        }
        if (now - stats_t > 5'000'000) {
            std::fprintf(stderr, "swag-netem: down %lu pkts, %lu lost, %lu queue-dropped | up %lu pkts, %lu lost\n",
                         (unsigned long)n_down, (unsigned long)d_down, (unsigned long)q_down, (unsigned long)n_up,
                         (unsigned long)d_up);
            stats_t = now;
        }
    }
}
