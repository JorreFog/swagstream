// Reliable/unreliable control message channel over CONTROL packets (PROTOCOL.md §7.1).
#pragma once
#include <cstdint>
#include <deque>
#include <functional>
#include <map>
#include <set>
#include <vector>

#include "swag/protocol.h"

namespace swag {

class ControlChannel {
public:
    // Queue a message. Reliable ones are retransmitted until acknowledged.
    void queue(MsgType t, std::vector<uint8_t> body, bool reliable);
    // Feed received messages. Returns those that should be processed (reliable duplicates removed, CTRL_ACKs
    // consumed). Pending acks for received reliable messages are queued automatically.
    std::vector<ControlMsg> on_receive(std::vector<ControlMsg>&& msgs);
    // Builds the next CONTROL payload(s) to send now (new messages, due retransmits, pending acks), each at most
    // max_payload bytes. Empty if nothing to send.
    std::vector<std::vector<uint8_t>> collect(uint64_t now_us, size_t max_payload);
    void set_rtt_us(double srtt) { srtt_ = srtt; }
    bool failed() const { return failed_; }
    size_t pending_reliable() const { return pending_.size(); }
    uint64_t retransmits() const { return retransmits_; }

private:
    struct Pending {
        MsgType type;
        std::vector<uint8_t> body;
        uint64_t last_sent = 0;
        int tries = 0;
    };
    uint32_t next_id_ = 1;
    std::map<uint32_t, Pending> pending_;
    std::deque<std::pair<MsgType, std::vector<uint8_t>>> unreliable_;
    std::vector<uint32_t> acks_;
    std::set<uint32_t> seen_;
    std::deque<uint32_t> seen_order_;
    double srtt_ = 5000;
    bool failed_ = false;
    uint64_t retransmits_ = 0;
};

}  // namespace swag
