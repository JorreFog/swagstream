#include "pairing.h"

#ifdef SWAG_HAVE_COMMON
#include <android/log.h>

#include "input_sender.h"
#include "swag/crypto.h"
#include "swag/protocol.h"
#include "swag/net.h"

#define LOG_TAG "swagpair"
#define LOGI(...) __android_log_print(ANDROID_LOG_INFO, LOG_TAG, __VA_ARGS__)
#endif

namespace swag::android {

#ifndef SWAG_HAVE_COMMON
Pairing* Pairing::start(const std::string&, int, const uint8_t*, const std::string&, std::string* err) {
    if (err) *err = "this build has no protocol core (common/ not present yet)";
    return nullptr;
}
#else

namespace {

std::vector<uint8_t> clear_packet(PacketType t, uint32_t seq, const std::vector<uint8_t>& body) {
    OuterHeader h;
    h.type = t;
    h.seq = seq;
    h.send_ts = mono_us32();
    std::vector<uint8_t> p(kOuterHeaderSize + body.size());
    h.encode(p.data());
    std::copy(body.begin(), body.end(), p.begin() + kOuterHeaderSize);
    return p;
}

class PairingImpl final : public Pairing {
public:

    bool begin(const std::string& addr, int port, const uint8_t cid[16], const std::string& name, std::string* err) {
        if (!crypto_init()) { *err = "libsodium init failed"; return false; }
        if (!SockAddr::parse(addr, uint16_t(port), host_)) { *err = "bad address " + addr; return false; }
        UdpOptions uo;
        uo.dscp = dscp::kControl;
        sock_ = make_posix_udp(uo, err);
        if (!sock_) return false;
        Id16 id;
        std::copy(cid, cid + 16, id.begin());
        auto body = pair_client_start(st_, id, name);
        // retransmit PAIR_START every 500 ms, wait up to 5 s for PAIR_CHALLENGE
        auto reply = exchange(PacketType::PairStart, body, {PacketType::PairChallenge, PacketType::PairFail}, 5000, err);
        if (reply.empty()) return false;
        OuterHeader h = *OuterHeader::decode(reply.data(), reply.size());
        if (h.type == PacketType::PairFail) { *err = fail_text(reply); return false; }
        chal_.assign(reply.begin() + kOuterHeaderSize, reply.end());
        LOGI("PAIR_CHALLENGE received (%zu B)", chal_.size());
        return true;
    }

    std::string finish(const std::string& pin) override {
        std::string err;
        auto resp = pair_client_respond(st_, chal_.data(), chal_.size(), pin);
        if (!resp) return "err:bad challenge";
        auto reply = exchange(PacketType::PairResponse, *resp, {PacketType::PairConfirm, PacketType::PairFail}, 5000, &err);
        if (reply.empty()) return "err:" + err;
        OuterHeader h = *OuterHeader::decode(reply.data(), reply.size());
        if (h.type == PacketType::PairFail) return "err:" + fail_text(reply);
        if (!pair_client_confirm(st_, reply.data() + kOuterHeaderSize, reply.size() - kOuterHeaderSize))
            return "err:host confirmation did not verify (wrong host?)";
        return "ok:" + to_hex(st_.host_id.data(), 16) + ":" + to_hex(st_.pair_key.data(), 32);
    }

private:
    static std::string fail_text(const std::vector<uint8_t>& p) {
        const int r = p.size() > kOuterHeaderSize ? p[kOuterHeaderSize] : 0;
        switch (r) {
            case 1: return "wrong PIN";
            case 2: return "PIN expired";
            case 3: return "too many attempts, wait a minute";
            case 4: return "pairing is disabled on the host";
            default: return "pairing failed (" + std::to_string(r) + ")";
        }
    }

    std::vector<uint8_t> exchange(PacketType t, const std::vector<uint8_t>& body, std::initializer_list<PacketType> want,
                                  int total_ms, std::string* err) {
        const auto pkt = clear_packet(t, seq_++, body);
        uint8_t buf[2048];
        const int64_t end = mono_ns() + int64_t(total_ms) * 1'000'000;
        int64_t next_send = 0;
        while (mono_ns() < end) {
            if (mono_ns() >= next_send) {
                sock_->send_to(pkt.data(), pkt.size(), host_);
                next_send = mono_ns() + 500'000'000;
            }
            SockAddr from;
            long n = sock_->recv_from(buf, sizeof buf, from, 50);
            if (n > 0 && from != host_) continue;
            if (n <= 0) continue;
            auto h = OuterHeader::decode(buf, size_t(n));
            if (!h) continue;
            for (PacketType w : want)
                if (h->type == w) return std::vector<uint8_t>(buf, buf + n);
        }
        *err = "no answer from the host (is swagstreamd running, UDP port open?)";
        return {};
    }

    std::unique_ptr<UdpSocket> sock_;
    SockAddr host_;
    uint32_t seq_ = 0;
    PairingClientState st_;
    std::vector<uint8_t> chal_;
};

}  // namespace

Pairing* Pairing::start(const std::string& addr, int port, const uint8_t cid[16], const std::string& name,
                        std::string* err) {
    auto* p = new PairingImpl();
    if (!p->begin(addr, port, cid, name, err)) { delete p; return nullptr; }
    return p;
}
#endif

}  // namespace swag::android
