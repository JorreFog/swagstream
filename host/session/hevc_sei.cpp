#include "hevc_sei.h"

#include <vector>

#include "swag/wire.h"

namespace swag::host {

static void parse_sei_rbsp(const std::vector<uint8_t>& r, HevcHdrSei& out) {
    size_t i = 2;  // skip the 2-byte NAL header
    while (i + 2 <= r.size()) {
        if (r[i] == 0x80 && i + 1 == r.size()) break;  // rbsp trailing bits
        uint32_t type = 0, size = 0;
        while (i < r.size() && r[i] == 0xFF) type += 255, ++i;
        if (i >= r.size()) return;
        type += r[i++];
        while (i < r.size() && r[i] == 0xFF) size += 255, ++i;
        if (i >= r.size()) return;
        size += r[i++];
        if (i + size > r.size()) return;
        const uint8_t* q = &r[i];
        auto be16 = [](const uint8_t* x) { return uint16_t((x[0] << 8) | x[1]); };
        auto be32 = [](const uint8_t* x) { return uint32_t(x[0]) << 24 | uint32_t(x[1]) << 16 | uint32_t(x[2]) << 8 | x[3]; };
        if (type == 137 && size >= 24) {
            for (int k = 0; k < 8; ++k) st16(&out.mastering[size_t(k) * 2], be16(q + k * 2));
            st32(&out.mastering[16], be32(q + 16));
            st32(&out.mastering[20], be32(q + 20));
            out.has_mastering = true;
        } else if (type == 144 && size >= 4) {
            out.max_cll = be16(q);
            out.max_fall = be16(q + 2);
            out.has_cll = true;
        }
        i += size;
    }
}

bool parse_hevc_hdr_sei(const uint8_t* p, size_t n, HevcHdrSei& out) {
    auto next_start = [&](size_t from) {
        for (size_t k = from; k + 3 <= n; ++k)
            if (p[k] == 0 && p[k + 1] == 0 && p[k + 2] == 1) return k;
        return n;
    };
    size_t s = next_start(0);
    while (s < n) {
        size_t nal = s + 3;
        size_t e = next_start(nal);
        size_t end = e;
        while (end > nal && p[end - 1] == 0) --end;  // trailing zero / 4-byte start code
        if (end > nal + 2) {
            int type = (p[nal] >> 1) & 0x3F;
            if (type == 39) {
                std::vector<uint8_t> r;
                r.reserve(end - nal);
                int zeros = 0;
                for (size_t k = nal; k < end; ++k) {  // remove emulation prevention bytes
                    if (zeros >= 2 && p[k] == 3) {
                        zeros = 0;
                        continue;
                    }
                    zeros = p[k] == 0 ? zeros + 1 : 0;
                    r.push_back(p[k]);
                }
                parse_sei_rbsp(r, out);
            } else if (type < 32) {
                break;  // first VCL NAL: prefix SEI comes before it
            }
        }
        s = e;
    }
    return out.has_mastering || out.has_cll;
}

}  // namespace swag::host
