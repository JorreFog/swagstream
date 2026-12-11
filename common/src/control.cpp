#include "swag/control.h"

#include <algorithm>

namespace swag {

void ControlChannel::queue(MsgType t, std::vector<uint8_t> body, bool reliable) {
    if (reliable) {
        pending_[next_id_++] = Pending{t, std::move(body), 0, 0};
    } else {
        unreliable_.emplace_back(t, std::move(body));
    }
}

std::vector<ControlMsg> ControlChannel::on_receive(std::vector<ControlMsg>&& msgs) {
    std::vector<ControlMsg> out;
    for (auto& m : msgs) {
        if (m.type == MsgType::CtrlAck) {
            Reader r(m.body.data(), m.body.size());
            uint8_t n = r.u8();
            for (unsigned i = 0; i < n && r.remaining() >= 4; ++i) pending_.erase(r.u32());
            continue;
        }
        if (m.reliable()) {
            acks_.push_back(m.msg_id);
            if (seen_.count(m.msg_id)) continue;
            seen_.insert(m.msg_id);
            seen_order_.push_back(m.msg_id);
            if (seen_order_.size() > 1024) {
                seen_.erase(seen_order_.front());
                seen_order_.pop_front();
            }
        }
        out.push_back(std::move(m));
    }
    return out;
}

std::vector<std::vector<uint8_t>> ControlChannel::collect(uint64_t now, size_t max_payload) {
    std::vector<std::vector<uint8_t>> pkts;
    std::vector<uint8_t> cur;
    auto add = [&](MsgType t, bool rel, uint32_t id, const std::vector<uint8_t>& body) {
        size_t sz = 4 + (rel ? 4 : 0) + body.size();
        if (!cur.empty() && cur.size() + sz > max_payload) {
            pkts.push_back(std::move(cur));
            cur.clear();
        }
        append_control_msg(cur, t, rel, id, body);
    };
    while (!acks_.empty()) {
        size_t n = std::min<size_t>(acks_.size(), 64);
        std::vector<uint8_t> b;
        Writer w(b);
        w.u8(uint8_t(n));
        for (size_t i = 0; i < n; ++i) w.u32(acks_[i]);
        acks_.erase(acks_.begin(), acks_.begin() + long(n));
        add(MsgType::CtrlAck, false, 0, b);
    }
    const uint64_t rto = uint64_t(std::max(2.0 * srtt_, 20000.0));
    for (auto& [id, p] : pending_) {
        if (p.last_sent && now - p.last_sent < rto) continue;
        if (p.tries >= 50) {
            failed_ = true;
            continue;
        }
        if (p.tries) ++retransmits_;
        p.tries++;
        p.last_sent = now;
        add(p.type, true, id, p.body);
    }
    while (!unreliable_.empty()) {
        add(unreliable_.front().first, false, 0, unreliable_.front().second);
        unreliable_.pop_front();
    }
    if (!cur.empty()) pkts.push_back(std::move(cur));
    return pkts;
}

}  // namespace swag
