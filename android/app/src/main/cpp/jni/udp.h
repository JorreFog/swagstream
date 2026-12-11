// Small UDP helpers (owner: android-app).
#pragma once
#include <netinet/in.h>

#include <cstdint>
#include <string>

namespace swag::android {

// Creates a UDP socket connect()ed to addr:port with DSCP (TOS = dscp << 2), SO_PRIORITY (WMM hint) and a large
// receive buffer. Returns fd or -1 (err set).
int udp_connect(const std::string& addr, int port, int dscp, int rcvbuf, std::string* err);
// recv with timeout (ms); returns bytes, 0 on timeout, -1 on error
long udp_recv_timeout(int fd, uint8_t* buf, size_t cap, int timeout_ms);

}  // namespace swag::android
