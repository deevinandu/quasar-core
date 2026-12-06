#include "fec.h"

#include <cstring>

namespace {

// GF(2^8) with the polynomial x^8 + x^4 + x^3 + x^2 + 1 (0x11D)
struct GF {
    uint8_t exp[512];
    uint8_t log[256];
    uint8_t mul[256][256];

    GF() {
        int x = 1;
        for (int i = 0; i < 255; ++i) {
            exp[i] = (uint8_t)x;
            log[x] = (uint8_t)i;
            x <<= 1;
            if (x & 0x100) x ^= 0x11D;
        }
        for (int i = 255; i < 512; ++i) exp[i] = exp[i - 255];
        log[0] = 0;
        for (int a = 0; a < 256; ++a)
            for (int b = 0; b < 256; ++b)
                mul[a][b] = (a && b) ? exp[log[a] + log[b]] : 0;
    }
    uint8_t inv(uint8_t a) const { return exp[255 - log[a]]; }
};

const GF& gf() {
    static const GF table;
    return table;
}

// Cauchy coefficient for parity row j and data column i (k data shards)
uint8_t cauchy(int k, int j, int i) {
    return gf().inv((uint8_t)((k + j) ^ i));
}

// dst ^= c * src
void mul_add(uint8_t* dst, const uint8_t* src, uint8_t c, size_t len) {
    if (c == 0) return;
    const uint8_t* row = gf().mul[c];
    for (size_t n = 0; n < len; ++n) dst[n] ^= row[src[n]];
}

} // namespace

namespace fec {

void encode(const std::vector<const uint8_t*>& data, size_t len, std::vector<uint8_t*>& parity) {
    int k = (int)data.size();
    for (size_t j = 0; j < parity.size(); ++j) {
        std::memset(parity[j], 0, len);
        for (int i = 0; i < k; ++i) mul_add(parity[j], data[i], cauchy(k, (int)j, i), len);
    }
}

bool decode(int k, int m, size_t len, const std::vector<const uint8_t*>& shards,
            std::vector<uint8_t*>& out_data) {
    std::vector<int> missing, parity_rows;
    for (int i = 0; i < k; ++i) if (!shards[i]) missing.push_back(i);
    if (missing.empty()) return true;
    for (int j = 0; j < m && parity_rows.size() < missing.size(); ++j)
        if (shards[k + j]) parity_rows.push_back(j);
    const size_t e = missing.size();
    if (parity_rows.size() < e) return false;

    // Syndromes: parity_j minus the contribution of the data shards we have
    std::vector<std::vector<uint8_t>> syn(e, std::vector<uint8_t>(len));
    for (size_t r = 0; r < e; ++r) {
        int j = parity_rows[r];
        std::memcpy(syn[r].data(), shards[k + j], len);
        for (int i = 0; i < k; ++i)
            if (shards[i]) mul_add(syn[r].data(), shards[i], cauchy(k, j, i), len);
    }

    // Invert the e x e Cauchy submatrix A[r][c] = C[parity_rows[r]][missing[c]] (Gauss-Jordan)
    std::vector<std::vector<uint8_t>> a(e, std::vector<uint8_t>(2 * e, 0));
    for (size_t r = 0; r < e; ++r) {
        for (size_t c = 0; c < e; ++c) a[r][c] = cauchy(k, parity_rows[r], missing[c]);
        a[r][e + r] = 1;
    }
    const GF& g = gf();
    for (size_t col = 0; col < e; ++col) {
        size_t piv = col;
        while (piv < e && a[piv][col] == 0) ++piv;
        if (piv == e) return false; // cannot happen for a Cauchy matrix
        std::swap(a[piv], a[col]);
        uint8_t inv = g.inv(a[col][col]);
        for (auto& v : a[col]) v = g.mul[inv][v];
        for (size_t r = 0; r < e; ++r) {
            if (r == col || a[r][col] == 0) continue;
            uint8_t f = a[r][col];
            for (size_t c = 0; c < 2 * e; ++c) a[r][c] ^= g.mul[f][a[col][c]];
        }
    }

    // missing[c] = sum_r inv(A)[c][r] * syn[r]
    for (size_t c = 0; c < e; ++c) {
        uint8_t* dst = out_data[missing[c]];
        std::memset(dst, 0, len);
        for (size_t r = 0; r < e; ++r) mul_add(dst, syn[r].data(), a[c][e + r], len);
    }
    return true;
}

} // namespace fec
