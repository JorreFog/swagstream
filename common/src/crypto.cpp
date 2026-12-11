#include "swag/crypto.h"

#include <sodium.h>

#include <cstring>

namespace swag {

static_assert(sizeof(crypto_aead_aes256gcm_state) <= 512, "aes state buffer too small");

bool crypto_init() {
    static int rc = sodium_init();
    return rc >= 0;
}

bool aes_gcm_available() {
    crypto_init();
    return crypto_aead_aes256gcm_is_available() != 0;
}

void random_bytes(void* p, size_t n) {
    crypto_init();
    randombytes_buf(p, n);
}
uint32_t random_u32() {
    crypto_init();
    return randombytes_random();
}

static uint8_t local_cipher_mask() {
    uint8_t m = 0x2;  // ChaCha20-Poly1305 always
    if (aes_gcm_available()) m |= 0x1;
    return m;
}

// ---------------------------------------------------------------- AEAD
Aead::Aead(Cipher c, const Key32& key) : cipher_(c), key_(key) {
    crypto_init();
    if (c == Cipher::Aes256Gcm) {
        if (!aes_gcm_available()) {
            cipher_ = Cipher::None;
            return;
        }
        crypto_aead_aes256gcm_beforenm(reinterpret_cast<crypto_aead_aes256gcm_state*>(state_), key.data());
    }
}

void Aead::nonce(const OuterHeader& h, uint8_t* n12) const {
    st32(n12, h.session_id);
    st32(n12 + 4, 0);
    st32(n12 + 8, h.seq);
}

size_t Aead::seal(const OuterHeader& h, const uint8_t* pt, size_t n, uint8_t* out) const {
    h.encode(out);
    uint8_t nn[12];
    nonce(h, nn);
    unsigned long long clen = 0;
    if (cipher_ == Cipher::Aes256Gcm) {
        crypto_aead_aes256gcm_encrypt_afternm(out + kOuterHeaderSize, &clen, pt, n, out, kOuterHeaderSize, nullptr,
                                              nn,
                                              reinterpret_cast<const crypto_aead_aes256gcm_state*>(state_));
    } else if (cipher_ == Cipher::ChaCha20Poly1305) {
        crypto_aead_chacha20poly1305_ietf_encrypt(out + kOuterHeaderSize, &clen, pt, n, out, kOuterHeaderSize,
                                                  nullptr, nn, key_.data());
    } else {
        return 0;
    }
    return kOuterHeaderSize + size_t(clen);
}

long Aead::open(const OuterHeader& h, const uint8_t* pkt, size_t pkt_len, uint8_t* out) const {
    if (pkt_len < kAeadOverhead) return -1;
    uint8_t nn[12];
    nonce(h, nn);
    unsigned long long mlen = 0;
    int rc = -1;
    if (cipher_ == Cipher::Aes256Gcm) {
        rc = crypto_aead_aes256gcm_decrypt_afternm(out, &mlen, nullptr, pkt + kOuterHeaderSize,
                                                   pkt_len - kOuterHeaderSize, pkt, kOuterHeaderSize, nn,
                                                   reinterpret_cast<const crypto_aead_aes256gcm_state*>(state_));
    } else if (cipher_ == Cipher::ChaCha20Poly1305) {
        rc = crypto_aead_chacha20poly1305_ietf_decrypt(out, &mlen, nullptr, pkt + kOuterHeaderSize,
                                                       pkt_len - kOuterHeaderSize, pkt, kOuterHeaderSize, nn,
                                                       key_.data());
    }
    return rc == 0 ? long(mlen) : -1;
}

// ---------------------------------------------------------------- replay window
void ReplayWindow::shift(uint32_t by) {
    if (by >= 4096) {
        bits_.fill(0);
        return;
    }
    // bit i -> bit i+by
    uint32_t words = by >> 6, bitsh = by & 63;
    for (int i = 63; i >= 0; --i) {
        uint64_t v = 0;
        int src = i - int(words);
        if (src >= 0) {
            v = bits_[src] << bitsh;
            if (bitsh && src - 1 >= 0) v |= bits_[src - 1] >> (64 - bitsh);
        }
        bits_[i] = v;
    }
}

bool ReplayWindow::check_and_mark(uint32_t seq) {
    if (!any_) {
        any_ = true;
        highest_ = seq;
        bits_.fill(0);
        set(0);
        return true;
    }
    int32_t d = diff32(seq, highest_);
    if (d > 0) {
        shift(uint32_t(d));
        highest_ = seq;
        set(0);
        return true;
    }
    uint32_t off = uint32_t(-d);
    if (off >= 4096) return false;
    if (get(off)) return false;
    set(off);
    return true;
}

// ---------------------------------------------------------------- helpers
void sha256(const uint8_t* p, size_t n, uint8_t out[32]) { crypto_hash_sha256(out, p, n); }
void hmac_sha256(const uint8_t* key, size_t key_len, const uint8_t* p, size_t n, uint8_t out[32]) {
    crypto_auth_hmacsha256_state st;
    crypto_auth_hmacsha256_init(&st, key, key_len);
    crypto_auth_hmacsha256_update(&st, p, n);
    crypto_auth_hmacsha256_final(&st, out);
}
bool ct_equal(const uint8_t* a, const uint8_t* b, size_t n) { return sodium_memcmp(a, b, n) == 0; }

std::string to_hex(const uint8_t* p, size_t n) {
    std::string s(n * 2 + 1, '\0');
    sodium_bin2hex(s.data(), s.size(), p, n);
    s.resize(n * 2);
    return s;
}
bool from_hex(const std::string& s, uint8_t* out, size_t n) {
    size_t len = 0;
    return sodium_hex2bin(out, n, s.data(), s.size(), nullptr, &len, nullptr) == 0 && len == n;
}

static Key32 hkdf_expand(const uint8_t prk[32], const char* label, const uint8_t th[32]) {
    std::vector<uint8_t> info(label, label + std::strlen(label));
    info.insert(info.end(), th, th + 32);
    Key32 out{};
    crypto_kdf_hkdf_sha256_expand(out.data(), out.size(), reinterpret_cast<const char*>(info.data()), info.size(),
                                  prk);
    return out;
}

static OuterHeader hs_header(PacketType t, uint32_t session_id) {
    OuterHeader h;
    h.type = t;
    h.session_id = session_id;
    h.seq = 0;
    h.send_ts = 0;
    return h;
}

// ---------------------------------------------------------------- handshake
ClientHandshake client_make_hello(const Id16& client_id, const Key32& pair_key, uint8_t cipher_mask) {
    crypto_init();
    ClientHandshake hs;
    hs.client_id = client_id;
    hs.pair_key = pair_key;
    random_bytes(hs.eph_sk.data(), 32);
    hs.hello.cipher_mask = cipher_mask ? cipher_mask : local_cipher_mask();
    hs.hello.client_id = client_id;
    random_bytes(hs.hello.client_random.data(), 16);
    crypto_scalarmult_base(hs.hello.client_eph.data(), hs.eph_sk.data());
    hs.hello_packet.resize(kOuterHeaderSize);
    hs_header(PacketType::ClientHello, 0).encode(hs.hello_packet.data());
    Writer w(hs.hello_packet);
    hs.hello.encode(w);
    uint8_t mac[32];
    hmac_sha256(pair_key.data(), 32, hs.hello_packet.data(), kOuterHeaderSize + ClientHello::kMacOffset, mac);
    std::memcpy(hs.hello.mac.data(), mac, 16);
    std::memcpy(hs.hello_packet.data() + kOuterHeaderSize + ClientHello::kMacOffset, mac, 16);
    return hs;
}

bool host_verify_client_hello(const uint8_t* pkt, size_t n, const Key32& pair_key) {
    if (n < kOuterHeaderSize + ClientHello::kBodySize) return false;
    uint8_t mac[32];
    hmac_sha256(pair_key.data(), 32, pkt, kOuterHeaderSize + ClientHello::kMacOffset, mac);
    return ct_equal(mac, pkt + kOuterHeaderSize + ClientHello::kMacOffset, 16);
}

static bool derive(const Key32& pair_key, const uint8_t* dh, const uint8_t* th, SessionKeys& k, Key32& hconf) {
    uint8_t prk[32];
    if (crypto_kdf_hkdf_sha256_extract(prk, pair_key.data(), 32, dh, 32) != 0) return false;
    k.c2h = hkdf_expand(prk, "swag v1 c2h", th);
    k.h2c = hkdf_expand(prk, "swag v1 h2c", th);
    hconf = hkdf_expand(prk, "swag v1 hconf", th);
    sodium_memzero(prk, sizeof prk);
    return true;
}

std::optional<HostHandshakeResult> host_make_host_hello(const uint8_t* cpkt, size_t n, const Key32& pair_key,
                                                        const Id16& host_id, uint32_t session_id,
                                                        uint8_t host_cipher_mask) {
    crypto_init();
    if (n < kOuterHeaderSize + ClientHello::kBodySize) return std::nullopt;
    Reader r(cpkt + kOuterHeaderSize, n - kOuterHeaderSize);
    auto ch = ClientHello::decode(r);
    if (!ch) return std::nullopt;
    if (ch->min_version > kWireVersion || ch->max_version < kWireVersion) return std::nullopt;
    uint8_t mask = (host_cipher_mask ? host_cipher_mask : local_cipher_mask()) & ch->cipher_mask;
    Cipher cipher = (mask & 1) ? Cipher::Aes256Gcm : (mask & 2) ? Cipher::ChaCha20Poly1305 : Cipher::None;
    if (cipher == Cipher::None) return std::nullopt;

    HostHandshakeResult res;
    Key32 eph_sk;
    random_bytes(eph_sk.data(), 32);
    HostHello hh;
    hh.version = kWireVersion;
    hh.cipher = cipher;
    hh.host_id = host_id;
    random_bytes(hh.host_random.data(), 16);
    crypto_scalarmult_base(hh.host_eph.data(), eph_sk.data());

    uint8_t dh[32];
    if (crypto_scalarmult(dh, eph_sk.data(), ch->client_eph.data()) != 0) return std::nullopt;
    res.reply_packet.resize(kOuterHeaderSize);
    hs_header(PacketType::HostHello, session_id).encode(res.reply_packet.data());
    Writer w(res.reply_packet);
    hh.encode(w);
    // th = SHA-256(client packet || host packet without mac)
    crypto_hash_sha256_state hst;
    crypto_hash_sha256_init(&hst);
    crypto_hash_sha256_update(&hst, cpkt, kOuterHeaderSize + ClientHello::kBodySize);
    crypto_hash_sha256_update(&hst, res.reply_packet.data(), kOuterHeaderSize + HostHello::kMacOffset);
    uint8_t th[32];
    crypto_hash_sha256_final(&hst, th);
    Key32 hconf;
    if (!derive(pair_key, dh, th, res.keys, hconf)) return std::nullopt;
    uint8_t mac[32];
    hmac_sha256(hconf.data(), 32, th, 32, mac);
    std::memcpy(res.reply_packet.data() + kOuterHeaderSize + HostHello::kMacOffset, mac, 16);
    res.keys.cipher = cipher;
    res.keys.session_id = session_id;
    sodium_memzero(eph_sk.data(), 32);
    sodium_memzero(dh, 32);
    return res;
}

std::optional<SessionKeys> client_process_host_hello(const ClientHandshake& hs, const uint8_t* pkt, size_t n,
                                                     Id16* host_id_out) {
    if (n < kOuterHeaderSize + HostHello::kBodySize) return std::nullopt;
    auto oh = OuterHeader::decode(pkt, n);
    if (!oh || oh->type != PacketType::HostHello || oh->session_id == 0) return std::nullopt;
    Reader r(pkt + kOuterHeaderSize, n - kOuterHeaderSize);
    auto hh = HostHello::decode(r);
    if (!hh) return std::nullopt;
    uint8_t dh[32];
    if (crypto_scalarmult(dh, hs.eph_sk.data(), hh->host_eph.data()) != 0) return std::nullopt;
    crypto_hash_sha256_state hst;
    crypto_hash_sha256_init(&hst);
    crypto_hash_sha256_update(&hst, hs.hello_packet.data(), hs.hello_packet.size());
    crypto_hash_sha256_update(&hst, pkt, kOuterHeaderSize + HostHello::kMacOffset);
    uint8_t th[32];
    crypto_hash_sha256_final(&hst, th);
    SessionKeys k;
    Key32 hconf;
    if (!derive(hs.pair_key, dh, th, k, hconf)) return std::nullopt;
    uint8_t mac[32];
    hmac_sha256(hconf.data(), 32, th, 32, mac);
    if (!ct_equal(mac, pkt + kOuterHeaderSize + HostHello::kMacOffset, 16)) return std::nullopt;
    if (hh->cipher != Cipher::Aes256Gcm && hh->cipher != Cipher::ChaCha20Poly1305) return std::nullopt;
    k.cipher = hh->cipher;
    k.session_id = oh->session_id;
    if (host_id_out) *host_id_out = hh->host_id;
    sodium_memzero(dh, 32);
    return k;
}

// ---------------------------------------------------------------- pairing (CPace / ristretto255)
std::string make_pin() {
    crypto_init();
    uint32_t v = randombytes_uniform(1000000);
    char buf[8];
    std::snprintf(buf, sizeof buf, "%06u", v);
    return buf;
}

static bool cpace_generator(const std::string& pin, const Id16& client_random, const Id16& host_random,
                            const Id16& client_id, const Id16& host_id, uint8_t G[32]) {
    static const char kDst[] = "swagstream-cpace-v1";
    crypto_hash_sha512_state st;
    crypto_hash_sha512_init(&st);
    crypto_hash_sha512_update(&st, reinterpret_cast<const uint8_t*>(kDst), sizeof(kDst) - 1);
    crypto_hash_sha512_update(&st, reinterpret_cast<const uint8_t*>(pin.data()), pin.size());
    crypto_hash_sha512_update(&st, client_random.data(), 16);
    crypto_hash_sha512_update(&st, host_random.data(), 16);
    crypto_hash_sha512_update(&st, client_id.data(), 16);
    crypto_hash_sha512_update(&st, host_id.data(), 16);
    uint8_t h[64];
    crypto_hash_sha512_final(&st, h);
    return crypto_core_ristretto255_from_hash(G, h) == 0;
}

struct Isk {
    Key32 conf_key, pair_key;
    uint8_t tp[32];
};

static Isk derive_isk(const uint8_t K[32], const std::vector<uint8_t>& start_body,
                      const std::vector<uint8_t>& chal_body, const uint8_t yb[32]) {
    Isk r;
    crypto_hash_sha256_state st;
    crypto_hash_sha256_init(&st);
    crypto_hash_sha256_update(&st, start_body.data(), start_body.size());
    crypto_hash_sha256_update(&st, chal_body.data(), chal_body.size());
    crypto_hash_sha256_update(&st, yb, 32);
    crypto_hash_sha256_final(&st, r.tp);
    static const char kLabel[] = "swagstream-isk-v1";
    crypto_hash_sha512_state s5;
    crypto_hash_sha512_init(&s5);
    crypto_hash_sha512_update(&s5, reinterpret_cast<const uint8_t*>(kLabel), sizeof(kLabel) - 1);
    crypto_hash_sha512_update(&s5, K, 32);
    crypto_hash_sha512_update(&s5, r.tp, 32);
    uint8_t isk[64];
    crypto_hash_sha512_final(&s5, isk);
    std::memcpy(r.conf_key.data(), isk, 32);
    std::memcpy(r.pair_key.data(), isk + 32, 32);
    sodium_memzero(isk, 64);
    return r;
}

static Key32 conf(const Key32& key, const char* who, const uint8_t tp[32]) {
    std::vector<uint8_t> m(who, who + std::strlen(who));
    m.insert(m.end(), tp, tp + 32);
    Key32 out;
    hmac_sha256(key.data(), 32, m.data(), m.size(), out.data());
    return out;
}

std::optional<PairingHostState> pair_host_begin(const uint8_t* start_body, size_t n, const Id16& host_id,
                                                const std::string& host_name, const std::string& pin) {
    crypto_init();
    Reader r(start_body, n);
    auto ps = PairStart::decode(r);
    if (!ps) return std::nullopt;
    PairingHostState st;
    st.start = *ps;
    st.start_body.assign(start_body, start_body + n);
    st.pin = pin;
    st.challenge.host_id = host_id;
    random_bytes(st.challenge.host_random.data(), 16);
    st.challenge.name = host_name;
    uint8_t G[32];
    if (!cpace_generator(pin, ps->client_random, st.challenge.host_random, ps->client_id, host_id, G))
        return std::nullopt;
    crypto_core_ristretto255_scalar_random(st.ya_scalar.data());
    if (crypto_scalarmult_ristretto255(st.challenge.ya.data(), st.ya_scalar.data(), G) != 0) return std::nullopt;
    Writer w(st.challenge_body);
    st.challenge.encode(w);
    return st;
}

std::optional<PairResult> pair_host_finish(const PairingHostState& st, const uint8_t* resp_body, size_t n) {
    Reader r(resp_body, n);
    auto pr = PairResponse::decode(r);
    if (!pr) return std::nullopt;
    if (crypto_core_ristretto255_is_valid_point(pr->yb.data()) != 1) return std::nullopt;
    uint8_t K[32];
    if (crypto_scalarmult_ristretto255(K, st.ya_scalar.data(), pr->yb.data()) != 0) return std::nullopt;
    Isk isk = derive_isk(K, st.start_body, st.challenge_body, pr->yb.data());
    sodium_memzero(K, 32);
    Key32 expect = conf(isk.conf_key, "client", isk.tp);
    if (!ct_equal(expect.data(), pr->conf_c.data(), 32)) return std::nullopt;
    PairResult res;
    res.conf_h = conf(isk.conf_key, "host", isk.tp);
    res.pair_key = isk.pair_key;
    return res;
}

std::vector<uint8_t> pair_client_start(PairingClientState& st, const Id16& client_id, const std::string& name) {
    crypto_init();
    st.start.client_id = client_id;
    random_bytes(st.start.client_random.data(), 16);
    st.start.name = name;
    st.start_body.clear();
    Writer w(st.start_body);
    st.start.encode(w);
    return st.start_body;
}

std::optional<std::vector<uint8_t>> pair_client_respond(PairingClientState& st, const uint8_t* chal_body, size_t n,
                                                        const std::string& pin) {
    Reader r(chal_body, n);
    auto ch = PairChallenge::decode(r);
    if (!ch) return std::nullopt;
    if (crypto_core_ristretto255_is_valid_point(ch->ya.data()) != 1) return std::nullopt;
    uint8_t G[32];
    if (!cpace_generator(pin, st.start.client_random, ch->host_random, st.start.client_id, ch->host_id, G))
        return std::nullopt;
    uint8_t yb_s[32];
    crypto_core_ristretto255_scalar_random(yb_s);
    PairResponse resp;
    if (crypto_scalarmult_ristretto255(resp.yb.data(), yb_s, G) != 0) return std::nullopt;
    uint8_t K[32];
    if (crypto_scalarmult_ristretto255(K, yb_s, ch->ya.data()) != 0) return std::nullopt;
    sodium_memzero(yb_s, 32);
    std::vector<uint8_t> chal(chal_body, chal_body + n);
    Isk isk = derive_isk(K, st.start_body, chal, resp.yb.data());
    sodium_memzero(K, 32);
    resp.conf_c = conf(isk.conf_key, "client", isk.tp);
    st.expected_conf_h = conf(isk.conf_key, "host", isk.tp);
    st.pair_key = isk.pair_key;
    st.host_id = ch->host_id;
    st.host_name = ch->name;
    std::vector<uint8_t> out;
    Writer w(out);
    resp.encode(w);
    return out;
}

bool pair_client_confirm(const PairingClientState& st, const uint8_t* body, size_t n) {
    return n >= 32 && ct_equal(st.expected_conf_h.data(), body, 32);
}

}  // namespace swag
