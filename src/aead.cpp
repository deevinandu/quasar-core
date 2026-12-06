#include "aead.h"
#include "chacha.h"

#include <cstring>
#include <stdexcept>

#if defined(_WIN32)
    #include <windows.h>
    #include <bcrypt.h>
    #pragma comment(lib, "bcrypt.lib")
#elif defined(__linux__)
    #include <sys/random.h>
    #include <cerrno>
#else
    #include <unistd.h>
    #if defined(__APPLE__)
        #include <sys/random.h> // getentropy
    #endif
#endif

// --- Poly1305 (26-bit limb implementation, after poly1305-donna-32) ---

static inline uint32_t le32(const uint8_t* p) {
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static inline void store_le32(uint8_t* p, uint32_t v) {
    p[0] = v & 0xFF; p[1] = (v >> 8) & 0xFF; p[2] = (v >> 16) & 0xFF; p[3] = (v >> 24) & 0xFF;
}

static inline void store_le64(uint8_t* p, uint64_t v) {
    for (int i = 0; i < 8; ++i) p[i] = (v >> (8 * i)) & 0xFF;
}

Poly1305::Poly1305(const uint8_t key[32]) {
    // r is clamped as required by the spec
    r[0] = (le32(key + 0)) & 0x3ffffff;
    r[1] = (le32(key + 3) >> 2) & 0x3ffff03;
    r[2] = (le32(key + 6) >> 4) & 0x3ffc0ff;
    r[3] = (le32(key + 9) >> 6) & 0x3f03fff;
    r[4] = (le32(key + 12) >> 8) & 0x00fffff;
    for (auto& x : h) x = 0;
    for (int i = 0; i < 4; ++i) pad[i] = le32(key + 16 + 4 * i);
}

void Poly1305::blocks(const uint8_t* m, size_t len, uint32_t hibit) {
    const uint32_t r0 = r[0], r1 = r[1], r2 = r[2], r3 = r[3], r4 = r[4];
    const uint32_t s1 = r1 * 5, s2 = r2 * 5, s3 = r3 * 5, s4 = r4 * 5;
    uint32_t h0 = h[0], h1 = h[1], h2 = h[2], h3 = h[3], h4 = h[4];

    while (len >= 16) {
        h0 += (le32(m + 0)) & 0x3ffffff;
        h1 += (le32(m + 3) >> 2) & 0x3ffffff;
        h2 += (le32(m + 6) >> 4) & 0x3ffffff;
        h3 += (le32(m + 9) >> 6) & 0x3ffffff;
        h4 += (le32(m + 12) >> 8) | hibit;

        uint64_t d0 = (uint64_t)h0 * r0 + (uint64_t)h1 * s4 + (uint64_t)h2 * s3 + (uint64_t)h3 * s2 + (uint64_t)h4 * s1;
        uint64_t d1 = (uint64_t)h0 * r1 + (uint64_t)h1 * r0 + (uint64_t)h2 * s4 + (uint64_t)h3 * s3 + (uint64_t)h4 * s2;
        uint64_t d2 = (uint64_t)h0 * r2 + (uint64_t)h1 * r1 + (uint64_t)h2 * r0 + (uint64_t)h3 * s4 + (uint64_t)h4 * s3;
        uint64_t d3 = (uint64_t)h0 * r3 + (uint64_t)h1 * r2 + (uint64_t)h2 * r1 + (uint64_t)h3 * r0 + (uint64_t)h4 * s4;
        uint64_t d4 = (uint64_t)h0 * r4 + (uint64_t)h1 * r3 + (uint64_t)h2 * r2 + (uint64_t)h3 * r1 + (uint64_t)h4 * r0;

        uint32_t c;
        c = (uint32_t)(d0 >> 26); h0 = (uint32_t)d0 & 0x3ffffff;
        d1 += c; c = (uint32_t)(d1 >> 26); h1 = (uint32_t)d1 & 0x3ffffff;
        d2 += c; c = (uint32_t)(d2 >> 26); h2 = (uint32_t)d2 & 0x3ffffff;
        d3 += c; c = (uint32_t)(d3 >> 26); h3 = (uint32_t)d3 & 0x3ffffff;
        d4 += c; c = (uint32_t)(d4 >> 26); h4 = (uint32_t)d4 & 0x3ffffff;
        h0 += c * 5; c = h0 >> 26; h0 &= 0x3ffffff;
        h1 += c;

        m += 16;
        len -= 16;
    }
    h[0] = h0; h[1] = h1; h[2] = h2; h[3] = h3; h[4] = h4;
}

void Poly1305::update(const uint8_t* data, size_t len) {
    if (buf_len) {
        size_t want = 16 - buf_len;
        if (want > len) want = len;
        std::memcpy(buf + buf_len, data, want);
        buf_len += want; data += want; len -= want;
        if (buf_len < 16) return;
        blocks(buf, 16, 1u << 24);
        buf_len = 0;
    }
    size_t full = len & ~(size_t)15;
    if (full) { blocks(data, full, 1u << 24); data += full; len -= full; }
    if (len) { std::memcpy(buf, data, len); buf_len = len; }
}

void Poly1305::finish(uint8_t tag[16]) {
    if (buf_len) {
        buf[buf_len] = 1;
        for (size_t i = buf_len + 1; i < 16; ++i) buf[i] = 0;
        blocks(buf, 16, 0);
    }

    uint32_t h0 = h[0], h1 = h[1], h2 = h[2], h3 = h[3], h4 = h[4], c;
    c = h1 >> 26; h1 &= 0x3ffffff;
    h2 += c; c = h2 >> 26; h2 &= 0x3ffffff;
    h3 += c; c = h3 >> 26; h3 &= 0x3ffffff;
    h4 += c; c = h4 >> 26; h4 &= 0x3ffffff;
    h0 += c * 5; c = h0 >> 26; h0 &= 0x3ffffff;
    h1 += c;

    // compute h - p and select it if h >= p (constant time)
    uint32_t g0 = h0 + 5; c = g0 >> 26; g0 &= 0x3ffffff;
    uint32_t g1 = h1 + c; c = g1 >> 26; g1 &= 0x3ffffff;
    uint32_t g2 = h2 + c; c = g2 >> 26; g2 &= 0x3ffffff;
    uint32_t g3 = h3 + c; c = g3 >> 26; g3 &= 0x3ffffff;
    uint32_t g4 = h4 + c - (1u << 26);

    uint32_t mask = (g4 >> 31) - 1;
    g0 &= mask; g1 &= mask; g2 &= mask; g3 &= mask; g4 &= mask;
    mask = ~mask;
    h0 = (h0 & mask) | g0; h1 = (h1 & mask) | g1; h2 = (h2 & mask) | g2;
    h3 = (h3 & mask) | g3; h4 = (h4 & mask) | g4;

    h0 = (h0 | (h1 << 26));
    h1 = ((h1 >> 6) | (h2 << 20));
    h2 = ((h2 >> 12) | (h3 << 14));
    h3 = ((h3 >> 18) | (h4 << 8));

    uint64_t f;
    f = (uint64_t)h0 + pad[0];             h0 = (uint32_t)f;
    f = (uint64_t)h1 + pad[1] + (f >> 32); h1 = (uint32_t)f;
    f = (uint64_t)h2 + pad[2] + (f >> 32); h2 = (uint32_t)f;
    f = (uint64_t)h3 + pad[3] + (f >> 32); h3 = (uint32_t)f;

    store_le32(tag + 0, h0); store_le32(tag + 4, h1);
    store_le32(tag + 8, h2); store_le32(tag + 12, h3);

    // wipe state
    std::memset(r, 0, sizeof(r)); std::memset(h, 0, sizeof(h));
    std::memset(pad, 0, sizeof(pad)); std::memset(buf, 0, sizeof(buf));
}

// --- ChaCha20-Poly1305 AEAD ---

static void compute_tag(const uint8_t key[32], const uint8_t nonce[12],
                        const uint8_t* aad, size_t aad_len,
                        const uint8_t* ct, size_t ct_len, uint8_t tag[16]) {
    // One-time Poly1305 key = first 32 bytes of the ChaCha20 block with counter 0
    std::vector<uint8_t> otk(64, 0);
    ChaCha20::process(otk, key, nonce, 0);

    static const uint8_t zeros[16] = {0};
    Poly1305 mac(otk.data());
    mac.update(aad, aad_len);
    if (aad_len % 16) mac.update(zeros, 16 - aad_len % 16);
    mac.update(ct, ct_len);
    if (ct_len % 16) mac.update(zeros, 16 - ct_len % 16);
    uint8_t lens[16];
    store_le64(lens, aad_len);
    store_le64(lens + 8, ct_len);
    mac.update(lens, 16);
    mac.finish(tag);
    std::memset(otk.data(), 0, otk.size());
}

void aead_encrypt(std::vector<uint8_t>& data, const uint8_t key[32], const uint8_t nonce[12],
                  const uint8_t* aad, size_t aad_len, uint8_t tag[16]) {
    ChaCha20::process(data, key, nonce, 1);
    compute_tag(key, nonce, aad, aad_len, data.data(), data.size(), tag);
}

bool aead_decrypt(std::vector<uint8_t>& data, const uint8_t key[32], const uint8_t nonce[12],
                  const uint8_t* aad, size_t aad_len, const uint8_t tag[16]) {
    uint8_t expected[16];
    compute_tag(key, nonce, aad, aad_len, data.data(), data.size(), expected);
    uint8_t diff = 0;
    for (int i = 0; i < 16; ++i) diff |= expected[i] ^ tag[i];
    if (diff != 0) return false;
    ChaCha20::process(data, key, nonce, 1);
    return true;
}

// --- OS randomness ---

void secure_random(uint8_t* buf, size_t len) {
#if defined(_WIN32)
    if (BCryptGenRandom(nullptr, buf, (ULONG)len, BCRYPT_USE_SYSTEM_PREFERRED_RNG) != 0)
        throw std::runtime_error("BCryptGenRandom failed");
#elif defined(__linux__)
    while (len > 0) {
        ssize_t n = getrandom(buf, len, 0);
        if (n < 0) {
            if (errno == EINTR) continue;
            throw std::runtime_error("getrandom failed");
        }
        buf += n; len -= (size_t)n;
    }
#else
    while (len > 0) {
        size_t chunk = len > 256 ? 256 : len;
        if (getentropy(buf, chunk) != 0) throw std::runtime_error("getentropy failed");
        buf += chunk; len -= chunk;
    }
#endif
}
