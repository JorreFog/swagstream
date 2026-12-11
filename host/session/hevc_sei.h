// Minimal HEVC Annex-B scan for the HDR10 static metadata SEI the encoder put on a key frame, so the
// STREAM_CONFIG / HDR_METADATA the client gets always matches the bitstream exactly.
#pragma once
#include <array>
#include <cstddef>
#include <cstdint>

namespace swag::host {

struct HevcHdrSei {
    bool has_mastering = false, has_cll = false;
    std::array<uint8_t, 24> mastering{};  // PROTOCOL §7.3 layout (G,B,R,W x/y, max, min; little-endian)
    uint16_t max_cll = 0, max_fall = 0;
};

// Scans prefix SEI NAL units (type 39) for payload 137 (mastering display colour volume) and 144 (content
// light level). Returns true if any was found.
bool parse_hevc_hdr_sei(const uint8_t* p, size_t n, HevcHdrSei& out);

}  // namespace swag::host
