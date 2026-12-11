// Crypto for swagstream (PROTOCOL.md §2-§4), on libsodium.
#pragma once
#include <array>
#include <cstdint>
#include <optional>
#include <string>
#include <vector>

#include "swag/protocol.h"

namespace swag {

bool crypto_init();  // idempotent; false if libsodium fails to initialise
bool aes_gcm_available();
void random_bytes(void* p, size_t n);
uint32_t random_u32();
template <size_t N>
std::array<uint8_t, N> random_array() {
    std::array<uint8_t, N> a{};
    random_bytes(a.data(), N);
    return a;
}

// One AEAD direction. Packet layout: outer header (AAD) | ciphertext | tag.
class Aead {
public:
    Aead() = default;
    Aead(Cipher c, const Key32& key);
    bool valid() const { return cipher_ != Cipher::None; }
    Cipher cipher() const { return cipher_; }
    // Writes header + ciphertext + tag into out (capacity >= 16 + n + 16). Returns the packet size.
    size_t seal(const OuterHeader& h, const uint8_t* pt, size_t n, uint8_t* out) const;
    // Decrypts pkt (header already parsed into h). Writes plaintext into out (capacity >= pkt_len - 32).
    // Returns plaintext length or -1 on authentication failure.
    long open(const OuterHeader& h, const uint8_t* pkt, size_t pkt_len, uint8_t* out) const;

private:
    void nonce(const OuterHeader& h, uint8_t* n12) const;
    Cipher cipher_ = Cipher::None;
    alignas(16) uint8_t state_[512];  // crypto_aead_aes256gcm_state (pre-expanded key)
    Key32 key_{};
};

// Sliding replay window (4096 entries) on the 32-bit seq.
class ReplayWindow {
public:
    // Returns true if seq is new (and marks it). Call only after successful decryption.
    bool check_and_mark(uint32_t seq);

private:
    bool any_ = false;
    uint32_t highest_ = 0;
    std::array<uint64_t, 64> bits_{};  // bit for (highest - i)
    bool get(uint32_t off) const { return (bits_[off >> 6] >> (off & 63)) & 1; }
    void set(uint32_t off) { bits_[off >> 6] |= 1ull << (off & 63); }
    void shift(uint32_t by);
};

struct SessionKeys {
    Cipher cipher = Cipher::None;
    Key32 c2h{}, h2c{};
    uint32_t session_id = 0;
};

// ---------------------------------------------------------------- session handshake (§3)
struct ClientHandshake {
    Id16 client_id{};
    Key32 pair_key{};
    Key32 eph_sk{};
    std::vector<uint8_t> hello_packet;  // full CLIENT_HELLO packet (header + body)
    ClientHello hello;
};
// Builds CLIENT_HELLO. cipher_mask defaults to what this device supports.
ClientHandshake client_make_hello(const Id16& client_id, const Key32& pair_key, uint8_t cipher_mask = 0);
// Validates HOST_HELLO (full packet) and derives keys. nullopt on bad MAC/format.
std::optional<SessionKeys> client_process_host_hello(const ClientHandshake& hs, const uint8_t* pkt, size_t n,
                                                     Id16* host_id_out = nullptr);

// Host: verify CLIENT_HELLO MAC with pair_key. Packet = full packet.
bool host_verify_client_hello(const uint8_t* pkt, size_t n, const Key32& pair_key);
struct HostHandshakeResult {
    SessionKeys keys;
    std::vector<uint8_t> reply_packet;  // full HOST_HELLO packet
};
std::optional<HostHandshakeResult> host_make_host_hello(const uint8_t* client_pkt, size_t n, const Key32& pair_key,
                                                        const Id16& host_id, uint32_t session_id,
                                                        uint8_t host_cipher_mask = 0);

// ---------------------------------------------------------------- pairing, CPace on ristretto255 (§4)
std::string make_pin();  // 6 decimal digits

struct PairingHostState {
    PairStart start;
    PairChallenge challenge;
    std::string pin;
    std::array<uint8_t, 32> ya_scalar{};
    std::vector<uint8_t> start_body, challenge_body;
};
// Host: build the challenge for a PAIR_START body. Returns state (with challenge filled).
std::optional<PairingHostState> pair_host_begin(const uint8_t* start_body, size_t n, const Id16& host_id,
                                                const std::string& host_name, const std::string& pin);
// Host: verify PAIR_RESPONSE body. On success returns (conf_h, pair_key).
struct PairResult {
    Key32 conf_h{};
    Key32 pair_key{};
};
std::optional<PairResult> pair_host_finish(const PairingHostState& st, const uint8_t* resp_body, size_t n);

struct PairingClientState {
    std::vector<uint8_t> start_body;
    PairStart start;
    Key32 expected_conf_h{};
    Key32 pair_key{};
    Id16 host_id{};
    std::string host_name;
};
std::vector<uint8_t> pair_client_start(PairingClientState& st, const Id16& client_id, const std::string& name);
// Client: given PAIR_CHALLENGE body + PIN, build PAIR_RESPONSE body (fills expected_conf_h, pair_key).
std::optional<std::vector<uint8_t>> pair_client_respond(PairingClientState& st, const uint8_t* chal_body, size_t n,
                                                        const std::string& pin);
bool pair_client_confirm(const PairingClientState& st, const uint8_t* confirm_body, size_t n);

// Helpers
void sha256(const uint8_t* p, size_t n, uint8_t out[32]);
void hmac_sha256(const uint8_t* key, size_t key_len, const uint8_t* p, size_t n, uint8_t out[32]);
bool ct_equal(const uint8_t* a, const uint8_t* b, size_t n);
std::string to_hex(const uint8_t* p, size_t n);
bool from_hex(const std::string& s, uint8_t* out, size_t n);

}  // namespace swag
