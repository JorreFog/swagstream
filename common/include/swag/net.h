// Small UDP socket interface. The core never calls OS socket APIs directly; the POSIX implementation
// (common/src/platform/posix_udp.cpp) works on Linux and Android. The host adds GSO/pacing in host/net/.
#pragma once
#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>

namespace swag {

struct SockAddr {
    uint8_t storage[128] = {};
    uint32_t len = 0;
    std::string to_string() const;
    uint16_t port() const;
    bool operator==(const SockAddr& o) const;
    bool operator!=(const SockAddr& o) const { return !(*this == o); }
    static bool parse(const std::string& host, uint16_t port, SockAddr& out);  // numeric or DNS name
    static SockAddr ipv4_broadcast(uint16_t port);
};

class UdpSocket {
public:
    virtual ~UdpSocket() = default;
    virtual bool send_to(const uint8_t* p, size_t n, const SockAddr& to) = 0;
    // Waits up to timeout_ms (-1 = forever, 0 = poll). Returns bytes, 0 on timeout, -1 on error.
    virtual long recv_from(uint8_t* p, size_t cap, SockAddr& from, int timeout_ms) = 0;
    virtual int fd() const = 0;
};

struct UdpOptions {
    uint16_t bind_port = 0;      // 0 = ephemeral
    bool ipv6 = false;           // dual-stack v6 socket
    int dscp = -1;               // -1 = leave default
    int rcvbuf = 4 << 20;
    int sndbuf = 4 << 20;
    bool broadcast = false;
    bool reuse_addr = false;
};

std::unique_ptr<UdpSocket> make_posix_udp(const UdpOptions& o, std::string* err = nullptr);
bool set_dscp(int fd, int dscp, bool ipv6);

}  // namespace swag
