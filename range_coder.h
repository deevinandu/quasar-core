#ifndef QUASAR_RANGE_CODER_H
#define QUASAR_RANGE_CODER_H

// Adaptive binary range coder (LZMA-style). 11-bit probabilities, integer-only,
// so encoder and decoder behave identically on every platform.

#include <cstddef>
#include <cstdint>
#include <vector>

namespace rc {

constexpr int PROB_BITS = 11;
constexpr uint16_t PROB_INIT = 1 << (PROB_BITS - 1);
constexpr int ADAPT_SHIFT = 5;
constexpr uint32_t TOP = 1u << 24;

class Encoder {
public:
    std::vector<uint8_t> out;

    void bit(uint16_t& p, int b) {
        uint32_t bound = (range >> PROB_BITS) * p;
        if (!b) { range = bound; p += ((1 << PROB_BITS) - p) >> ADAPT_SHIFT; }
        else { low += bound; range -= bound; p -= p >> ADAPT_SHIFT; }
        while (range < TOP) { range <<= 8; shift_low(); }
    }

    // Equiprobable bit (no model)
    void direct(int b) {
        range >>= 1;
        if (b) low += range;
        while (range < TOP) { range <<= 8; shift_low(); }
    }

    void finish() { for (int i = 0; i < 5; ++i) shift_low(); }

private:
    void shift_low() {
        if ((uint32_t)low < 0xFF000000u || (low >> 32) != 0) {
            uint8_t carry = (uint8_t)(low >> 32);
            uint8_t temp = cache;
            do { out.push_back((uint8_t)(temp + carry)); temp = 0xFF; } while (--cache_size != 0);
            cache = (uint8_t)((uint32_t)low >> 24);
        }
        cache_size++;
        low = (uint32_t)low << 8;
    }
    uint64_t low = 0;
    uint32_t range = 0xFFFFFFFFu;
    uint8_t cache = 0;
    uint64_t cache_size = 1;
};

class Decoder {
public:
    Decoder(const uint8_t* data, size_t len) : p(data), end(data + len) {
        for (int i = 0; i < 5; ++i) code = (code << 8) | next();
    }

    int bit(uint16_t& prob) {
        uint32_t bound = (range >> PROB_BITS) * prob;
        int b;
        if (code < bound) { range = bound; prob += ((1 << PROB_BITS) - prob) >> ADAPT_SHIFT; b = 0; }
        else { code -= bound; range -= bound; prob -= prob >> ADAPT_SHIFT; b = 1; }
        while (range < TOP) { range <<= 8; code = (code << 8) | next(); }
        return b;
    }

    int direct() {
        range >>= 1;
        int b = 0;
        if (code >= range) { code -= range; b = 1; }
        while (range < TOP) { range <<= 8; code = (code << 8) | next(); }
        return b;
    }

    // True if the decoder consumed far more bytes than the stream holds (corrupt input).
    bool overrun() const { return overread > 8; }

private:
    uint8_t next() {
        if (p < end) return *p++;
        overread++;
        return 0;
    }
    const uint8_t* p;
    const uint8_t* end;
    uint32_t code = 0;
    uint32_t range = 0xFFFFFFFFu;
    size_t overread = 0;
};

} // namespace rc

#endif // QUASAR_RANGE_CODER_H
