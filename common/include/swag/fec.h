// Systematic Reed-Solomon (Cauchy, GF(2^8)) over equal-size shards, via cm256 (BSD-3, vendored).
#pragma once
#include <cstddef>
#include <cstdint>

namespace swag::fec {

bool init();  // idempotent
// Computes parity shard `parity_index` (0..m-1) of a block with k data shards of `shard_bytes` each.
// data[i] points to data shard i. out receives shard_bytes bytes.
void encode_parity(int k, int m, int shard_bytes, const uint8_t* const* data, int parity_index, uint8_t* out);
// Recovers missing data shards in place. shards[i] (i < k + m) points to shard i's buffer or nullptr if missing.
// Missing data shards must still have a writable buffer in data_out[i] (i < k). Returns false if fewer than k shards.
bool decode(int k, int m, int shard_bytes, uint8_t* const* shards, uint8_t* const* data_out);

}  // namespace swag::fec
