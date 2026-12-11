#include "udp_linux.h"

#include <arpa/inet.h>
#include <errno.h>
#include <linux/net_tstamp.h>
#include <net/if.h>
#include <netinet/in.h>
#include <netinet/udp.h>
#include <poll.h>
#include <pthread.h>
#include <sched.h>
#include <sys/resource.h>
#include <sys/syscall.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>

#include <cstdio>
#include <cstring>
#include <fstream>

#include "swag/clock.h"
#include "swag/protocol.h"

#ifndef UDP_SEGMENT
#define UDP_SEGMENT 103
#endif
#ifndef SO_TXTIME
#define SO_TXTIME 61
#endif

namespace swag::host {

std::string default_route_qdisc() {
    // /proc/net/route: Iface Destination ... ; default route has Destination 00000000
    std::ifstream f("/proc/net/route");
    std::string line, iface;
    std::getline(f, line);
    while (std::getline(f, line)) {
        char name[64];
        unsigned dest = 1;
        if (sscanf(line.c_str(), "%63s %x", name, &dest) == 2 && dest == 0) {
            iface = name;
            break;
        }
    }
    if (iface.empty()) return "";
    FILE* p = popen(("tc qdisc show dev " + iface + " root 2>/dev/null").c_str(), "r");
    if (!p) return "";
    char buf[256] = {0};
    std::string out;
    if (fgets(buf, sizeof buf, p)) out = buf;
    pclose(p);
    // "qdisc fq_codel 0: dev enp14s0 root ..."
    char kind[64] = {0};
    if (sscanf(out.c_str(), "qdisc %63s", kind) == 1) return iface + ":" + kind;
    return iface + ":?";
}

void wait_until_ns(uint64_t t) {
    for (;;) {
        uint64_t now = now_ns();
        if (now >= t) return;
        uint64_t d = t - now;
        if (d > 200000) {  // > 200 µs: sleep most of it
            timespec ts{0, long(d - 100000)};
            nanosleep(&ts, nullptr);
        } else if (d > 20000) {
            sched_yield();
        }
        // else spin
    }
}

std::string set_thread_realtime(int prio) {
    sched_param sp{};
    sp.sched_priority = prio;
    if (pthread_setschedparam(pthread_self(), SCHED_FIFO, &sp) == 0) return "SCHED_FIFO " + std::to_string(prio);
    if (setpriority(PRIO_PROCESS, pid_t(syscall(SYS_gettid)), -10) == 0) return "nice -10 (SCHED_FIFO refused)";
    return "normal (SCHED_FIFO and nice refused: no CAP_SYS_NICE)";
}

bool LinuxUdp::open(uint16_t port, std::string* err) {
    fd_ = socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC | SOCK_NONBLOCK, 0);
    if (fd_ < 0) {
        if (err) *err = std::string("socket: ") + strerror(errno);
        return false;
    }
    int one = 1;
    setsockopt(fd_, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);
    int buf = 8 << 20;
    setsockopt(fd_, SOL_SOCKET, SO_RCVBUF, &buf, sizeof buf);
    setsockopt(fd_, SOL_SOCKET, SO_SNDBUF, &buf, sizeof buf);
    int tos = swag::dscp::kControl << 2;
    setsockopt(fd_, IPPROTO_IP, IP_TOS, &tos, sizeof tos);
    sockaddr_in a{};
    a.sin_family = AF_INET;
    a.sin_port = htons(port);
    a.sin_addr.s_addr = htonl(INADDR_ANY);
    if (bind(fd_, reinterpret_cast<sockaddr*>(&a), sizeof a) != 0) {
        if (err) *err = "bind :" + std::to_string(port) + ": " + strerror(errno);
        close(fd_);
        fd_ = -1;
        return false;
    }
    int seg = 1400;
    caps_.gso = setsockopt(fd_, SOL_UDP, UDP_SEGMENT, &seg, sizeof seg) == 0;
    if (caps_.gso) {
        int zero = 0;
        setsockopt(fd_, SOL_UDP, UDP_SEGMENT, &zero, sizeof zero);  // per-call via cmsg instead
    }
    sock_txtime tt{};
    tt.clockid = CLOCK_MONOTONIC;
    tt.flags = 0;
    caps_.txtime = setsockopt(fd_, SOL_SOCKET, SO_TXTIME, &tt, sizeof tt) == 0;
    caps_.qdisc = default_route_qdisc();
    return true;
}

LinuxUdp::~LinuxUdp() {
    if (fd_ >= 0) close(fd_);
}

int LinuxUdp::recv(RecvBatch& b, int timeout_ms) {
    b.count = 0;
    if (timeout_ms != 0) {
        pollfd pf{fd_, POLLIN, 0};
        int r = poll(&pf, 1, timeout_ms);
        if (r <= 0) return 0;
    }
    mmsghdr msgs[RecvBatch::kMax];
    iovec iov[RecvBatch::kMax];
    for (int i = 0; i < RecvBatch::kMax; ++i) {
        iov[i] = {b.data[i], RecvBatch::kBuf};
        msgs[i] = {};
        msgs[i].msg_hdr.msg_iov = &iov[i];
        msgs[i].msg_hdr.msg_iovlen = 1;
        msgs[i].msg_hdr.msg_name = b.from[i].storage;
        msgs[i].msg_hdr.msg_namelen = sizeof b.from[i].storage;
    }
    int n = recvmmsg(fd_, msgs, RecvBatch::kMax, MSG_DONTWAIT, nullptr);
    if (n <= 0) return 0;
    for (int i = 0; i < n; ++i) {
        b.len[i] = msgs[i].msg_len;
        b.from[i].len = msgs[i].msg_hdr.msg_namelen;
    }
    b.count = n;
    return n;
}

static void add_tos(msghdr& m, char* cbuf, size_t& used, int dscp) {
    cmsghdr* c = reinterpret_cast<cmsghdr*>(cbuf + used);
    c->cmsg_level = IPPROTO_IP;
    c->cmsg_type = IP_TOS;
    c->cmsg_len = CMSG_LEN(sizeof(int));
    int tos = dscp << 2;
    std::memcpy(CMSG_DATA(c), &tos, sizeof tos);
    used += CMSG_SPACE(sizeof(int));
    (void)m;
}

bool LinuxUdp::send(const uint8_t* p, size_t n, const SockAddr& to, int dscp) {
    iovec iov{const_cast<uint8_t*>(p), n};
    alignas(cmsghdr) char cbuf[CMSG_SPACE(sizeof(int)) * 2];
    size_t used = 0;
    msghdr m{};
    m.msg_name = const_cast<uint8_t*>(to.storage);
    m.msg_namelen = to.len;
    m.msg_iov = &iov;
    m.msg_iovlen = 1;
    if (dscp >= 0) add_tos(m, cbuf, used, dscp);
    m.msg_control = used ? cbuf : nullptr;
    m.msg_controllen = used;
    for (int tries = 0; tries < 1000; ++tries) {
        if (sendmsg(fd_, &m, 0) >= 0) return true;
        if (errno == EAGAIN || errno == ENOBUFS) {
            pollfd pf{fd_, POLLOUT, 0};
            poll(&pf, 1, 1);
            continue;
        }
        if (errno == EINTR) continue;
        break;
    }
    ++send_errors_;
    return false;
}

int LinuxUdp::send_run(const uint8_t* buf, size_t stride, size_t size, int count, const SockAddr& to, int dscp) {
    if (count <= 0) return 0;
    if (!caps_.gso || count == 1) {
        int sent = 0;
        for (int i = 0; i < count; ++i) sent += send(buf + size_t(i) * stride, size, to, dscp) ? 1 : 0;
        return sent;
    }
    int sent = 0;
    while (sent < count) {
        int n = std::min(count - sent, 64);
        if (size_t(n) * size > 65000) n = int(65000 / size);
        const uint8_t* base = buf + size_t(sent) * stride;
        iovec iov[64];
        int iovn = 1;
        if (stride == size) {
            iov[0] = {const_cast<uint8_t*>(base), size_t(n) * size};
        } else {
            iovn = n;
            for (int i = 0; i < n; ++i) iov[i] = {const_cast<uint8_t*>(base + size_t(i) * stride), size};
        }
        alignas(cmsghdr) char cbuf[CMSG_SPACE(sizeof(uint16_t)) + CMSG_SPACE(sizeof(int))];
        std::memset(cbuf, 0, sizeof cbuf);
        msghdr m{};
        m.msg_name = const_cast<uint8_t*>(to.storage);
        m.msg_namelen = to.len;
        m.msg_iov = iov;
        m.msg_iovlen = size_t(iovn);
        size_t used = 0;
        cmsghdr* c = reinterpret_cast<cmsghdr*>(cbuf);
        c->cmsg_level = SOL_UDP;
        c->cmsg_type = UDP_SEGMENT;
        c->cmsg_len = CMSG_LEN(sizeof(uint16_t));
        uint16_t seg = uint16_t(size);
        std::memcpy(CMSG_DATA(c), &seg, sizeof seg);
        used += CMSG_SPACE(sizeof(uint16_t));
        if (dscp >= 0) add_tos(m, cbuf, used, dscp);
        m.msg_control = cbuf;
        m.msg_controllen = used;
        bool ok = false;
        for (int tries = 0; tries < 1000; ++tries) {
            if (sendmsg(fd_, &m, 0) >= 0) {
                ok = true;
                break;
            }
            if (errno == EAGAIN || errno == ENOBUFS) {
                pollfd pf{fd_, POLLOUT, 0};
                poll(&pf, 1, 1);
                continue;
            }
            if (errno == EINTR) continue;
            if (errno == EIO || errno == EINVAL) {  // GSO not usable on this path: fall back
                caps_.gso = false;
                return sent + send_run(base, stride, size, count - sent, to, dscp);
            }
            break;
        }
        if (!ok) {
            ++send_errors_;
            return sent;
        }
        sent += n;
    }
    return sent;
}

}  // namespace swag::host
