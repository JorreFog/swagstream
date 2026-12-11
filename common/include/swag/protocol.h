// swagstream wire protocol structures. Mirrors docs/design/PROTOCOL.md (wire version 1).
// Every struct has encode(Writer&) and decode(Reader&) with the append-only extension rule.
#pragma once
#include <array>
#include <cstdint>
#include <optional>
#include <string>
#include <vector>

#include "swag/wire.h"

namespace swag {

constexpr uint8_t kWireVersion = 1;
constexpr uint16_t kDefaultMediaPort = 9900;
constexpr uint16_t kDefaultDiscoveryPort = 9901;
constexpr size_t kDefaultMaxDatagram = 1472;
constexpr size_t kOuterHeaderSize = 16;
constexpr size_t kAeadTagSize = 16;
constexpr size_t kAeadOverhead = kOuterHeaderSize + kAeadTagSize;
constexpr size_t kVideoHeaderSize = 28;
constexpr size_t kMaxDataShardsPerBlock = 128;
constexpr size_t kMaxShardsPerBlock = 255;

using Id16 = std::array<uint8_t, 16>;
using Key32 = std::array<uint8_t, 32>;

enum class PacketType : uint8_t {
    ClientHello = 0x01,
    HostHello = 0x02,
    HelloReject = 0x03,
    PairStart = 0x10,
    PairChallenge = 0x11,
    PairResponse = 0x12,
    PairConfirm = 0x13,
    PairFail = 0x14,
    Video = 0x20,
    Audio = 0x21,
    Input = 0x22,
    Control = 0x23,
    Probe = 0x24,
};

inline bool is_encrypted(PacketType t) {
    return t == PacketType::Video || t == PacketType::Audio || t == PacketType::Input || t == PacketType::Control ||
           t == PacketType::Probe;
}

namespace pflags {
constexpr uint16_t kFromInputSocket = 1u << 0;
constexpr uint16_t kRetransmit = 1u << 15;
}  // namespace pflags

enum class Cipher : uint8_t { None = 0, Aes256Gcm = 1, ChaCha20Poly1305 = 2 };

enum class Codec : uint8_t { None = 0, Hevc = 1, Av1 = 2, H264 = 3, PyroWave = 4 };

// DSCP code points (PROTOCOL.md §10).
namespace dscp {
constexpr int kVideo = 34;  // AF41
constexpr int kAudio = 46;  // EF
constexpr int kInput = 48;  // CS6
constexpr int kControl = 48;
}  // namespace dscp

struct OuterHeader {
    uint8_t version = kWireVersion;
    PacketType type = PacketType::Control;
    uint16_t flags = 0;
    uint32_t session_id = 0;
    uint32_t seq = 0;
    uint32_t send_ts = 0;

    void encode(uint8_t* out) const;  // writes kOuterHeaderSize bytes
    static std::optional<OuterHeader> decode(const uint8_t* p, size_t n);
};

// ---------------------------------------------------------------- handshake (§3)
struct ClientHello {
    uint8_t min_version = kWireVersion, max_version = kWireVersion;
    uint8_t cipher_mask = 0x3;
    Id16 client_id{};
    Id16 client_random{};
    Key32 client_eph{};
    std::array<uint8_t, 16> mac{};
    static constexpr size_t kBodySize = 84;
    static constexpr size_t kMacOffset = 68;
    void encode(Writer& w) const;
    static std::optional<ClientHello> decode(Reader& r);
};

struct HostHello {
    uint8_t version = kWireVersion;
    Cipher cipher = Cipher::Aes256Gcm;
    Id16 host_id{};
    Id16 host_random{};
    Key32 host_eph{};
    std::array<uint8_t, 16> mac{};
    static constexpr size_t kBodySize = 84;
    static constexpr size_t kMacOffset = 68;
    void encode(Writer& w) const;
    static std::optional<HostHello> decode(Reader& r);
};

enum class RejectReason : uint8_t { NotPaired = 1, BadMac = 2, Version = 3, Busy = 4 };

// ---------------------------------------------------------------- pairing (§4)
struct PairStart {
    Id16 client_id{};
    Id16 client_random{};
    std::string name;
    void encode(Writer& w) const;
    static std::optional<PairStart> decode(Reader& r);
};
struct PairChallenge {
    Id16 host_id{};
    Id16 host_random{};
    Key32 ya{};
    std::string name;
    void encode(Writer& w) const;
    static std::optional<PairChallenge> decode(Reader& r);
};
struct PairResponse {
    Key32 yb{};
    Key32 conf_c{};
    void encode(Writer& w) const;
    static std::optional<PairResponse> decode(Reader& r);
};
enum class PairFailReason : uint8_t { WrongPin = 1, Expired = 2, RateLimited = 3, Disabled = 4 };

// ---------------------------------------------------------------- discovery (§5)
struct DiscoveryProbe {
    uint8_t version = kWireVersion;
    Id16 client_id{};
    std::vector<uint8_t> encode() const;
    static std::optional<DiscoveryProbe> decode(const uint8_t* p, size_t n);
};
struct DiscoveryAnnounce {
    uint8_t version = kWireVersion;
    uint16_t media_port = kDefaultMediaPort;
    Id16 host_id{};
    uint8_t min_version = kWireVersion, max_version = kWireVersion;
    bool paired = false;
    std::string name;
    std::vector<uint8_t> encode() const;
    static std::optional<DiscoveryAnnounce> decode(const uint8_t* p, size_t n);
};

// ---------------------------------------------------------------- video (§6)
namespace vflags {
constexpr uint8_t kKeyframe = 1u << 0;
constexpr uint8_t kLastStripe = 1u << 1;
constexpr uint8_t kParamSets = 1u << 2;
constexpr uint8_t kPriority = 1u << 3;
}  // namespace vflags

struct VideoHeader {
    uint32_t frame_id = 0;
    uint8_t stripe_id = 0, stripe_count = 1;
    uint8_t block_id = 0, block_count = 1;
    uint8_t shard_index = 0, k = 0, m = 0;
    uint8_t config_id = 0;
    uint32_t block_bytes = 0;
    uint32_t stripe_bytes = 0;
    uint32_t capture_ts = 0;
    uint16_t ref_delta = 0;
    uint8_t vflags = 0;
    Codec codec = Codec::Hevc;
    void encode(uint8_t* out) const;  // kVideoHeaderSize bytes
    static std::optional<VideoHeader> decode(const uint8_t* p, size_t n);
};

// ---------------------------------------------------------------- control (§7)
enum class MsgType : uint8_t {
    CtrlAck = 0x01,
    ClientCaps = 0x02,
    StreamConfig = 0x03,
    Start = 0x04,
    Bye = 0x05,
    RequestConfig = 0x06,
    RequestIdr = 0x07,
    Keepalive = 0x08,
    HdrMetadata = 0x09,
    DisplayLuminance = 0x0A,
    FrameAck = 0x10,
    TrainReport = 0x11,
    LossReport = 0x12,
    Nack = 0x13,
    ClockPing = 0x14,
    ClockPong = 0x15,
    ClientStats = 0x16,
    HostStats = 0x17,
    FrameTiming = 0x18,
    VsyncReport = 0x19,
    Rumble = 0x20,
    PadLed = 0x21,
};

namespace mflags {
constexpr uint8_t kReliable = 1u << 0;
}

struct ControlMsg {
    MsgType type{};
    uint8_t flags = 0;
    uint32_t msg_id = 0;  // valid if reliable
    std::vector<uint8_t> body;
    bool reliable() const { return flags & mflags::kReliable; }
};

// Appends one message to a CONTROL payload.
void append_control_msg(std::vector<uint8_t>& payload, MsgType type, bool reliable, uint32_t msg_id,
                        const std::vector<uint8_t>& body);
// Parses a CONTROL payload into messages. Returns false on a malformed payload.
bool parse_control_payload(const uint8_t* p, size_t n, std::vector<ControlMsg>& out);

namespace feat {
constexpr uint32_t kNack = 1u << 0;
constexpr uint32_t kFrameAckRef = 1u << 1;
constexpr uint32_t kColumnStripes = 1u << 2;
constexpr uint32_t kSlicesInAu = 1u << 3;
constexpr uint32_t kPhaseAlign = 1u << 4;
constexpr uint32_t kAudioRedundancy = 1u << 5;
constexpr uint32_t kTouch = 1u << 6;
constexpr uint32_t kMotion = 1u << 7;
}  // namespace feat

namespace codecbit {
constexpr uint32_t kHevcMain = 1u << 0;
constexpr uint32_t kHevcMain10 = 1u << 1;
constexpr uint32_t kAv1Main = 1u << 2;
constexpr uint32_t kAv1Main10 = 1u << 3;
constexpr uint32_t kH264High = 1u << 4;
constexpr uint32_t kPyroWave420 = 1u << 5;
constexpr uint32_t kPyroWave444 = 1u << 6;
}  // namespace codecbit

// ClientCaps::hdr bits (display HDR types, from Display.getHdrCapabilities().getSupportedHdrTypes()).
namespace hdrbit {
constexpr uint8_t kHdr10 = 1u << 0;
constexpr uint8_t kHlg = 1u << 1;
constexpr uint8_t kHdr10Plus = 1u << 2;
constexpr uint8_t kDolbyVision = 1u << 3;
}  // namespace hdrbit

enum class HdrPref : uint8_t { Auto = 0, On = 1, Off = 2 };
enum class DynamicRange : uint8_t { Sdr = 0, Hdr10Pq = 1, Hlg = 2 };

// CIE 1931 chromaticities in 0.00002 units (as in the HEVC mastering display SEI): R, G, B, white as (x, y).
using Chromaticities = std::array<uint16_t, 8>;
constexpr Chromaticities kPrimariesBt709 = {32000, 16500, 15000, 30000, 7500, 3000, 15635, 16450};
constexpr Chromaticities kPrimariesP3D65 = {34000, 16000, 13250, 34500, 7500, 3000, 15635, 16450};
constexpr Chromaticities kPrimariesBt2020 = {35400, 14600, 8500, 39850, 6550, 2300, 15635, 16450};

// SMPTE ST 2086 mastering display colour volume, 24 B wire/SEI order: G, B, R (x, y) u16, white (x, y) u16,
// u32 max_lum, u32 min_lum (0.0001 cd/m2). Note: SEI order is G, B, R; Chromaticities above is R, G, B.
struct MasteringDisplay {
    Chromaticities prim = kPrimariesP3D65;  // R, G, B, W
    uint32_t max_lum = 0;                   // 0.0001 cd/m2
    uint32_t min_lum = 0;
    std::array<uint8_t, 24> pack() const;
    static MasteringDisplay unpack(const std::array<uint8_t, 24>& b);
    bool empty() const { return max_lum == 0; }
};

struct ClientCaps {
    uint16_t display_w = 1920, display_h = 1080;
    uint32_t refresh_mhz = 120000;
    uint32_t codec_mask = codecbit::kHevcMain | codecbit::kHevcMain10;
    uint8_t max_decoders = 1;
    uint8_t hdr = 0;
    uint16_t max_datagram = kDefaultMaxDatagram;
    uint32_t max_bitrate_kbps = 0;
    uint16_t panel_max_nits = 0;
    uint16_t panel_min_millinits = 0;
    uint8_t audio_channels = 2;
    uint8_t audio_frame_ms_x10 = 50;
    uint32_t features = 0;
    uint16_t want_w = 0, want_h = 0;
    uint32_t want_fps_mhz = 0;
    // HDR (appended in v0.2; zero = unknown). hdr = hdrbit mask; panel_max_nits = peak; panel_min_millinits = min.
    HdrPref hdr_pref = HdrPref::Auto;            // user setting on the client
    uint16_t panel_max_avg_nits = 0;             // max frame-average luminance
    Chromaticities panel_primaries{};            // display gamut (R, G, B, W), 0 = unknown
    // HDR display target (offset 60, appended 2026-12; 0 = unknown -> host default). PQ level that the client shows
    // as bright as the user's SDR white, and the PQ peak to map to. Re-sent with update_caps() when they change;
    // the host applies them like DISPLAY_LUMINANCE (live, no IDR).
    uint16_t hdr_sdr_white_pq_nits = 0, hdr_peak_pq_nits = 0;
    std::vector<uint8_t> encode() const;
    static ClientCaps decode(const std::vector<uint8_t>& b);
};

enum class StripeMode : uint8_t { WholeFrame = 0, SlicesInAu = 1, ColumnStripes = 2 };

struct StreamConfig {
    uint8_t config_id = 1;
    Codec codec = Codec::Hevc;
    uint8_t bit_depth = 8;
    uint8_t chroma = 0;
    uint16_t width = 1920, height = 1080;
    uint32_t fps_mhz = 120000;
    uint32_t bitrate_kbps = 80000;
    StripeMode stripe_mode = StripeMode::WholeFrame;
    uint8_t stripe_count = 1;
    std::array<uint16_t, 8> stripe_x{};
    uint8_t colour_primaries = 1, transfer = 1, matrix = 1, full_range = 0;  // BT.709 limited
    std::array<uint8_t, 24> mastering{};
    uint16_t max_cll = 0, max_fall = 0;
    uint8_t audio_codec = 1, audio_channels = 2;
    uint16_t audio_frame_samples = 240;
    uint32_t features = 0;
    // HDR (appended in v0.2)
    DynamicRange dynamic_range = DynamicRange::Sdr;
    uint16_t tonemap_max_nits = 0;     // host tone-maps content to this peak (client panel peak); 0 = none
    uint16_t tonemap_avg_nits = 0;
    uint16_t tonemap_min_millinits = 0;
    bool hdr() const { return dynamic_range != DynamicRange::Sdr; }
    std::vector<uint8_t> encode() const;
    static StreamConfig decode(const std::vector<uint8_t>& b);
};

struct FrameAck {
    uint32_t newest_valid = 0;
    uint32_t valid_bitmap = 0;
    uint32_t complete_ts = 0;
    std::vector<uint8_t> encode() const;
    static FrameAck decode(const std::vector<uint8_t>& b);
};

struct TrainReport {
    uint32_t frame_id = 0;
    uint16_t pkts_rx = 0, pkts_sent = 0;
    uint32_t bytes_rx = 0;
    uint32_t first_send = 0, last_send = 0;
    uint32_t first_rx = 0, last_rx = 0;
    uint16_t fec_used = 0;
    std::vector<uint8_t> encode() const;
    static TrainReport decode(const std::vector<uint8_t>& b);
};

struct LossReport {
    uint32_t highest_seq = 0, rx_total = 0, lost_total = 0, reordered_total = 0;
    uint16_t max_burst = 0, interval_ms = 0;
    uint32_t frames_lost_total = 0, frames_fec_recovered_total = 0;
    std::vector<uint8_t> encode() const;
    static LossReport decode(const std::vector<uint8_t>& b);
};

struct NackEntry {
    uint32_t frame_id = 0;
    uint8_t stripe_id = 0, block_id = 0;
    uint64_t missing = 0;
};
std::vector<uint8_t> encode_nack(const std::vector<NackEntry>& v);
std::vector<NackEntry> decode_nack(const std::vector<uint8_t>& b);

struct ClockPing {
    uint32_t ping_id = 0;
    uint64_t t1 = 0;
    std::vector<uint8_t> encode() const;
    static ClockPing decode(const std::vector<uint8_t>& b);
};
struct ClockPong {
    uint32_t ping_id = 0;
    uint64_t t1 = 0, t2 = 0, t3 = 0;
    std::vector<uint8_t> encode() const;
    static ClockPong decode(const std::vector<uint8_t>& b);
};

struct ClientStats {
    uint32_t frames_rx = 0, frames_decoded = 0, frames_presented = 0, frames_dropped = 0, frames_repeated = 0;
    uint16_t decode_us_p50 = 0, decode_us_p99 = 0, net_us_p50 = 0, present_late = 0;
    int16_t rssi_dbm = 0;
    uint16_t link_mbps = 0, audio_underruns = 0, audio_buffer_ms_x10 = 0;
    std::vector<uint8_t> encode() const;
    static ClientStats decode(const std::vector<uint8_t>& b);
};

struct HostStats {
    uint32_t target_bitrate_kbps = 0, actual_bitrate_kbps = 0, est_capacity_kbps = 0;
    uint16_t fec_permille = 0, capture_us_p50 = 0, encode_us_p50 = 0, encode_us_p99 = 0, send_us_p50 = 0;
    uint16_t nack_repairs = 0;
    uint32_t frames_sent = 0, idr_count = 0;
    int32_t clock_offset_us = 0;
    std::vector<uint8_t> encode() const;
    static HostStats decode(const std::vector<uint8_t>& b);
};

struct FrameTiming {
    uint32_t frame_id = 0;
    uint32_t capture = 0, capture_done = 0, encode_start = 0, encode_end = 0, first_send = 0, last_send = 0;
    uint32_t frame_bytes = 0, target_bitrate_kbps = 0;
    std::vector<uint8_t> encode() const;
    static FrameTiming decode(const std::vector<uint8_t>& b);
};

struct VsyncReport {
    uint64_t last_vsync = 0;
    uint32_t period_ns = 0;
    int32_t present_margin_us = 0;
    std::vector<uint8_t> encode() const;
    static VsyncReport decode(const std::vector<uint8_t>& b);
};

// HDR_METADATA (h->c, reliable): static HDR metadata changed inside the current config (no new decoder config).
struct HdrMetadataMsg {
    uint8_t config_id = 0;
    uint32_t from_frame = 0;               // first frame (IDR or not) carrying the new SEI
    std::array<uint8_t, 24> mastering{};   // MasteringDisplay::pack()
    uint16_t max_cll = 0, max_fall = 0;
    std::vector<uint8_t> encode() const;
    static HdrMetadataMsg decode(const std::vector<uint8_t>& b);
};

// DISPLAY_LUMINANCE (c->h, reliable): what the client panel shows *right now* (brightness slider, ambient
// boost), in PQ signal nits. Sent when it changes (the host keeps only the newest seq and applies at most every
// 200 ms, without an IDR). sdr_white_nits = the PQ level that looks as bright as the user's SDR white at the current
// brightness: the host maps the content's reference white (203 nits) there. peak_nits = highest PQ level that still
// gets brighter (tone-map target); 0 = keep the CLIENT_CAPS panel peak.
struct DisplayLuminance {
    uint16_t seq = 0;
    uint16_t sdr_white_nits = 0;
    uint16_t peak_nits = 0;
    uint16_t min_millinits = 0;
    uint16_t brightness_1e4 = 0;  // slider position x 10000 (informational)
    uint8_t flags = 0;            // bit0: still changing (slider moving)
    std::vector<uint8_t> encode() const;
    static DisplayLuminance decode(const std::vector<uint8_t>& b);
};

struct Rumble {
    uint8_t pad_index = 0;
    uint16_t low = 0, high = 0, duration_ms = 0;
    std::vector<uint8_t> encode() const;
    static Rumble decode(const std::vector<uint8_t>& b);
};

enum class ByeReason : uint8_t { User = 0, Timeout = 1, Replaced = 2, Error = 3, HostShutdown = 4 };

// ---------------------------------------------------------------- audio (§9)
struct AudioPacket {
    uint32_t audio_seq = 0;
    uint32_t capture_ts = 0;
    uint8_t codec = 1;
    uint8_t channels = 2;
    uint16_t frame_samples = 240;
    // frames[0] = audio_seq, frames[i] = audio_seq - i (redundant copies)
    std::vector<std::vector<uint8_t>> frames;
    std::vector<uint8_t> encode() const;
    static std::optional<AudioPacket> decode(const uint8_t* p, size_t n);
};

}  // namespace swag
