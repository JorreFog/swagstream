// Video packetiser (host) and reassembler (client), PROTOCOL.md §6.
#pragma once
#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <vector>

#include "swag/protocol.h"

namespace swag {

struct StripeMeta {
    uint32_t frame_id = 0;
    uint8_t stripe_id = 0, stripe_count = 1;
    uint8_t config_id = 1;
    uint32_t capture_ts = 0;  // host µs (ts32)
    uint16_t ref_delta = 0;
    uint8_t vflags = 0;
    Codec codec = Codec::Hevc;
};

// Plaintext VIDEO payloads of one stripe, laid out back to back with a fixed stride
// (all payloads of a stripe have the same size, so they can be sealed and sent with one GSO call).
struct PacketizedStripe {
    StripeMeta meta;
    std::vector<uint8_t> buf;
    size_t payload_size = 0;
    size_t count = 0;
    size_t data_count = 0;  // number of data shards (the rest is parity)
    const uint8_t* payload(size_t i) const { return buf.data() + i * payload_size; }
    uint8_t* payload(size_t i) { return buf.data() + i * payload_size; }
    // Index of a payload from (block, shard); -1 if out of range.
    long find(uint8_t block_id, uint8_t shard_index) const;
    std::vector<uint32_t> block_first;  // first payload index of each block
};

struct FecPolicy {
    double ratio = 0.05;
    int min_parity = 1;
    int max_data_per_block = int(kMaxDataShardsPerBlock);
};

class VideoPacketizer {
public:
    explicit VideoPacketizer(size_t max_datagram = kDefaultMaxDatagram) { set_max_datagram(max_datagram); }
    void set_max_datagram(size_t d) { max_shard_ = d - kAeadOverhead - kVideoHeaderSize; }
    size_t max_shard() const { return max_shard_; }
    FecPolicy& policy() { return policy_; }
    // Data payloads first (in shard order per block, blocks in order), then each block's parity after its data.
    // Order in buf: block0 data, block0 parity, block1 data, block1 parity, ...
    void packetize(const StripeMeta& meta, const uint8_t* data, size_t n, PacketizedStripe& out) const;

private:
    size_t max_shard_ = 0;
    FecPolicy policy_;
};

// ---------------------------------------------------------------- reassembler
struct CompletedStripe {
    uint32_t frame_id;
    uint8_t stripe_id, stripe_count, config_id, vflags;
    uint16_t ref_delta;
    Codec codec;
    uint32_t capture_ts;
    const uint8_t* data;
    size_t size;
};

struct CompletedFrame {
    uint32_t frame_id;
    uint8_t config_id, vflags;
    uint16_t ref_delta;
    Codec codec;
    uint32_t capture_ts;
    uint64_t first_rx_us, last_rx_us, complete_us;
    const uint8_t* data;  // all stripes concatenated in stripe order
    size_t size;
};

struct ReassemblerStats {
    uint64_t packets = 0, bytes = 0, duplicates = 0, bad = 0;
    uint64_t frames_complete = 0, frames_valid = 0, frames_lost = 0, frames_fec_recovered = 0;
    uint64_t frames_skipped_ref = 0, shards_recovered = 0, late_packets = 0;
};

class VideoReassembler {
public:
    struct Callbacks {
        std::function<void(const CompletedStripe&)> on_stripe;      // optional: each stripe with a valid ref
        std::function<void(const CompletedFrame&)> on_frame;         // whole valid frame
        std::function<void(const FrameAck&)> on_ack;                 // send FRAME_ACK now
        std::function<void(const TrainReport&)> on_train;            // per frame (complete or lost)
        std::function<void(const std::vector<NackEntry>&)> on_nack;  // repair request
        std::function<void(uint32_t frame_id)> on_lost;              // frame declared lost
    };
    explicit VideoReassembler(Callbacks cb) : cb_(std::move(cb)) {}

    // payload = decrypted VIDEO payload; send_ts from the outer header; now = client µs.
    void on_packet(const OuterHeader& h, const uint8_t* payload, size_t n, uint64_t now_us);
    // Time-based loss detection, NACKs and garbage collection. Call every ~1 ms (or on each packet).
    void poll(uint64_t now_us);
    void set_nack(bool on, uint32_t nack_after_us = 1500) { nack_ = on; nack_after_us_ = nack_after_us; }
    const ReassemblerStats& stats() const { return st_; }
    FrameAck current_ack() const;
    bool have_ack() const { return have_valid_; }

private:
    struct Block {
        uint8_t k = 0, m = 0;
        uint32_t shard_bytes = 0, block_bytes = 0;
        std::vector<uint8_t> buf;  // (k + m) * shard_bytes
        std::vector<uint8_t> have; // per shard
        int count = 0;
        bool complete = false;
        bool recovered = false;
        uint64_t nacked_at = 0;
        uint32_t last_send = 0;  // newest send_ts of this block's shards
    };
    struct Stripe {
        uint32_t stripe_bytes = 0;
        uint8_t block_count = 0;
        std::vector<Block> blocks;
        std::vector<uint8_t> data;
        int blocks_complete = 0;
        bool complete = false;
        bool delivered = false;
        bool seen = false;
    };
    struct Frame {
        uint8_t stripe_count = 0, config_id = 0, vflags = 0;
        uint16_t ref_delta = 0;
        Codec codec{};
        uint32_t capture_ts = 0;
        std::vector<Stripe> stripes;
        int stripes_complete = 0;
        bool complete = false, valid = false, lost = false, reported = false, delivered = false;
        uint64_t first_rx = 0, last_rx = 0;
        uint32_t first_send = 0, last_send = 0;
        uint32_t pkts = 0, bytes = 0;
        uint16_t fec_used = 0;
        bool last_stripe_seen = false;
    };

    void finish_block(Frame& f, Stripe& s, uint8_t block_id, Block& b);
    void on_stripe_complete(uint32_t fid, Frame& f, uint8_t sid);
    void try_validate(uint32_t fid, Frame& f, uint64_t now);
    void report_train(uint32_t fid, Frame& f);
    bool is_valid(uint32_t fid) const;
    void mark_valid(uint32_t fid, uint64_t now);

    Callbacks cb_;
    std::map<uint32_t, Frame> frames_;  // keyed by frame_id (wrap ignored within a session: 2^32 frames)
    std::vector<uint8_t> scratch_;
    bool have_valid_ = false;
    uint32_t newest_valid_ = 0;
    uint32_t valid_bits_ = 0;  // bit i: newest_valid_ - 1 - i
    uint32_t newest_valid_ts_ = 0;
    bool have_newest_seen_ = false;
    uint32_t newest_seen_ = 0;
    bool nack_ = true;
    uint32_t nack_after_us_ = 1500;
    uint32_t reorder_us_ = 300;
    bool have_send_ = false;
    uint32_t newest_send_ = 0;
    ReassemblerStats st_;
};

}  // namespace swag
