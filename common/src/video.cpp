#include "swag/video.h"

#include <algorithm>
#include <cmath>
#include <cstring>

#include "swag/fec.h"

namespace swag {

static size_t cdiv(size_t a, size_t b) { return (a + b - 1) / b; }

long PacketizedStripe::find(uint8_t block_id, uint8_t shard_index) const {
    if (size_t(block_id) >= block_first.size()) return -1;
    size_t end = size_t(block_id) + 1 < block_first.size() ? block_first[block_id + 1] : count;
    size_t i = block_first[block_id] + shard_index;
    return i < end ? long(i) : -1;
}

void VideoPacketizer::packetize(const StripeMeta& meta, const uint8_t* data, size_t n, PacketizedStripe& out) const {
    fec::init();
    const size_t smax = max_shard_;
    const size_t maxk = size_t(std::clamp(policy_.max_data_per_block, 1, 254));
    size_t D = std::max<size_t>(1, cdiv(n, smax));
    size_t B = cdiv(D, maxk);
    size_t kfull = cdiv(D, B);
    size_t S = std::max<size_t>(1, cdiv(n, D));
    long last_bytes = long(n) - long((B - 1) * kfull * S);
    if (B > 1 && (last_bytes <= 0 || cdiv(size_t(last_bytes), S) > maxk)) {
        S = smax;
        D = std::max<size_t>(1, cdiv(n, S));
        kfull = maxk;
        B = cdiv(D, kfull);
        last_bytes = long(n) - long((B - 1) * kfull * S);
    }
    if (B == 1) {
        kfull = D;
        last_bytes = long(n);
    }
    if (B > 255) B = 255;  // > 46 MB stripe: not supported, truncated by the caller's sanity limits

    struct Plan {
        size_t k, m, bytes, offset;
    };
    std::vector<Plan> plan(B);
    size_t total = 0;
    for (size_t b = 0; b < B; ++b) {
        Plan& p = plan[b];
        bool last = b + 1 == B;
        p.bytes = last ? size_t(last_bytes) : kfull * S;
        p.offset = last ? n - p.bytes : b * kfull * S;
        p.k = std::max<size_t>(1, cdiv(p.bytes, S));
        long m = long(std::ceil(double(p.k) * policy_.ratio - 1e-9));
        m = std::max<long>(m, policy_.min_parity);
        if (meta.vflags & vflags::kPriority) m += 1;
        m = std::clamp<long>(m, 0, long(kMaxShardsPerBlock - p.k));
        p.m = size_t(m);
        total += p.k + p.m;
    }

    out.meta = meta;
    out.payload_size = kVideoHeaderSize + S;
    out.count = total;
    out.data_count = 0;
    out.buf.assign(total * out.payload_size, 0);
    out.block_first.assign(B, 0);

    VideoHeader h;
    h.frame_id = meta.frame_id;
    h.stripe_id = meta.stripe_id;
    h.stripe_count = meta.stripe_count;
    h.block_count = uint8_t(B);
    h.config_id = meta.config_id;
    h.stripe_bytes = uint32_t(n);
    h.capture_ts = meta.capture_ts;
    h.ref_delta = meta.ref_delta;
    h.vflags = meta.vflags;
    h.codec = meta.codec;

    size_t idx = 0;
    const uint8_t* ptrs[256];
    for (size_t b = 0; b < B; ++b) {
        const Plan& p = plan[b];
        out.block_first[b] = uint32_t(idx);
        h.block_id = uint8_t(b);
        h.k = uint8_t(p.k);
        h.m = uint8_t(p.m);
        h.block_bytes = uint32_t(p.bytes);
        for (size_t i = 0; i < p.k; ++i) {
            uint8_t* pl = out.payload(idx + i);
            h.shard_index = uint8_t(i);
            h.encode(pl);
            size_t off = i * S;
            if (off < p.bytes) std::memcpy(pl + kVideoHeaderSize, data + p.offset + off, std::min(S, p.bytes - off));
            ptrs[i] = pl + kVideoHeaderSize;
        }
        out.data_count += p.k;
        for (size_t j = 0; j < p.m; ++j) {
            uint8_t* pl = out.payload(idx + p.k + j);
            h.shard_index = uint8_t(p.k + j);
            h.encode(pl);
            fec::encode_parity(int(p.k), int(p.m), int(S), ptrs, int(j), pl + kVideoHeaderSize);
        }
        idx += p.k + p.m;
    }
}

// ---------------------------------------------------------------- reassembler

bool VideoReassembler::is_valid(uint32_t fid) const {
    if (!have_valid_) return false;
    if (fid == newest_valid_) return true;
    int32_t d = diff32(newest_valid_, fid);
    if (d < 1 || d > 32) return false;
    return (valid_bits_ >> (d - 1)) & 1;
}

void VideoReassembler::mark_valid(uint32_t fid, uint64_t now) {
    if (!have_valid_) {
        have_valid_ = true;
        newest_valid_ = fid;
        valid_bits_ = 0;
    } else {
        int32_t d = diff32(fid, newest_valid_);
        if (d <= 0) return;
        if (d > 32) {
            valid_bits_ = 0;
        } else {
            valid_bits_ = (d == 32 ? 0 : (valid_bits_ << d)) | (1u << (d - 1));
        }
        newest_valid_ = fid;
    }
    newest_valid_ts_ = uint32_t(now);
}

FrameAck VideoReassembler::current_ack() const {
    FrameAck a;
    a.newest_valid = newest_valid_;
    a.valid_bitmap = valid_bits_;
    a.complete_ts = newest_valid_ts_;
    return a;
}

void VideoReassembler::on_packet(const OuterHeader& oh, const uint8_t* p, size_t n, uint64_t now) {
    auto vh = VideoHeader::decode(p, n);
    if (!vh || n <= kVideoHeaderSize) {
        ++st_.bad;
        return;
    }
    const uint32_t fid = vh->frame_id;
    if (have_valid_ && diff32(fid, newest_valid_) <= 0) {
        ++st_.late_packets;
        return;
    }
    if (!have_newest_seen_ || newer32(fid, newest_seen_)) {
        newest_seen_ = fid;
        have_newest_seen_ = true;
    }
    auto [it, created] = frames_.try_emplace(fid);
    Frame& f = it->second;
    if (created) {
        f.stripe_count = vh->stripe_count;  // 0 = open: known when the LAST_STRIPE stripe shows up
        f.stripes.resize(std::max<size_t>(vh->stripe_count, size_t(vh->stripe_id) + 1));
        f.config_id = vh->config_id;
        f.ref_delta = vh->ref_delta;
        f.vflags = vh->vflags & ~vflags::kLastStripe;
        f.codec = vh->codec;
        f.capture_ts = vh->capture_ts;
        f.first_rx = now;
        f.first_send = oh.send_ts;
    }
    if (f.lost || f.valid) {
        ++st_.late_packets;
        return;
    }
    if (vh->stripe_count != 0 && f.stripe_count != 0 && vh->stripe_count != f.stripe_count) {
        ++st_.bad;
        return;
    }
    if (f.stripe_count == 0) {
        if (vh->stripe_count) f.stripe_count = vh->stripe_count;
        else if (vh->vflags & vflags::kLastStripe) f.stripe_count = uint8_t(vh->stripe_id + 1);
    }
    if (f.stripe_count && vh->stripe_id >= f.stripe_count) {
        ++st_.bad;
        return;
    }
    if (f.stripes.size() <= vh->stripe_id) f.stripes.resize(size_t(vh->stripe_id) + 1);
    Stripe& s = f.stripes[vh->stripe_id];
    if (!s.seen) {
        s.seen = true;
        s.stripe_bytes = vh->stripe_bytes;
        s.block_count = vh->block_count;
        s.blocks.resize(vh->block_count);
        s.data.resize(vh->stripe_bytes);
    }
    if (vh->vflags & vflags::kLastStripe) f.last_stripe_seen = true;
    if (s.stripe_bytes != vh->stripe_bytes || s.block_count != vh->block_count) {
        ++st_.bad;
        return;
    }
    Block& b = s.blocks[vh->block_id];
    const uint32_t S = uint32_t(n - kVideoHeaderSize);
    if (b.k == 0) {
        b.k = vh->k;
        b.m = vh->m;
        b.shard_bytes = S;
        b.block_bytes = vh->block_bytes;
        b.buf.resize(size_t(b.k + b.m) * S);
        b.have.assign(size_t(b.k + b.m), 0);
        if (size_t(b.k) * S < b.block_bytes || b.block_bytes > s.stripe_bytes) {
            ++st_.bad;
            b.k = 0;
            return;
        }
    } else if (b.k != vh->k || b.m != vh->m || b.shard_bytes != S || b.block_bytes != vh->block_bytes) {
        ++st_.bad;
        return;
    }
    ++st_.packets;
    st_.bytes += n;
    if (!(oh.flags & pflags::kRetransmit)) {  // repairs would distort the train's dispersion
        f.pkts++;
        f.bytes += uint32_t(n);
        f.last_rx = now;
        f.last_send = oh.send_ts;
    }
    if (!(oh.flags & pflags::kRetransmit)) {
        if (b.count == 0 || newer32(oh.send_ts, b.last_send)) b.last_send = oh.send_ts;
        if (!have_send_ || newer32(oh.send_ts, newest_send_)) newest_send_ = oh.send_ts;
        have_send_ = true;
    }
    if (b.have[vh->shard_index]) {
        ++st_.duplicates;
        return;
    }
    if (b.complete) return;  // extra shard after recovery
    b.have[vh->shard_index] = 1;
    std::memcpy(b.buf.data() + size_t(vh->shard_index) * S, p + kVideoHeaderSize, S);
    b.count++;
    if (b.count >= b.k) {
        finish_block(f, s, vh->block_id, b);
        if (s.complete && !s.delivered) on_stripe_complete(fid, f, vh->stripe_id);
    }
    if (!f.complete && f.stripe_count && f.stripes_complete == f.stripe_count && f.stripes.size() == f.stripe_count)
        f.complete = true;
    if (f.complete) try_validate(fid, f, now);
}

void VideoReassembler::finish_block(Frame& f, Stripe& s, uint8_t block_id, Block& b) {
    const int k = b.k, m = b.m;
    const size_t S = b.shard_bytes;
    int missing = 0;
    for (int i = 0; i < k; ++i) missing += b.have[size_t(i)] ? 0 : 1;
    if (missing) {
        uint8_t* shards[256];
        uint8_t* outs[256];
        for (int i = 0; i < k + m; ++i) shards[i] = b.have[size_t(i)] ? b.buf.data() + size_t(i) * S : nullptr;
        for (int i = 0; i < k; ++i) outs[i] = b.buf.data() + size_t(i) * S;
        if (!fec::decode(k, m, int(S), shards, outs)) return;
        b.recovered = true;
        f.fec_used = uint16_t(f.fec_used + missing);
        st_.shards_recovered += uint64_t(missing);
    }
    b.complete = true;
    size_t off = (block_id + 1 == s.block_count) ? s.stripe_bytes - b.block_bytes : size_t(block_id) * b.block_bytes;
    if (off + b.block_bytes > s.stripe_bytes) {
        ++st_.bad;
        return;
    }
    std::memcpy(s.data.data() + off, b.buf.data(), b.block_bytes);
    std::vector<uint8_t>().swap(b.buf);
    s.blocks_complete++;
    if (s.blocks_complete == s.block_count) {
        s.complete = true;
        f.stripes_complete++;
    }
    if (f.stripe_count && f.stripes_complete == f.stripe_count && f.stripes.size() == f.stripe_count) f.complete = true;
}

void VideoReassembler::on_stripe_complete(uint32_t fid, Frame& f, uint8_t sid) {
    Stripe& s = f.stripes[sid];
    if (!cb_.on_stripe) return;
    bool ref_ok = f.ref_delta == 0 || is_valid(fid - f.ref_delta);
    if (!ref_ok) return;
    s.delivered = true;
    CompletedStripe cs{fid,      sid,         f.stripe_count, f.config_id, f.vflags, f.ref_delta,
                       f.codec, f.capture_ts, s.data.data(),  s.data.size()};
    cb_.on_stripe(cs);
}

void VideoReassembler::report_train(uint32_t fid, Frame& f) {
    if (f.reported) return;
    f.reported = true;
    if (!cb_.on_train) return;
    TrainReport t;
    t.frame_id = fid;
    t.pkts_rx = uint16_t(std::min<uint32_t>(f.pkts, 65535));
    uint32_t sent = 0;
    for (auto& s : f.stripes)
        for (auto& b : s.blocks) sent += uint32_t(b.k) + b.m;
    t.pkts_sent = uint16_t(std::min<uint32_t>(sent, 65535));
    t.bytes_rx = f.bytes;
    t.first_send = f.first_send;
    t.last_send = f.last_send;
    t.first_rx = uint32_t(f.first_rx);
    t.last_rx = uint32_t(f.last_rx);
    t.fec_used = f.fec_used;
    cb_.on_train(t);
}

void VideoReassembler::try_validate(uint32_t fid, Frame& f, uint64_t now) {
    if (!f.complete || f.valid || f.lost) return;
    if (have_valid_ && diff32(fid, newest_valid_) <= 0) return;  // stale
    if (!(f.ref_delta == 0 || is_valid(fid - f.ref_delta))) return;
    f.valid = true;
    st_.frames_complete++;
    st_.frames_valid++;
    if (f.fec_used) st_.frames_fec_recovered++;
    mark_valid(fid, now);
    // Stripes that completed while the reference was not yet valid.
    for (size_t i = 0; i < f.stripes.size(); ++i)
        if (!f.stripes[i].delivered) on_stripe_complete(fid, f, uint8_t(i));
    if (cb_.on_frame) {
        size_t total = 0;
        for (auto& s : f.stripes) total += s.data.size();
        const uint8_t* ptr;
        if (f.stripes.size() == 1) {
            ptr = f.stripes[0].data.data();
        } else {
            scratch_.resize(total);
            size_t o = 0;
            for (auto& s : f.stripes) {
                std::memcpy(scratch_.data() + o, s.data.data(), s.data.size());
                o += s.data.size();
            }
            ptr = scratch_.data();
        }
        CompletedFrame cf{fid, f.config_id, f.vflags, f.ref_delta, f.codec, f.capture_ts,
                          f.first_rx, f.last_rx, now, ptr, total};
        cb_.on_frame(cf);
    }
    if (cb_.on_ack) cb_.on_ack(current_ack());
    report_train(fid, f);
    // Release memory of the delivered frame.
    for (auto& s : f.stripes) {
        std::vector<uint8_t>().swap(s.data);
        s.blocks.clear();
    }
    // Newer complete frames that were waiting for this one as their reference.
    for (auto it = frames_.upper_bound(fid); it != frames_.end(); ++it)
        if (it->second.complete && !it->second.valid) try_validate(it->first, it->second, now);
}

void VideoReassembler::poll(uint64_t now) {
    std::vector<NackEntry> nacks;
    for (auto it = frames_.begin(); it != frames_.end();) {
        uint32_t fid = it->first;
        Frame& f = it->second;
        bool done = f.valid || f.lost;
        if (!done) {
            bool stale = have_valid_ && diff32(fid, newest_valid_) <= 0;
            bool timed_out = now - f.first_rx > 100000 || now - f.last_rx > 30000;
            bool ref_dead = f.ref_delta != 0 && have_valid_ && !is_valid(fid - f.ref_delta) &&
                            diff32(fid - f.ref_delta, newest_valid_) <= 0;
            if (stale || timed_out || ref_dead) {
                f.lost = true;
                st_.frames_lost++;
                if (ref_dead) st_.frames_skipped_ref++;
                if (cb_.on_lost) cb_.on_lost(fid);
                report_train(fid, f);
                done = true;
            } else if (nack_ && !f.complete) {
                // RACK-style: a block is overdue when packets sent more than reorder_us_ after its newest
                // shard have already arrived (they were sent later and still overtook the missing ones), or when
                // nothing at all arrived for nack_after_us_.
                bool quiet = now - f.last_rx > nack_after_us_;
                for (size_t si = 0; si < f.stripes.size(); ++si) {
                    Stripe& s = f.stripes[si];
                    for (size_t bi = 0; bi < s.blocks.size(); ++bi) {
                        Block& b = s.blocks[bi];
                        if (b.k == 0 || b.complete) continue;
                        // Every shard of the block (incl. parity) was sent within ~S/rate of the newest one we have.
                        bool overdue = have_send_ && diff32(newest_send_, b.last_send) > int32_t(reorder_us_);
                        if (!quiet && !overdue) continue;
                        if (b.nacked_at && now - b.nacked_at < 4000) continue;
                        int need = b.k - b.count;
                        NackEntry e;
                        e.frame_id = fid;
                        e.stripe_id = uint8_t(si);
                        e.block_id = uint8_t(bi);
                        for (int i = 0; i < b.k + b.m && i < 64 && need > 0; ++i) {
                            if (!b.have[size_t(i)]) {
                                e.missing |= 1ull << i;
                                --need;
                            }
                        }
                        if (e.missing) {
                            nacks.push_back(e);
                            b.nacked_at = now;
                        }
                    }
                }
            }
        }
        // Garbage-collect finished frames well behind the newest one.
        if (done && have_newest_seen_ && diff32(newest_seen_, fid) > 8) {
            it = frames_.erase(it);
        } else {
            ++it;
        }
    }
    if (!nacks.empty() && cb_.on_nack) cb_.on_nack(nacks);
}

}  // namespace swag
