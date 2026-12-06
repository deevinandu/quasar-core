#ifndef QUASAR_FUZZ_COMMON_H
#define QUASAR_FUZZ_COMMON_H

// Each fuzz target defines LLVMFuzzerTestOneInput (the libFuzzer entry point) and
// fuzz_seeds(), a few valid inputs used by the standalone driver to start mutating
// from (and written out as the starting corpus for libFuzzer runs).

#include <cstddef>
#include <cstdint>
#include <vector>

extern "C" int LLVMFuzzerTestOneInput(const uint8_t* data, size_t size);
std::vector<std::vector<uint8_t>> fuzz_seeds();

#endif // QUASAR_FUZZ_COMMON_H
