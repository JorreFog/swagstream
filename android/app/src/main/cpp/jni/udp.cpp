#include "udp.h"

#include <android/log.h>
#include <arpa/inet.h>
#include <netdb.h>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>

#include <cerrno>
#include <cstring>

#define LOG_TAG "swagudp"
#define LOGI(...) __android_log_print(ANDROID_LOG_INFO, LOG_TAG, __VA_ARGS__)

namespace swag::android {

int udp_connect(const std::string& addr, int port, int dscp, int rcvbuf, std::string* err) {
    addrinfo hints{};
    hints.ai_family = AF_INET;
    hints.ai_socktype = SOCK_DGRAM;
    addrinfo* res = nullptr;
    const std::string ps = std::to_string(port);
    if (int r = getaddrinfo(addr.c_str(), ps.c_str(), &hints, &res); r != 0 || !res) {
        if (err) *err = std::string("resolve ") + addr + ": " + gai_strerror(r);
        return -1;
    }
    int fd = socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC, 0);
    if (fd < 0) {
        if (err) *err = std::string("socket: ") + strerror(errno);
        freeaddrinfo(res);
        return -1;
    }
    int tos = dscp << 2;
    setsockopt(fd, IPPROTO_IP, IP_TOS, &tos, sizeof tos);
    int prio = dscp >= 46 ? 6 : 5;   // skb priority -> WMM AC_VO / AC_VI on most Wi-Fi drivers
    setsockopt(fd, SOL_SOCKET, SO_PRIORITY, &prio, sizeof prio);
    if (rcvbuf > 0) setsockopt(fd, SOL_SOCKET, SO_RCVBUF, &rcvbuf, sizeof rcvbuf);
    int got = 0;
    socklen_t gl = sizeof got;
    getsockopt(fd, SOL_SOCKET, SO_RCVBUF, &got, &gl);
    int got_tos = 0;
    gl = sizeof got_tos;
    getsockopt(fd, IPPROTO_IP, IP_TOS, &got_tos, &gl);
    if (connect(fd, res->ai_addr, res->ai_addrlen) != 0) {
        if (err) *err = std::string("connect: ") + strerror(errno);
        close(fd);
        freeaddrinfo(res);
        return -1;
    }
    freeaddrinfo(res);
    LOGI("udp %s:%d fd %d tos 0x%02x rcvbuf %d", addr.c_str(), port, fd, got_tos, got);
    return fd;
}

long udp_recv_timeout(int fd, uint8_t* buf, size_t cap, int timeout_ms) {
    pollfd p{fd, POLLIN, 0};
    int r = poll(&p, 1, timeout_ms);
    if (r <= 0) return r == 0 ? 0 : -1;
    long n = recv(fd, buf, cap, 0);
    return n < 0 ? (errno == EAGAIN ? 0 : -1) : n;
}

}  // namespace swag::android
