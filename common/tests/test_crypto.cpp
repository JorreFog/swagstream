#include <chrono>
#include <cstring>

#include "swag/crypto.h"
#include "test.h"

using namespace swag;

static void aead_case(Cipher c) {
    Key32 k = random_array<32>();
    Aead tx(c, k), rx(c, k);
    REQUIRE(tx.valid() && rx.valid());
    OuterHeader h;
    h.type = PacketType::Control;
    h.session_id = 5;
    h.seq = 1234;
    uint8_t pt[100], pkt[200], out[200];
    for (int i = 0; i < 100; ++i) pt[i] = uint8_t(i);
    size_t n = tx.seal(h, pt, 100, pkt);
    CHECK(n == 100 + kAeadOverhead);
    auto hh = OuterHeader::decode(pkt, n);
    REQUIRE(hh);
    CHECK(rx.open(*hh, pkt, n, out) == 100);
    CHECK(std::memcmp(out, pt, 100) == 0);
    pkt[20] ^= 1;  // ciphertext tamper
    CHECK(rx.open(*hh, pkt, n, out) == -1);
    pkt[20] ^= 1;
    pkt[2] ^= 1;  // header (AAD) tamper
    auto h2 = OuterHeader::decode(pkt, n);
    CHECK(rx.open(*h2, pkt, n, out) == -1);
}

TEST(aead_aes_gcm) {
    if (!aes_gcm_available()) {
        std::printf("  (AES-GCM hardware not available, skipped)\n");
        return;
    }
    aead_case(Cipher::Aes256Gcm);
}
TEST(aead_chacha) { aead_case(Cipher::ChaCha20Poly1305); }

TEST(aead_throughput) {
    Cipher c = aes_gcm_available() ? Cipher::Aes256Gcm : Cipher::ChaCha20Poly1305;
    Key32 k = random_array<32>();
    Aead a(c, k);
    std::vector<uint8_t> pt(1412 + 28), pkt(1500), out(1500);
    OuterHeader h;
    h.type = PacketType::Video;
    const int N = 200000;
    auto t0 = std::chrono::steady_clock::now();
    for (int i = 0; i < N; ++i) {
        h.seq = uint32_t(i);
        a.seal(h, pt.data(), pt.size(), pkt.data());
    }
    double s = std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
    double mbps = double(N) * double(pt.size()) * 8 / s / 1e6;
    std::printf("  %s seal 1440 B: %.0f Mbit/s, %.2f us/packet (one core)\n",
                c == Cipher::Aes256Gcm ? "AES-256-GCM" : "ChaCha20-Poly1305", mbps, s / N * 1e6);
    CHECK(mbps > 1000);
}

TEST(replay_window) {
    ReplayWindow w;
    CHECK(w.check_and_mark(100));
    CHECK(!w.check_and_mark(100));
    CHECK(w.check_and_mark(99));
    CHECK(w.check_and_mark(105));
    CHECK(w.check_and_mark(101));
    CHECK(!w.check_and_mark(101));
    CHECK(w.check_and_mark(100 + 5000));
    CHECK(!w.check_and_mark(105));  // now older than the window
    CHECK(w.check_and_mark(5100 - 4095));
    CHECK(w.check_and_mark(0xffffffffu + 0u) == false);  // far in the past (serial arithmetic)
    ReplayWindow z;
    CHECK(z.check_and_mark(0xfffffffe));
    CHECK(z.check_and_mark(1));  // wrap forward
    CHECK(!z.check_and_mark(0xfffffffe));
    CHECK(z.check_and_mark(0xffffffff));
}

TEST(handshake_keys_match) {
    Id16 cid = random_array<16>(), hid = random_array<16>();
    Key32 pk = random_array<32>();
    auto hs = client_make_hello(cid, pk);
    CHECK(host_verify_client_hello(hs.hello_packet.data(), hs.hello_packet.size(), pk));
    Key32 wrong = pk;
    wrong[0] ^= 1;
    CHECK(!host_verify_client_hello(hs.hello_packet.data(), hs.hello_packet.size(), wrong));
    auto hr = host_make_host_hello(hs.hello_packet.data(), hs.hello_packet.size(), pk, hid, 0x1234);
    REQUIRE(hr);
    Id16 got_hid{};
    auto ck = client_process_host_hello(hs, hr->reply_packet.data(), hr->reply_packet.size(), &got_hid);
    REQUIRE(ck);
    CHECK(ck->c2h == hr->keys.c2h && ck->h2c == hr->keys.h2c && ck->c2h != ck->h2c);
    CHECK(ck->session_id == 0x1234 && got_hid == hid && ck->cipher == hr->keys.cipher);
    // A host that does not know the pair key cannot produce an acceptable HOST_HELLO.
    auto bad = host_make_host_hello(hs.hello_packet.data(), hs.hello_packet.size(), wrong, hid, 0x1234);
    REQUIRE(bad);
    CHECK(!client_process_host_hello(hs, bad->reply_packet.data(), bad->reply_packet.size()));
    // Tampered HOST_HELLO is rejected.
    auto tam = hr->reply_packet;
    tam[40] ^= 1;
    CHECK(!client_process_host_hello(hs, tam.data(), tam.size()));
}

TEST(pairing_cpace) {
    Id16 cid = random_array<16>(), hid = random_array<16>();
    std::string pin = make_pin();
    CHECK(pin.size() == 6);
    PairingClientState cs;
    auto start = pair_client_start(cs, cid, "odin");
    auto hs = pair_host_begin(start.data(), start.size(), hid, "pc", pin);
    REQUIRE(hs);
    CHECK(hs->start.name == "odin");
    auto resp = pair_client_respond(cs, hs->challenge_body.data(), hs->challenge_body.size(), pin);
    REQUIRE(resp);
    auto res = pair_host_finish(*hs, resp->data(), resp->size());
    REQUIRE(res);
    CHECK(pair_client_confirm(cs, res->conf_h.data(), 32));
    CHECK(res->pair_key == cs.pair_key);
    CHECK(cs.host_id == hid && cs.host_name == "pc");

    // Wrong PIN: the host rejects and no key is shared.
    PairingClientState cs2;
    auto start2 = pair_client_start(cs2, cid, "odin");
    auto hs2 = pair_host_begin(start2.data(), start2.size(), hid, "pc", pin);
    REQUIRE(hs2);
    std::string wrong = pin == "000000" ? "000001" : "000000";
    auto resp2 = pair_client_respond(cs2, hs2->challenge_body.data(), hs2->challenge_body.size(), wrong);
    REQUIRE(resp2);
    CHECK(!pair_host_finish(*hs2, resp2->data(), resp2->size()));
}
