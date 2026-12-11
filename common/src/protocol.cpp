#include "swag/protocol.h"

#include <cstring>

namespace swag {

void OuterHeader::encode(uint8_t* o) const {
    st8(o + 0, version);
    st8(o + 1, uint8_t(type));
    st16(o + 2, flags);
    st32(o + 4, session_id);
    st32(o + 8, seq);
    st32(o + 12, send_ts);
}

std::optional<OuterHeader> OuterHeader::decode(const uint8_t* p, size_t n) {
    if (n < kOuterHeaderSize) return std::nullopt;
    OuterHeader h;
    h.version = p[0];
    h.type = PacketType(p[1]);
    h.flags = ld16(p + 2);
    h.session_id = ld32(p + 4);
    h.seq = ld32(p + 8);
    h.send_ts = ld32(p + 12);
    return h;
}

// ---------------------------------------------------------------- handshake
void ClientHello::encode(Writer& w) const {
    w.u8(min_version);
    w.u8(max_version);
    w.u8(cipher_mask);
    w.u8(0);
    w.bytes(client_id.data(), 16);
    w.bytes(client_random.data(), 16);
    w.bytes(client_eph.data(), 32);
    w.bytes(mac.data(), 16);
}
std::optional<ClientHello> ClientHello::decode(Reader& r) {
    if (r.remaining() < kBodySize) return std::nullopt;
    ClientHello h;
    h.min_version = r.u8();
    h.max_version = r.u8();
    h.cipher_mask = r.u8();
    r.u8();
    r.bytes(h.client_id.data(), 16);
    r.bytes(h.client_random.data(), 16);
    r.bytes(h.client_eph.data(), 32);
    r.bytes(h.mac.data(), 16);
    return h;
}
void HostHello::encode(Writer& w) const {
    w.u8(version);
    w.u8(uint8_t(cipher));
    w.u16(0);
    w.bytes(host_id.data(), 16);
    w.bytes(host_random.data(), 16);
    w.bytes(host_eph.data(), 32);
    w.bytes(mac.data(), 16);
}
std::optional<HostHello> HostHello::decode(Reader& r) {
    if (r.remaining() < kBodySize) return std::nullopt;
    HostHello h;
    h.version = r.u8();
    h.cipher = Cipher(r.u8());
    r.u16();
    r.bytes(h.host_id.data(), 16);
    r.bytes(h.host_random.data(), 16);
    r.bytes(h.host_eph.data(), 32);
    r.bytes(h.mac.data(), 16);
    return h;
}

// ---------------------------------------------------------------- pairing
static void put_name(Writer& w, const std::string& s) {
    size_t n = s.size() > 64 ? 64 : s.size();
    w.u8(uint8_t(n));
    w.bytes(s.data(), n);
}
static std::string get_name(Reader& r) {
    uint8_t n = r.u8();
    auto s = r.span(n);
    return std::string(reinterpret_cast<const char*>(s.data()), s.size());
}
void PairStart::encode(Writer& w) const {
    w.bytes(client_id.data(), 16);
    w.bytes(client_random.data(), 16);
    put_name(w, name);
}
std::optional<PairStart> PairStart::decode(Reader& r) {
    if (r.remaining() < 33) return std::nullopt;
    PairStart m;
    r.bytes(m.client_id.data(), 16);
    r.bytes(m.client_random.data(), 16);
    m.name = get_name(r);
    return m;
}
void PairChallenge::encode(Writer& w) const {
    w.bytes(host_id.data(), 16);
    w.bytes(host_random.data(), 16);
    w.bytes(ya.data(), 32);
    put_name(w, name);
}
std::optional<PairChallenge> PairChallenge::decode(Reader& r) {
    if (r.remaining() < 65) return std::nullopt;
    PairChallenge m;
    r.bytes(m.host_id.data(), 16);
    r.bytes(m.host_random.data(), 16);
    r.bytes(m.ya.data(), 32);
    m.name = get_name(r);
    return m;
}
void PairResponse::encode(Writer& w) const {
    w.bytes(yb.data(), 32);
    w.bytes(conf_c.data(), 32);
}
std::optional<PairResponse> PairResponse::decode(Reader& r) {
    if (r.remaining() < 64) return std::nullopt;
    PairResponse m;
    r.bytes(m.yb.data(), 32);
    r.bytes(m.conf_c.data(), 32);
    return m;
}

// ---------------------------------------------------------------- discovery
static const uint8_t kMagic[4] = {'S', 'W', 'A', 'G'};

std::vector<uint8_t> DiscoveryProbe::encode() const {
    std::vector<uint8_t> v;
    Writer w(v);
    w.bytes(kMagic, 4);
    w.u8(version);
    w.u8(1);
    w.u16(0);
    w.bytes(client_id.data(), 16);
    return v;
}
std::optional<DiscoveryProbe> DiscoveryProbe::decode(const uint8_t* p, size_t n) {
    if (n < 8 || std::memcmp(p, kMagic, 4) != 0 || p[5] != 1) return std::nullopt;
    Reader r(p + 4, n - 4);
    DiscoveryProbe d;
    d.version = r.u8();
    r.u8();
    r.u16();
    r.bytes(d.client_id.data(), 16);
    return d;
}
std::vector<uint8_t> DiscoveryAnnounce::encode() const {
    std::vector<uint8_t> v;
    Writer w(v);
    w.bytes(kMagic, 4);
    w.u8(version);
    w.u8(2);
    w.u16(media_port);
    w.bytes(host_id.data(), 16);
    w.u8(min_version);
    w.u8(max_version);
    w.u8(paired ? 1 : 0);
    put_name(w, name);
    return v;
}
std::optional<DiscoveryAnnounce> DiscoveryAnnounce::decode(const uint8_t* p, size_t n) {
    if (n < 28 || std::memcmp(p, kMagic, 4) != 0 || p[5] != 2) return std::nullopt;
    Reader r(p + 4, n - 4);
    DiscoveryAnnounce a;
    a.version = r.u8();
    r.u8();
    a.media_port = r.u16();
    r.bytes(a.host_id.data(), 16);
    a.min_version = r.u8();
    a.max_version = r.u8();
    a.paired = r.u8() != 0;
    a.name = get_name(r);
    return a;
}

// ---------------------------------------------------------------- video
void VideoHeader::encode(uint8_t* o) const {
    st32(o + 0, frame_id);
    o[4] = stripe_id;
    o[5] = stripe_count;
    o[6] = block_id;
    o[7] = block_count;
    o[8] = shard_index;
    o[9] = k;
    o[10] = m;
    o[11] = config_id;
    st32(o + 12, block_bytes);
    st32(o + 16, stripe_bytes);
    st32(o + 20, capture_ts);
    st16(o + 24, ref_delta);
    o[26] = vflags;
    o[27] = uint8_t(codec);
}
std::optional<VideoHeader> VideoHeader::decode(const uint8_t* p, size_t n) {
    if (n < kVideoHeaderSize) return std::nullopt;
    VideoHeader h;
    h.frame_id = ld32(p);
    h.stripe_id = p[4];
    h.stripe_count = p[5];
    h.block_id = p[6];
    h.block_count = p[7];
    h.shard_index = p[8];
    h.k = p[9];
    h.m = p[10];
    h.config_id = p[11];
    h.block_bytes = ld32(p + 12);
    h.stripe_bytes = ld32(p + 16);
    h.capture_ts = ld32(p + 20);
    h.ref_delta = ld16(p + 24);
    h.vflags = p[26];
    h.codec = Codec(p[27]);
    if (h.k == 0 || unsigned(h.k) + h.m > kMaxShardsPerBlock || h.shard_index >= unsigned(h.k) + h.m ||
        (h.stripe_count != 0 && h.stripe_id >= h.stripe_count) || h.block_count == 0 || h.block_id >= h.block_count)
        return std::nullopt;
    return h;
}

// ---------------------------------------------------------------- control
void append_control_msg(std::vector<uint8_t>& payload, MsgType type, bool reliable, uint32_t msg_id,
                        const std::vector<uint8_t>& body) {
    Writer w(payload);
    w.u8(uint8_t(type));
    w.u8(reliable ? mflags::kReliable : 0);
    w.u16(uint16_t(body.size()));
    if (reliable) w.u32(msg_id);
    w.bytes(body.data(), body.size());
}

bool parse_control_payload(const uint8_t* p, size_t n, std::vector<ControlMsg>& out) {
    Reader r(p, n);
    while (r.remaining() > 0) {
        if (r.remaining() < 4) return false;
        ControlMsg m;
        m.type = MsgType(r.u8());
        m.flags = r.u8();
        uint16_t len = r.u16();
        if (m.reliable()) {
            if (r.remaining() < 4) return false;
            m.msg_id = r.u32();
        }
        if (r.remaining() < len) return false;
        auto s = r.span(len);
        m.body.assign(s.begin(), s.end());
        out.push_back(std::move(m));
    }
    return true;
}

std::vector<uint8_t> ClientCaps::encode() const {
    std::vector<uint8_t> v;
    Writer w(v);
    w.u16(display_w);
    w.u16(display_h);
    w.u32(refresh_mhz);
    w.u32(codec_mask);
    w.u8(max_decoders);
    w.u8(hdr);
    w.u16(max_datagram);
    w.u32(max_bitrate_kbps);
    w.u16(panel_max_nits);
    w.u16(panel_min_millinits);
    w.u8(audio_channels);
    w.u8(audio_frame_ms_x10);
    w.u16(0);
    w.u32(features);
    w.u16(want_w);
    w.u16(want_h);
    w.u32(want_fps_mhz);
    w.u8(uint8_t(hdr_pref));
    w.u8(0);
    w.u16(panel_max_avg_nits);
    for (auto x : panel_primaries) w.u16(x);
    w.u16(hdr_sdr_white_pq_nits);
    w.u16(hdr_peak_pq_nits);
    return v;
}
ClientCaps ClientCaps::decode(const std::vector<uint8_t>& b) {
    Reader r(b.data(), b.size());
    ClientCaps c;
    c.display_w = r.u16();
    c.display_h = r.u16();
    c.refresh_mhz = r.u32();
    c.codec_mask = r.u32();
    c.max_decoders = r.u8();
    c.hdr = r.u8();
    c.max_datagram = r.u16();
    c.max_bitrate_kbps = r.u32();
    c.panel_max_nits = r.u16();
    c.panel_min_millinits = r.u16();
    c.audio_channels = r.u8();
    c.audio_frame_ms_x10 = r.u8();
    r.u16();
    c.features = r.u32();
    c.want_w = r.u16();
    c.want_h = r.u16();
    c.want_fps_mhz = r.u32();
    c.hdr_pref = HdrPref(r.u8());
    r.u8();
    c.panel_max_avg_nits = r.u16();
    for (auto& x : c.panel_primaries) x = r.u16();
    c.hdr_sdr_white_pq_nits = r.u16();  // older clients: body ends at 60 -> 0
    c.hdr_peak_pq_nits = r.u16();
    return c;
}

std::vector<uint8_t> StreamConfig::encode() const {
    std::vector<uint8_t> v;
    Writer w(v);
    w.u8(config_id);
    w.u8(uint8_t(codec));
    w.u8(bit_depth);
    w.u8(chroma);
    w.u16(width);
    w.u16(height);
    w.u32(fps_mhz);
    w.u32(bitrate_kbps);
    w.u8(uint8_t(stripe_mode));
    w.u8(stripe_count);
    w.u16(0);
    for (auto x : stripe_x) w.u16(x);
    w.u8(colour_primaries);
    w.u8(transfer);
    w.u8(matrix);
    w.u8(full_range);
    w.bytes(mastering.data(), mastering.size());
    w.u16(max_cll);
    w.u16(max_fall);
    w.u8(audio_codec);
    w.u8(audio_channels);
    w.u16(audio_frame_samples);
    w.u32(features);
    w.u8(uint8_t(dynamic_range));
    w.u8(0);
    w.u16(tonemap_max_nits);
    w.u16(tonemap_avg_nits);
    w.u16(tonemap_min_millinits);
    return v;
}
StreamConfig StreamConfig::decode(const std::vector<uint8_t>& b) {
    Reader r(b.data(), b.size());
    StreamConfig c;
    c.config_id = r.u8();
    c.codec = Codec(r.u8());
    c.bit_depth = r.u8();
    c.chroma = r.u8();
    c.width = r.u16();
    c.height = r.u16();
    c.fps_mhz = r.u32();
    c.bitrate_kbps = r.u32();
    c.stripe_mode = StripeMode(r.u8());
    c.stripe_count = r.u8();
    r.u16();
    for (auto& x : c.stripe_x) x = r.u16();
    c.colour_primaries = r.u8();
    c.transfer = r.u8();
    c.matrix = r.u8();
    c.full_range = r.u8();
    r.bytes(c.mastering.data(), c.mastering.size());
    c.max_cll = r.u16();
    c.max_fall = r.u16();
    c.audio_codec = r.u8();
    c.audio_channels = r.u8();
    c.audio_frame_samples = r.u16();
    c.features = r.u32();
    c.dynamic_range = DynamicRange(r.u8());
    r.u8();
    c.tonemap_max_nits = r.u16();
    c.tonemap_avg_nits = r.u16();
    c.tonemap_min_millinits = r.u16();
    return c;
}

std::array<uint8_t, 24> MasteringDisplay::pack() const {
    std::array<uint8_t, 24> b{};
    // SEI order G, B, R
    const int order[3] = {1, 2, 0};
    for (int i = 0; i < 3; ++i) {
        st16(&b[size_t(i) * 4], prim[size_t(order[i]) * 2]);
        st16(&b[size_t(i) * 4 + 2], prim[size_t(order[i]) * 2 + 1]);
    }
    st16(&b[12], prim[6]);
    st16(&b[14], prim[7]);
    st32(&b[16], max_lum);
    st32(&b[20], min_lum);
    return b;
}
MasteringDisplay MasteringDisplay::unpack(const std::array<uint8_t, 24>& b) {
    MasteringDisplay m;
    const int order[3] = {1, 2, 0};
    for (int i = 0; i < 3; ++i) {
        m.prim[size_t(order[i]) * 2] = ld16(&b[size_t(i) * 4]);
        m.prim[size_t(order[i]) * 2 + 1] = ld16(&b[size_t(i) * 4 + 2]);
    }
    m.prim[6] = ld16(&b[12]);
    m.prim[7] = ld16(&b[14]);
    m.max_lum = ld32(&b[16]);
    m.min_lum = ld32(&b[20]);
    return m;
}

std::vector<uint8_t> HdrMetadataMsg::encode() const {
    std::vector<uint8_t> v;
    Writer w(v);
    w.u8(config_id);
    w.u8(0);
    w.u16(0);
    w.u32(from_frame);
    w.bytes(mastering.data(), mastering.size());
    w.u16(max_cll);
    w.u16(max_fall);
    return v;
}
HdrMetadataMsg HdrMetadataMsg::decode(const std::vector<uint8_t>& b) {
    Reader r(b.data(), b.size());
    HdrMetadataMsg m;
    m.config_id = r.u8();
    r.u8();
    r.u16();
    m.from_frame = r.u32();
    r.bytes(m.mastering.data(), m.mastering.size());
    m.max_cll = r.u16();
    m.max_fall = r.u16();
    return m;
}

std::vector<uint8_t> FrameAck::encode() const {
    std::vector<uint8_t> v;
    Writer w(v);
    w.u32(newest_valid);
    w.u32(valid_bitmap);
    w.u32(complete_ts);
    return v;
}
FrameAck FrameAck::decode(const std::vector<uint8_t>& b) {
    Reader r(b.data(), b.size());
    FrameAck a;
    a.newest_valid = r.u32();
    a.valid_bitmap = r.u32();
    a.complete_ts = r.u32();
    return a;
}

std::vector<uint8_t> TrainReport::encode() const {
    std::vector<uint8_t> v;
    Writer w(v);
    w.u32(frame_id);
    w.u16(pkts_rx);
    w.u16(pkts_sent);
    w.u32(bytes_rx);
    w.u32(first_send);
    w.u32(last_send);
    w.u32(first_rx);
    w.u32(last_rx);
    w.u16(fec_used);
    w.u16(0);
    return v;
}
TrainReport TrainReport::decode(const std::vector<uint8_t>& b) {
    Reader r(b.data(), b.size());
    TrainReport t;
    t.frame_id = r.u32();
    t.pkts_rx = r.u16();
    t.pkts_sent = r.u16();
    t.bytes_rx = r.u32();
    t.first_send = r.u32();
    t.last_send = r.u32();
    t.first_rx = r.u32();
    t.last_rx = r.u32();
    t.fec_used = r.u16();
    return t;
}

std::vector<uint8_t> LossReport::encode() const {
    std::vector<uint8_t> v;
    Writer w(v);
    w.u32(highest_seq);
    w.u32(rx_total);
    w.u32(lost_total);
    w.u32(reordered_total);
    w.u16(max_burst);
    w.u16(interval_ms);
    w.u32(frames_lost_total);
    w.u32(frames_fec_recovered_total);
    return v;
}
LossReport LossReport::decode(const std::vector<uint8_t>& b) {
    Reader r(b.data(), b.size());
    LossReport l;
    l.highest_seq = r.u32();
    l.rx_total = r.u32();
    l.lost_total = r.u32();
    l.reordered_total = r.u32();
    l.max_burst = r.u16();
    l.interval_ms = r.u16();
    l.frames_lost_total = r.u32();
    l.frames_fec_recovered_total = r.u32();
    return l;
}

std::vector<uint8_t> encode_nack(const std::vector<NackEntry>& e) {
    std::vector<uint8_t> v;
    Writer w(v);
    size_t n = e.size() > 255 ? 255 : e.size();
    w.u8(uint8_t(n));
    for (size_t i = 0; i < n; ++i) {
        w.u32(e[i].frame_id);
        w.u8(e[i].stripe_id);
        w.u8(e[i].block_id);
        w.u16(0);
        w.u64(e[i].missing);
    }
    return v;
}
std::vector<NackEntry> decode_nack(const std::vector<uint8_t>& b) {
    Reader r(b.data(), b.size());
    std::vector<NackEntry> out;
    uint8_t n = r.u8();
    for (unsigned i = 0; i < n && r.remaining() >= 16; ++i) {
        NackEntry e;
        e.frame_id = r.u32();
        e.stripe_id = r.u8();
        e.block_id = r.u8();
        r.u16();
        e.missing = r.u64();
        out.push_back(e);
    }
    return out;
}

std::vector<uint8_t> ClockPing::encode() const {
    std::vector<uint8_t> v;
    Writer w(v);
    w.u32(ping_id);
    w.u64(t1);
    return v;
}
ClockPing ClockPing::decode(const std::vector<uint8_t>& b) {
    Reader r(b.data(), b.size());
    ClockPing p;
    p.ping_id = r.u32();
    p.t1 = r.u64();
    return p;
}
std::vector<uint8_t> ClockPong::encode() const {
    std::vector<uint8_t> v;
    Writer w(v);
    w.u32(ping_id);
    w.u64(t1);
    w.u64(t2);
    w.u64(t3);
    return v;
}
ClockPong ClockPong::decode(const std::vector<uint8_t>& b) {
    Reader r(b.data(), b.size());
    ClockPong p;
    p.ping_id = r.u32();
    p.t1 = r.u64();
    p.t2 = r.u64();
    p.t3 = r.u64();
    return p;
}

std::vector<uint8_t> ClientStats::encode() const {
    std::vector<uint8_t> v;
    Writer w(v);
    w.u32(frames_rx);
    w.u32(frames_decoded);
    w.u32(frames_presented);
    w.u32(frames_dropped);
    w.u32(frames_repeated);
    w.u16(decode_us_p50);
    w.u16(decode_us_p99);
    w.u16(net_us_p50);
    w.u16(present_late);
    w.i16(rssi_dbm);
    w.u16(link_mbps);
    w.u16(audio_underruns);
    w.u16(audio_buffer_ms_x10);
    return v;
}
ClientStats ClientStats::decode(const std::vector<uint8_t>& b) {
    Reader r(b.data(), b.size());
    ClientStats s;
    s.frames_rx = r.u32();
    s.frames_decoded = r.u32();
    s.frames_presented = r.u32();
    s.frames_dropped = r.u32();
    s.frames_repeated = r.u32();
    s.decode_us_p50 = r.u16();
    s.decode_us_p99 = r.u16();
    s.net_us_p50 = r.u16();
    s.present_late = r.u16();
    s.rssi_dbm = r.i16();
    s.link_mbps = r.u16();
    s.audio_underruns = r.u16();
    s.audio_buffer_ms_x10 = r.u16();
    return s;
}

std::vector<uint8_t> HostStats::encode() const {
    std::vector<uint8_t> v;
    Writer w(v);
    w.u32(target_bitrate_kbps);
    w.u32(actual_bitrate_kbps);
    w.u32(est_capacity_kbps);
    w.u16(fec_permille);
    w.u16(capture_us_p50);
    w.u16(encode_us_p50);
    w.u16(encode_us_p99);
    w.u16(send_us_p50);
    w.u16(nack_repairs);
    w.u32(frames_sent);
    w.u32(idr_count);
    w.i32(clock_offset_us);
    return v;
}
HostStats HostStats::decode(const std::vector<uint8_t>& b) {
    Reader r(b.data(), b.size());
    HostStats s;
    s.target_bitrate_kbps = r.u32();
    s.actual_bitrate_kbps = r.u32();
    s.est_capacity_kbps = r.u32();
    s.fec_permille = r.u16();
    s.capture_us_p50 = r.u16();
    s.encode_us_p50 = r.u16();
    s.encode_us_p99 = r.u16();
    s.send_us_p50 = r.u16();
    s.nack_repairs = r.u16();
    s.frames_sent = r.u32();
    s.idr_count = r.u32();
    s.clock_offset_us = r.i32();
    return s;
}

std::vector<uint8_t> FrameTiming::encode() const {
    std::vector<uint8_t> v;
    Writer w(v);
    w.u32(frame_id);
    w.u32(capture);
    w.u32(capture_done);
    w.u32(encode_start);
    w.u32(encode_end);
    w.u32(first_send);
    w.u32(last_send);
    w.u32(frame_bytes);
    w.u32(target_bitrate_kbps);
    return v;
}
FrameTiming FrameTiming::decode(const std::vector<uint8_t>& b) {
    Reader r(b.data(), b.size());
    FrameTiming t;
    t.frame_id = r.u32();
    t.capture = r.u32();
    t.capture_done = r.u32();
    t.encode_start = r.u32();
    t.encode_end = r.u32();
    t.first_send = r.u32();
    t.last_send = r.u32();
    t.frame_bytes = r.u32();
    t.target_bitrate_kbps = r.u32();
    return t;
}

std::vector<uint8_t> VsyncReport::encode() const {
    std::vector<uint8_t> v;
    Writer w(v);
    w.u64(last_vsync);
    w.u32(period_ns);
    w.i32(present_margin_us);
    return v;
}
VsyncReport VsyncReport::decode(const std::vector<uint8_t>& b) {
    Reader r(b.data(), b.size());
    VsyncReport s;
    s.last_vsync = r.u64();
    s.period_ns = r.u32();
    s.present_margin_us = r.i32();
    return s;
}

std::vector<uint8_t> DisplayLuminance::encode() const {
    std::vector<uint8_t> v;
    Writer w(v);
    w.u16(seq);
    w.u16(sdr_white_nits);
    w.u16(peak_nits);
    w.u16(min_millinits);
    w.u16(brightness_1e4);
    w.u8(flags);
    w.u8(0);
    return v;
}
DisplayLuminance DisplayLuminance::decode(const std::vector<uint8_t>& b) {
    Reader r(b.data(), b.size());
    DisplayLuminance d;
    d.seq = r.u16();
    d.sdr_white_nits = r.u16();
    d.peak_nits = r.u16();
    d.min_millinits = r.u16();
    d.brightness_1e4 = r.u16();
    d.flags = r.u8();
    return d;
}

std::vector<uint8_t> Rumble::encode() const {
    std::vector<uint8_t> v;
    Writer w(v);
    w.u8(pad_index);
    w.u8(0);
    w.u16(low);
    w.u16(high);
    w.u16(duration_ms);
    return v;
}
Rumble Rumble::decode(const std::vector<uint8_t>& b) {
    Reader r(b.data(), b.size());
    Rumble x;
    x.pad_index = r.u8();
    r.u8();
    x.low = r.u16();
    x.high = r.u16();
    x.duration_ms = r.u16();
    return x;
}

// ---------------------------------------------------------------- audio
std::vector<uint8_t> AudioPacket::encode() const {
    std::vector<uint8_t> v;
    Writer w(v);
    w.u32(audio_seq);
    w.u32(capture_ts);
    w.u8(codec);
    w.u8(channels);
    w.u16(frame_samples);
    w.u8(uint8_t(frames.empty() ? 0 : frames.size() - 1));
    w.u8(0);
    for (auto& f : frames) {
        w.u16(uint16_t(f.size()));
        w.bytes(f.data(), f.size());
    }
    return v;
}
std::optional<AudioPacket> AudioPacket::decode(const uint8_t* p, size_t n) {
    if (n < 16) return std::nullopt;
    Reader r(p, n);
    AudioPacket a;
    a.audio_seq = r.u32();
    a.capture_ts = r.u32();
    a.codec = r.u8();
    a.channels = r.u8();
    a.frame_samples = r.u16();
    uint8_t red = r.u8();
    r.u8();
    for (unsigned i = 0; i <= red; ++i) {
        if (r.remaining() < 2) return std::nullopt;
        uint16_t len = r.u16();
        if (r.remaining() < len) return std::nullopt;
        auto s = r.span(len);
        a.frames.emplace_back(s.begin(), s.end());
    }
    return a;
}

}  // namespace swag
