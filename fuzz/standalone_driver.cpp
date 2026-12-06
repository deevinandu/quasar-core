// Runs a fuzz target without libFuzzer (any compiler; pair it with ASan/UBSan).
//
//   fuzz_x_smoke                    mutate the built-in seeds (QUASAR_FUZZ_ITERS, default 20000)
//   fuzz_x_smoke <file>...          replay inputs, e.g. crash reproducers from libFuzzer
//   fuzz_x_smoke --write-seeds DIR  write the seeds as a starting corpus for libFuzzer
//
// Mutations are deterministic (fixed RNG seed) so CI failures reproduce exactly.
#include "fuzz_common.h"

#include <algorithm>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <random>
#include <string>

static const uint8_t kInteresting[5] = {0, 1, 0x7F, 0x80, 0xFF};

static void mutate(std::vector<uint8_t>& d, std::mt19937& rng, const std::vector<std::vector<uint8_t>>& pool) {
    int ops = 1 + rng() % 8;
    for (int k = 0; k < ops; ++k) {
        switch (rng() % 7) {
            case 0: if (!d.empty()) d[rng() % d.size()] ^= (uint8_t)(1u << (rng() % 8)); break;  // bit flip
            case 1: if (!d.empty()) d[rng() % d.size()] = (uint8_t)rng(); break;                 // random byte
            case 2: if (!d.empty()) d[rng() % d.size()] = kInteresting[rng() % 5]; break;            // edge values
            case 3: if (!d.empty()) d.resize(rng() % d.size()); break;                           // truncate
            case 4: d.insert(d.begin() + (d.empty() ? 0 : rng() % d.size()), (uint8_t)rng()); break;
            case 5: if (d.size() > 1) d.erase(d.begin() + rng() % d.size()); break;
            case 6: {                                                                             // splice
                const auto& o = pool[rng() % pool.size()];
                if (!o.empty() && !d.empty()) {
                    size_t at = rng() % d.size(), from = rng() % o.size();
                    size_t n = std::min<size_t>(1 + rng() % 64, std::min(d.size() - at, o.size() - from));
                    std::copy(o.begin() + from, o.begin() + from + n, d.begin() + at);
                }
                break;
            }
        }
    }
}

int main(int argc, char** argv) {
    auto seeds = fuzz_seeds();

    if (argc == 3 && std::string(argv[1]) == "--write-seeds") {
        std::filesystem::create_directories(argv[2]);
        for (size_t i = 0; i < seeds.size(); ++i) {
            std::ofstream f(std::filesystem::path(argv[2]) / ("seed_" + std::to_string(i)), std::ios::binary);
            f.write((const char*)seeds[i].data(), (std::streamsize)seeds[i].size());
        }
        std::cout << "wrote " << seeds.size() << " seeds to " << argv[2] << std::endl;
        return 0;
    }

    if (argc > 1) {
        for (int i = 1; i < argc; ++i) {
            std::ifstream f(argv[i], std::ios::binary);
            std::vector<uint8_t> d((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
            LLVMFuzzerTestOneInput(d.data(), d.size());
        }
        std::cout << "replayed " << argc - 1 << " input(s)" << std::endl;
        return 0;
    }

    long iters = 20000;
    if (const char* e = std::getenv("QUASAR_FUZZ_ITERS")) iters = std::atol(e);
    std::mt19937 rng(0xC0FFEE);
    for (auto& s : seeds) LLVMFuzzerTestOneInput(s.data(), s.size());
    for (long i = 0; i < iters; ++i) {
        auto d = seeds[rng() % seeds.size()];
        mutate(d, rng, seeds);
        LLVMFuzzerTestOneInput(d.data(), d.size());
    }
    std::cout << "ran " << iters << " mutated inputs without a crash" << std::endl;
    return 0;
}
