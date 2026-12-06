#ifndef QUASAR_FEC_H
#define QUASAR_FEC_H

// Systematic Reed-Solomon erasure code over GF(2^8) using a Cauchy matrix.
// A group of k equal-length data shards gets m parity shards; any k of the
// k+m shards recover the data. Requires k + m <= 256.

#include <cstddef>
#include <cstdint>
#include <vector>

namespace fec {

// parity[j] = sum_i C[j][i] * data[i]. Each data shard and parity shard has `len` bytes.
void encode(const std::vector<const uint8_t*>& data, size_t len, std::vector<uint8_t*>& parity);

// shards: k data then m parity pointers; null marks a missing shard.
// Missing data shards are written to `out_data[i]` (caller provides buffers for those).
// Returns false if fewer than k shards are present.
bool decode(int k, int m, size_t len, const std::vector<const uint8_t*>& shards,
            std::vector<uint8_t*>& out_data);

} // namespace fec

#endif // QUASAR_FEC_H
