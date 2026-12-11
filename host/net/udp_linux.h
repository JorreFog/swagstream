// Linux UDP socket for the host: recvmmsg batching, UDP GSO (UDP_SEGMENT) for runs of equal-size packets,
// per-packet DSCP (IP_TOS cmsg), user-space pacing (fq/EDT is used when the egress qdisc is fq).
#pragma once
#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

#include "swag/net.h"

namespace swag::host {

struct RecvBatch {
    static constexpr int kMax = 64;
    static constexpr size_t kBuf = 2048;
    uint8_t data[kMax][kBuf];
    size_t len[kMax];
    SockAddr from[kMax];
    int count = 0;
};

struct NetCaps {
    bool gso = false;
    bool txtime = false;  // SO_TXTIME accepted (only meaningful with an fq/etf qdisc)
    std::string qdisc;    // egress qdisc of the default route interface
};

class LinuxUdp {
public:
    // Binds 0.0.0.0:port (IPv4). DSCP default for unmarked packets = CS6.
    bool open(uint16_t port, std::string* err);
    ~LinuxUdp();
    int fd() const { return fd_; }
    // Waits up to timeout_ms for packets and reads up to kMax of them.
    int recv(RecvBatch& b, int timeout_ms);
    // Sends `count` equal-size packets (stride bytes apart in buf, each `size` long) to `to` with one GSO
    // sendmsg when possible. Returns packets sent.
    int send_run(const uint8_t* buf, size_t stride, size_t size, int count, const SockAddr& to, int dscp);
    bool send(const uint8_t* p, size_t n, const SockAddr& to, int dscp);
    const NetCaps& caps() const { return caps_; }
    uint64_t send_errors() const { return send_errors_; }

private:
    int fd_ = -1;
    NetCaps caps_;
    uint64_t send_errors_ = 0;
    std::vector<uint8_t> gso_buf_;
};

// Busy-wait/sleep hybrid until CLOCK_MONOTONIC reaches t_ns (sub-10 µs precision).
void wait_until_ns(uint64_t t_ns);
// Best effort: SCHED_FIFO at `prio` for the calling thread (needs CAP_SYS_NICE or rtkit), else nice -10, else
// nothing. Returns a short description of what took effect.
std::string set_thread_realtime(int prio);
// Egress qdisc of the interface carrying the default route ("fq_codel", "fq", ...).
std::string default_route_qdisc();

}  // namespace swag::host
