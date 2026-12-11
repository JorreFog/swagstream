// PIN pairing (PROTOCOL.md §4) on top of common/'s CPace. Owner: android-app.
#pragma once
#include <cstdint>
#include <string>

namespace swag::android {

class Pairing {
public:
    // Sends PAIR_START (retransmit every 500 ms) and waits up to 5 s for PAIR_CHALLENGE.
    static Pairing* start(const std::string& addr, int port, const uint8_t client_id[16], const std::string& name,
                          std::string* err);
    virtual ~Pairing() = default;
    // "ok:<host_id hex>:<pair_key hex>" or "err:<reason>"
    virtual std::string finish(const std::string& pin) = 0;
};

}  // namespace swag::android
