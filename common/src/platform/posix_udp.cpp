#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <netdb.h>
#include <netinet/in.h>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>

#include <cstring>

#include "swag/net.h"

namespace swag {

std::string SockAddr::to_string() const {
    char buf[INET6_ADDRSTRLEN + 16] = {0};
    auto* sa = reinterpret_cast<const sockaddr*>(storage);
    if (sa->sa_family == AF_INET) {
        auto* s4 = reinterpret_cast<const sockaddr_in*>(storage);
        inet_ntop(AF_INET, &s4->sin_addr, buf, sizeof buf);
        return std::string(buf) + ":" + std::to_string(ntohs(s4->sin_port));
    }
    if (sa->sa_family == AF_INET6) {
        auto* s6 = reinterpret_cast<const sockaddr_in6*>(storage);
        inet_ntop(AF_INET6, &s6->sin6_addr, buf, sizeof buf);
        return "[" + std::string(buf) + "]:" + std::to_string(ntohs(s6->sin6_port));
    }
    return "?";
}

uint16_t SockAddr::port() const {
    auto* sa = reinterpret_cast<const sockaddr*>(storage);
    if (sa->sa_family == AF_INET) return ntohs(reinterpret_cast<const sockaddr_in*>(storage)->sin_port);
    if (sa->sa_family == AF_INET6) return ntohs(reinterpret_cast<const sockaddr_in6*>(storage)->sin6_port);
    return 0;
}

bool SockAddr::operator==(const SockAddr& o) const { return len == o.len && std::memcmp(storage, o.storage, len) == 0; }

bool SockAddr::parse(const std::string& host, uint16_t port, SockAddr& out) {
    addrinfo hints{};
    hints.ai_family = AF_UNSPEC;
    hints.ai_socktype = SOCK_DGRAM;
    addrinfo* res = nullptr;
    std::string ps = std::to_string(port);
    if (getaddrinfo(host.c_str(), ps.c_str(), &hints, &res) != 0 || !res) return false;
    // Prefer IPv4.
    addrinfo* pick = res;
    for (auto* a = res; a; a = a->ai_next)
        if (a->ai_family == AF_INET) { pick = a; break; }
    out = SockAddr{};
    std::memcpy(out.storage, pick->ai_addr, pick->ai_addrlen);
    out.len = uint32_t(pick->ai_addrlen);
    freeaddrinfo(res);
    return true;
}

SockAddr SockAddr::ipv4_broadcast(uint16_t port) {
    SockAddr a;
    auto* s4 = reinterpret_cast<sockaddr_in*>(a.storage);
    s4->sin_family = AF_INET;
    s4->sin_port = htons(port);
    s4->sin_addr.s_addr = htonl(INADDR_BROADCAST);
    a.len = sizeof(sockaddr_in);
    return a;
}

bool set_dscp(int fd, int dscp, bool ipv6) {
    int tos = dscp << 2;
    bool ok = setsockopt(fd, IPPROTO_IP, IP_TOS, &tos, sizeof tos) == 0;
    if (ipv6) ok = setsockopt(fd, IPPROTO_IPV6, IPV6_TCLASS, &tos, sizeof tos) == 0 && ok;
    return ok;
}

namespace {
class PosixUdp final : public UdpSocket {
public:
    explicit PosixUdp(int fd) : fd_(fd) {}
    ~PosixUdp() override { if (fd_ >= 0) close(fd_); }
    bool send_to(const uint8_t* p, size_t n, const SockAddr& to) override {
        for (;;) {
            ssize_t r = sendto(fd_, p, n, 0, reinterpret_cast<const sockaddr*>(to.storage), to.len);
            if (r >= 0) return true;
            if (errno == EINTR) continue;
            if (errno == EAGAIN || errno == EWOULDBLOCK || errno == ENOBUFS) {
                pollfd pf{fd_, POLLOUT, 0};
                poll(&pf, 1, 5);
                continue;
            }
            return false;
        }
    }
    long recv_from(uint8_t* p, size_t cap, SockAddr& from, int timeout_ms) override {
        if (timeout_ms != 0) {
            pollfd pf{fd_, POLLIN, 0};
            int r = poll(&pf, 1, timeout_ms);
            if (r == 0) return 0;
            if (r < 0) return errno == EINTR ? 0 : -1;
        }
        socklen_t sl = sizeof from.storage;
        ssize_t r = recvfrom(fd_, p, cap, MSG_DONTWAIT, reinterpret_cast<sockaddr*>(from.storage), &sl);
        if (r < 0) return (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR) ? 0 : -1;
        from.len = sl;
        return long(r);
    }
    int fd() const override { return fd_; }

private:
    int fd_;
};
}  // namespace

std::unique_ptr<UdpSocket> make_posix_udp(const UdpOptions& o, std::string* err) {
    int fam = o.ipv6 ? AF_INET6 : AF_INET;
    int fd = socket(fam, SOCK_DGRAM | SOCK_CLOEXEC, 0);
    if (fd < 0) {
        if (err) *err = std::string("socket: ") + strerror(errno);
        return nullptr;
    }
    int one = 1;
    if (o.reuse_addr) setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);
    if (o.broadcast) setsockopt(fd, SOL_SOCKET, SO_BROADCAST, &one, sizeof one);
    if (o.rcvbuf > 0) setsockopt(fd, SOL_SOCKET, SO_RCVBUF, &o.rcvbuf, sizeof o.rcvbuf);
    if (o.sndbuf > 0) setsockopt(fd, SOL_SOCKET, SO_SNDBUF, &o.sndbuf, sizeof o.sndbuf);
    if (o.dscp >= 0) set_dscp(fd, o.dscp, o.ipv6);
    if (o.ipv6) {
        int zero = 0;
        setsockopt(fd, IPPROTO_IPV6, IPV6_V6ONLY, &zero, sizeof zero);
        sockaddr_in6 a{};
        a.sin6_family = AF_INET6;
        a.sin6_port = htons(o.bind_port);
        a.sin6_addr = in6addr_any;
        if (bind(fd, reinterpret_cast<sockaddr*>(&a), sizeof a) != 0) goto fail;
    } else {
        sockaddr_in a{};
        a.sin_family = AF_INET;
        a.sin_port = htons(o.bind_port);
        a.sin_addr.s_addr = htonl(INADDR_ANY);
        if (bind(fd, reinterpret_cast<sockaddr*>(&a), sizeof a) != 0) goto fail;
    }
    return std::make_unique<PosixUdp>(fd);
fail:
    if (err) *err = std::string("bind: ") + strerror(errno);
    close(fd);
    return nullptr;
}

}  // namespace swag
