#include "swag/fec.h"

#include <cstring>
#include <vector>

#include "cm256.h"

namespace swag::fec {

bool init() {
    static int rc = cm256_init();
    return rc == 0;
}

void encode_parity(int k, int m, int shard_bytes, const uint8_t* const* data, int parity_index, uint8_t* out) {
    init();
    cm256_encoder_params p{k, m, shard_bytes};
    cm256_block blocks[256];
    for (int i = 0; i < k; ++i) {
        blocks[i].Block = const_cast<uint8_t*>(data[i]);
        blocks[i].Index = uint8_t(i);
    }
    if (k == 1) {  // cm256 replicates for k == 1
        std::memcpy(out, data[0], size_t(shard_bytes));
        return;
    }
    cm256_encode_block(p, blocks, k + parity_index, out);
}

bool decode(int k, int m, int shard_bytes, uint8_t* const* shards, uint8_t* const* data_out) {
    init();
    cm256_encoder_params p{k, m, shard_bytes};
    cm256_block blocks[256];
    int n = 0;
    bool need = false;
    for (int i = 0; i < k; ++i) {
        if (shards[i]) {
            blocks[n].Block = shards[i];
            blocks[n].Index = uint8_t(i);
            ++n;
        } else {
            need = true;
        }
    }
    if (!need) return true;
    // Use parity shards (copied into scratch: cm256 decodes in place and may reassign indices).
    thread_local std::vector<uint8_t> scratch;
    int first_rec = n;
    std::vector<int> rec_slots;
    for (int i = k; i < k + m && n < k; ++i) {
        if (shards[i]) rec_slots.push_back(i), ++n;
    }
    if (n < k) return false;
    scratch.resize(rec_slots.size() * size_t(shard_bytes));
    for (size_t j = 0; j < rec_slots.size(); ++j) {
        uint8_t* buf = scratch.data() + j * size_t(shard_bytes);
        std::memcpy(buf, shards[rec_slots[j]], size_t(shard_bytes));
        blocks[first_rec + int(j)].Block = buf;
        blocks[first_rec + int(j)].Index = uint8_t(rec_slots[j]);
    }
    if (k > 1 && cm256_decode(p, blocks) != 0) return false;
    for (int j = first_rec; j < k; ++j) {
        int idx = (k == 1) ? 0 : blocks[j].Index;
        if (idx >= k) return false;
        std::memcpy(data_out[idx], blocks[j].Block, size_t(shard_bytes));
    }
    return true;
}

}  // namespace swag::fec
