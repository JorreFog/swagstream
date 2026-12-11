#include "server.h"

#include <fcntl.h>
#include <spawn.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>

#include "session.h"

extern char** environ;

namespace swag::host {

Server::Server(ServerOptions o) : o_(std::move(o)), store_(o_.config_dir) {}

Server::~Server() {
    stop_ = true;
    if (disc_thread_.joinable()) disc_thread_.join();
    if (session_) session_->bye(ByeReason::HostShutdown);
    session_.reset();
}

bool Server::init(std::string* err) {
    if (!crypto_init()) {
        if (err) *err = "libsodium init failed";
        return false;
    }
    if (!store_.load(err)) return false;
    if (!sock_.open(o_.port, err)) return false;
    std::fprintf(stderr, "swagstreamd: host '%s' id %s, UDP %u, %zu paired client(s), config %s\n",
                 store_.host_name().c_str(), to_hex(store_.host_id().data(), 16).c_str(), o_.port, store_.all().size(),
                 store_.dir().c_str());
    std::fprintf(stderr, "swagstreamd: net: GSO %s, SO_TXTIME %s, egress qdisc %s (%s pacing), AEAD %s\n",
                 sock_.caps().gso ? "yes" : "no", sock_.caps().txtime ? "accepted" : "no",
                 sock_.caps().qdisc.c_str(), "user-space", aes_gcm_available() ? "AES-256-GCM" : "ChaCha20-Poly1305");
    if (o_.input) {
        std::string why;
        if (!uinput_available(&why)) std::fprintf(stderr, "swagstreamd: input disabled: %s\n", why.c_str());
    }
    if (o_.discovery) disc_thread_ = std::thread([this] { discovery_loop(); });
    return true;
}

void Server::send_plain(PacketType t, const std::vector<uint8_t>& body, const SockAddr& to, uint32_t session_id) {
    std::vector<uint8_t> pkt(kOuterHeaderSize);
    OuterHeader h;
    h.type = t;
    h.session_id = session_id;
    h.send_ts = ts32(now_us());
    h.encode(pkt.data());
    pkt.insert(pkt.end(), body.begin(), body.end());
    sock_.send(pkt.data(), pkt.size(), to, dscp::kControl);
}

void Server::show_pin(const std::string& pin, const std::string& client_name) {
    std::fprintf(stderr,
                 "\n  ==========================================\n"
                 "   swagstream pairing request from '%s'\n"
                 "   PIN:  %s\n"
                 "  ==========================================\n\n",
                 client_name.c_str(), pin.c_str());
    const char* rt = std::getenv("XDG_RUNTIME_DIR");
    if (rt) {
        std::string dir = std::string(rt) + "/swagstream";
        mkdir(dir.c_str(), 0700);
        std::string path = dir + "/pin";
        int fd = open(path.c_str(), O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
        if (fd >= 0) {
            std::string s = pin + "\n";
            if (write(fd, s.data(), s.size()) < 0) {}
            close(fd);
        }
    }
    // Desktop notification (best effort, no shell).
    std::string body = "PIN " + pin + " for '" + client_name + "'";
    const char* argv[] = {"notify-send", "-a", "swagstream", "-u", "critical", "swagstream pairing", body.c_str(),
                          nullptr};
    pid_t pid;
    if (posix_spawnp(&pid, "notify-send", nullptr, nullptr, const_cast<char**>(argv), environ) == 0) {
        std::thread([pid] { waitpid(pid, nullptr, 0); }).detach();
    }
}

void Server::handle_pair_start(const uint8_t* p, size_t n, const SockAddr& from, uint64_t now) {
    Reader r(p + kOuterHeaderSize, n - kOuterHeaderSize);
    auto ps = PairStart::decode(r);
    if (!ps) return;
    std::string key = to_hex(ps->client_random.data(), 16);
    auto it = pairs_.find(key);
    if (it != pairs_.end()) {  // duplicate: answer with the cached challenge
        sock_.send(it->second.challenge_pkt.data(), it->second.challenge_pkt.size(), from, dscp::kControl);
        return;
    }
    if (!o_.allow_pairing) {
        send_plain(PacketType::PairFail, {uint8_t(PairFailReason::Disabled)}, from);
        return;
    }
    // Rate limit: 5 new PINs per minute.
    while (!pin_times_.empty() && now - pin_times_.front() > 60'000'000) pin_times_.erase(pin_times_.begin());
    if (pin_times_.size() >= 5) {
        send_plain(PacketType::PairFail, {uint8_t(PairFailReason::RateLimited)}, from);
        return;
    }
    pin_times_.push_back(now);
    std::string pin = o_.fixed_pin.empty() ? make_pin() : o_.fixed_pin;
    std::vector<uint8_t> body(p + kOuterHeaderSize, p + n);
    auto st = pair_host_begin(body.data(), body.size(), store_.host_id(), store_.host_name(), pin);
    if (!st) return;
    PendingPair pp;
    pp.st = std::move(*st);
    pp.created = now;
    pp.challenge_pkt.resize(kOuterHeaderSize);
    OuterHeader h;
    h.type = PacketType::PairChallenge;
    h.send_ts = ts32(now);
    h.encode(pp.challenge_pkt.data());
    pp.challenge_pkt.insert(pp.challenge_pkt.end(), pp.st.challenge_body.begin(), pp.st.challenge_body.end());
    sock_.send(pp.challenge_pkt.data(), pp.challenge_pkt.size(), from, dscp::kControl);
    show_pin(pin, pp.st.start.name);
    pairs_[key] = std::move(pp);
}

void Server::handle_pair_response(const uint8_t* p, size_t n, const SockAddr& from, uint64_t now) {
    std::vector<uint8_t> body(p + kOuterHeaderSize, p + n);
    // A response does not name its pairing; duplicates get the cached answer, otherwise try each open one.
    for (auto& [k, pp] : pairs_) {
        if (!pp.result_pkt.empty() && pp.response_body == body) {
            sock_.send(pp.result_pkt.data(), pp.result_pkt.size(), from, dscp::kControl);
            return;
        }
    }
    OuterHeader h;
    h.send_ts = ts32(now);
    for (auto& [k, pp] : pairs_) {
        if (!pp.result_pkt.empty() || now - pp.created > 120'000'000) continue;
        auto res = pair_host_finish(pp.st, body.data(), body.size());
        if (!res) continue;
        std::vector<uint8_t> out(kOuterHeaderSize);
        h.type = PacketType::PairConfirm;
        h.encode(out.data());
        out.insert(out.end(), res->conf_h.begin(), res->conf_h.end());
        PairedClient pc;
        pc.client_id = pp.st.start.client_id;
        pc.name = pp.st.start.name;
        pc.pair_key = res->pair_key;
        std::string err;
        if (!store_.add(pc, &err)) std::fprintf(stderr, "swagstreamd: cannot save pairing: %s\n", err.c_str());
        std::fprintf(stderr, "swagstreamd: paired with '%s' (%s)\n", pc.name.c_str(),
                     to_hex(pc.client_id.data(), 16).c_str());
        pp.response_body = body;
        pp.result_pkt = out;
        sock_.send(out.data(), out.size(), from, dscp::kControl);
        return;
    }
    // No open pairing accepted it: wrong PIN. Burn every open PIN (one online guess per PIN, §4).
    std::vector<uint8_t> out(kOuterHeaderSize);
    h.type = PacketType::PairFail;
    h.encode(out.data());
    out.push_back(uint8_t(PairFailReason::WrongPin));
    bool any = false;
    for (auto& [k, pp] : pairs_) {
        if (!pp.result_pkt.empty()) continue;
        pp.result_pkt = out;
        pp.response_body = body;
        any = true;
        std::fprintf(stderr, "swagstreamd: pairing with '%s' failed: wrong PIN (PIN burnt)\n",
                     pp.st.start.name.c_str());
    }
    if (any) sock_.send(out.data(), out.size(), from, dscp::kControl);
}

void Server::handle_hello(const uint8_t* p, size_t n, const SockAddr& from, uint64_t now) {
    if (n < kOuterHeaderSize + ClientHello::kBodySize) return;
    Reader r(p + kOuterHeaderSize, n - kOuterHeaderSize);
    auto ch = ClientHello::decode(r);
    if (!ch) return;
    std::string rnd = to_hex(ch->client_random.data(), 16);
    auto cached = hello_cache_.find(rnd);
    if (cached != hello_cache_.end() && now - cached->second.at < 10'000'000) {
        sock_.send(cached->second.reply.data(), cached->second.reply.size(), from, dscp::kControl);
        return;
    }
    auto client = store_.find(ch->client_id);
    if (!client) {
        send_plain(PacketType::HelloReject, {uint8_t(RejectReason::NotPaired)}, from);
        return;
    }
    if (!host_verify_client_hello(p, n, client->pair_key)) {
        if (now - last_reject_us_ > 1'000'000) {
            last_reject_us_ = now;
            send_plain(PacketType::HelloReject, {uint8_t(RejectReason::BadMac)}, from);
        }
        return;
    }
    uint32_t sid = 0;
    while (sid == 0) sid = random_u32();
    auto hr = host_make_host_hello(p, n, client->pair_key, store_.host_id(), sid);
    if (!hr) {
        send_plain(PacketType::HelloReject, {uint8_t(RejectReason::Version)}, from);
        return;
    }
    if (session_) {
        std::fprintf(stderr, "swagstreamd: new session from '%s' replaces the current one\n", client->name.c_str());
        session_->bye(ByeReason::Replaced);
        session_.reset();
    }
    session_ = std::make_unique<Session>(o_, sock_, hr->keys, ch->client_id, client->name, from);
    std::fprintf(stderr, "swagstreamd: session %08x with '%s' at %s (%s)\n", sid, client->name.c_str(),
                 from.to_string().c_str(), hr->keys.cipher == Cipher::Aes256Gcm ? "AES-256-GCM" : "ChaCha20-Poly1305");
    sock_.send(hr->reply_packet.data(), hr->reply_packet.size(), from, dscp::kControl);
    hello_cache_[rnd] = {hr->reply_packet, now};
    for (auto it = hello_cache_.begin(); it != hello_cache_.end();)
        it = now - it->second.at > 10'000'000 ? hello_cache_.erase(it) : std::next(it);
}

void Server::handle_packet(const uint8_t* p, size_t n, const SockAddr& from, uint64_t now) {
    auto h = OuterHeader::decode(p, n);
    if (!h || h->version != kWireVersion) return;
    switch (h->type) {
        case PacketType::ClientHello:
            handle_hello(p, n, from, now);
            return;
        case PacketType::PairStart:
            handle_pair_start(p, n, from, now);
            return;
        case PacketType::PairResponse:
            handle_pair_response(p, n, from, now);
            return;
        default:
            break;
    }
    if (!is_encrypted(h->type) || !session_ || h->session_id != session_->id()) return;
    session_->on_packet(*h, p, n, from, now);
}

void Server::end_session(const char* why) {
    if (!session_) return;
    std::fprintf(stderr, "swagstreamd: session %08x ended: %s\n", session_->id(), why);
    session_->bye(ByeReason::Timeout);
    session_.reset();
}

int Server::run() {
    if (o_.rt) std::fprintf(stderr, "swagstreamd: net thread: %s\n", set_thread_realtime(9).c_str());
    RecvBatch* batch = new RecvBatch;
    while (!stop_) {
        sock_.recv(*batch, 1);
        uint64_t now = now_us();
        for (int i = 0; i < batch->count; ++i) handle_packet(batch->data[i], batch->len[i], batch->from[i], now);
        if (session_) {
            session_->tick(now_us());  // fresh: a session created above has a newer timestamp than `now`
            if (session_->ended()) end_session(session_->end_reason().c_str());
        }
        for (auto it = pairs_.begin(); it != pairs_.end();)
            it = now - it->second.created > 130'000'000 ? pairs_.erase(it) : std::next(it);
    }
    delete batch;
    if (session_) {
        session_->bye(ByeReason::HostShutdown);
        session_.reset();
    }
    return 0;
}

void Server::discovery_loop() {
    UdpOptions uo;
    uo.bind_port = kDefaultDiscoveryPort;
    uo.reuse_addr = true;
    uo.broadcast = true;
    std::string err;
    auto s = make_posix_udp(uo, &err);
    if (!s) {
        std::fprintf(stderr, "swagstreamd: discovery disabled: %s\n", err.c_str());
        return;
    }
    uint8_t buf[512];
    while (!stop_) {
        SockAddr from;
        long n = s->recv_from(buf, sizeof buf, from, 200);
        if (n <= 0) continue;
        auto probe = DiscoveryProbe::decode(buf, size_t(n));
        if (!probe) continue;
        DiscoveryAnnounce a;
        a.media_port = o_.port;
        a.host_id = store_.host_id();
        a.paired = store_.find(probe->client_id).has_value();
        a.name = store_.host_name();
        auto out = a.encode();
        s->send_to(out.data(), out.size(), from);
    }
}

}  // namespace swag::host
