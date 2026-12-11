// HEVC HDR SEI scan on the exact NAL units NVENC emitted for an HDR10 IDR (test pattern, 2026-12-11), plus an
// emulation-prevention case.
#include <cstdio>
#include <vector>

#include "session/hevc_sei.h"
#include "swag/protocol.h"
#include "swag/wire.h"

using namespace swag;

static int fails = 0;
#define CHECK(x) do { if (!(x)) { std::printf("FAIL %s:%d %s\n", __FILE__, __LINE__, #x); ++fails; } } while (0)

int main() {
    const std::vector<uint8_t> au = {
        0, 0, 0, 1, 0x40, 0x01, 0x0c, 0x01,                                      // VPS (truncated, ignored)
        0, 0, 0, 1, 0x4e, 0x01, 0x90, 0x04, 0x01, 0xa4, 0x00, 0xcb, 0x80,        // SEI 144: CLL 420 / 203
        0, 0, 0, 1, 0x4e, 0x01, 0x89, 0x18, 0x21, 0x34, 0x9b, 0xaa, 0x19, 0x96, 0x08, 0xfc, 0x8a, 0x48, 0x39, 0x08,
        0x3d, 0x13, 0x40, 0x42, 0x00, 0x40, 0x16, 0x40, 0x00, 0x00, 0x0c, 0x9e, 0x80,  // SEI 137: mastering
        0, 0, 0, 1, 0x26, 0x01, 0xaf, 0x48,                                      // IDR slice
        0, 0, 0, 1, 0x4e, 0x01, 0x90, 0x04, 0x00, 0x01, 0x00, 0x01, 0x80,        // SEI after VCL: must be ignored
    };
    host::HevcHdrSei s;
    CHECK(host::parse_hevc_hdr_sei(au.data(), au.size(), s));
    CHECK(s.has_cll && s.max_cll == 420 && s.max_fall == 203);
    CHECK(s.has_mastering);
    auto md = MasteringDisplay::unpack(s.mastering);
    CHECK(md.prim == kPrimariesBt2020);
    CHECK(md.max_lum == 4200000 && md.min_lum == 3230);

    // Emulation prevention: CLL 0x0000 / 0x0003 is coded as 00 00 03 00 03.
    const std::vector<uint8_t> epb = {0, 0, 1, 0x4e, 0x01, 0x90, 0x04, 0x00, 0x00, 0x03, 0x00, 0x03, 0x80,
                                      0, 0, 1, 0x26, 0x01};
    host::HevcHdrSei e;
    CHECK(host::parse_hevc_hdr_sei(epb.data(), epb.size(), e));
    CHECK(e.has_cll && e.max_cll == 0 && e.max_fall == 3 && !e.has_mastering);

    host::HevcHdrSei none;
    const std::vector<uint8_t> sdr = {0, 0, 0, 1, 0x40, 0x01, 0, 0, 0, 1, 0x26, 0x01, 0xaf};
    CHECK(!host::parse_hevc_hdr_sei(sdr.data(), sdr.size(), none));
    std::printf("%s (%d failures)\n", fails ? "FAILED" : "OK", fails);
    return fails ? 1 : 0;
}
