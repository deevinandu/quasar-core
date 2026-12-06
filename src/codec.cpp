#include "codec.h"
#include "range_coder.h"

#include <algorithm>
#include <bit>
#include <cstdlib>
#include <stdexcept>

namespace {

// ---------------------------------------------------------------------------
// Coefficient model
// ---------------------------------------------------------------------------

constexpr int BUCKETS = 7;
constexpr int CLASSES = 10;       // LL + 3 orientations x 3 level groups
constexpr int MAXE = 24;          // |value| < 2^24
constexpr int32_t COEF_LIMIT = 1 << 20; // dequantized coefficients are clamped to this

struct CoefModel {
    uint16_t zero[CLASSES * 2 * BUCKETS];
    uint16_t expo[2 * 2 * BUCKETS][MAXE];
    uint16_t mant[MAXE][MAXE];
    CoefModel() {
        std::fill(std::begin(zero), std::end(zero), rc::PROB_INIT);
        for (auto& r : expo) std::fill(std::begin(r), std::end(r), rc::PROB_INIT);
        for (auto& r : mant) std::fill(std::begin(r), std::end(r), rc::PROB_INIT);
    }
};

int band_class(const Subband& b) {
    if (b.orient == Orient::LL) return 0;
    return 1 + std::min(b.level - 1, 2) * 3 + ((int)b.orient - 1);
}

int bucket(uint32_t nb) {
    if (nb == 0) return 0;
    if (nb == 1) return 1;
    if (nb == 2) return 2;
    if (nb <= 4) return 3;
    if (nb <= 8) return 4;
    if (nb <= 16) return 5;
    return 6;
}

// Context from already-coded neighbours (W, N, NW, NE) within the same band.
// `mag` has a zero border (one row above, one column each side), so no bounds checks.
inline uint32_t neighbourhood(const uint32_t* mag, size_t idx, size_t pstride) {
    const uint32_t* n = mag + idx - pstride;
    return mag[idx - 1] + n[0] + ((n[-1] + n[1]) >> 1);
}

// LOCO-I median edge detector, used to predict the low-pass band
int32_t med_predict(const std::vector<int32_t>& q, int stride, const Subband& b, int x, int y) {
    auto at = [&](int xx, int yy) { return q[(size_t)(b.y0 + yy) * stride + (b.x0 + xx)]; };
    if (x == 0 && y == 0) return 0;
    if (y == 0) return at(x - 1, 0);
    if (x == 0) return at(0, y - 1);
    int32_t W = at(x - 1, y), N = at(x, y - 1), NW = at(x - 1, y - 1);
    if (NW >= std::max(W, N)) return std::min(W, N);
    if (NW <= std::min(W, N)) return std::max(W, N);
    return W + N - NW;
}

void encode_value(rc::Encoder& enc, CoefModel& m, int cls, int roi, int bk, int32_t v) {
    enc.bit(m.zero[(cls * 2 + roi) * BUCKETS + bk], v != 0);
    if (v == 0) return;
    enc.direct(v < 0);
    uint32_t mag = (uint32_t)std::abs(v);
    int e = std::bit_width(mag) - 1;
    if (e >= MAXE) throw std::range_error("coefficient out of codable range");
    auto& ex = m.expo[((cls == 0) * 2 + roi) * BUCKETS + bk];
    for (int i = 0; i < e; ++i) enc.bit(ex[i], 1);
    if (e < MAXE - 1) enc.bit(ex[e], 0);
    for (int pos = e - 1; pos >= 0; --pos) enc.bit(m.mant[e][pos], (mag >> pos) & 1);
}

int32_t decode_value(rc::Decoder& dec, CoefModel& m, int cls, int roi, int bk) {
    if (!dec.bit(m.zero[(cls * 2 + roi) * BUCKETS + bk])) return 0;
    int neg = dec.direct();
    auto& ex = m.expo[((cls == 0) * 2 + roi) * BUCKETS + bk];
    int e = 0;
    while (e < MAXE - 1 && dec.bit(ex[e])) ++e;
    uint32_t mag = 1;
    for (int pos = e - 1; pos >= 0; --pos) mag = (mag << 1) | (uint32_t)dec.bit(m.mant[e][pos]);
    return neg ? -(int32_t)mag : (int32_t)mag;
}

// Dead-zone quantizer; step 1 is the identity (lossless)
int32_t quantize(int32_t c, uint32_t step) {
    if (step == 0) return 0;
    if (step == 1) return c;
    int32_t q = (int32_t)((uint32_t)std::abs(c) / step);
    return c < 0 ? -q : q;
}

int32_t dequantize(int32_t q, uint32_t step) {
    if (q == 0 || step == 0) return 0;
    if (step == 1) return std::clamp(q, -COEF_LIMIT, COEF_LIMIT);
    int64_t mag = ((2 * (int64_t)std::abs((int64_t)q) + 1) * step) / 2; // reconstruct at bin centre
    mag = std::min<int64_t>(mag, COEF_LIMIT);
    return q < 0 ? -(int32_t)mag : (int32_t)mag;
}

// Shared traversal: visits every coefficient in coding order with its context.
template <typename Visit>
void traverse(int width, int height, const ImageParams& p, const std::vector<uint8_t>& mask, Visit visit) {
    for (const Subband& b : subbands(width, height, p.levels)) {
        if (b.w == 0 || b.h == 0) continue;
        uint32_t bg = band_step(p.bg_step, b);
        const size_t pstride = (size_t)b.w + 2;
        std::vector<uint32_t> mag(pstride * (b.h + 1), 0);
        int cls = band_class(b);
        for (int y = 0; y < b.h; ++y) {
            size_t pidx = (size_t)(y + 1) * pstride + 1;
            size_t idx = (size_t)(b.y0 + y) * width + b.x0;
            for (int x = 0; x < b.w; ++x, ++pidx, ++idx) {
                int roi = mask[idx];
                uint32_t step = roi ? p.roi_step : bg;
                int bk = bucket(neighbourhood(mag.data(), pidx, pstride));
                mag[pidx] = visit(b, x, y, idx, cls, roi, bk, step);
            }
        }
    }
}

} // namespace

uint32_t band_step(uint16_t bg_step, const Subband& b) {
    if (bg_step == 0) return 0;
    // 1024 * (2/3)^(level-1): each coarser level spreads its error over 2.25x more pixels
    uint64_t w = 1024;
    for (int l = 1; l < b.level; ++l) w = w * 2 / 3;
    switch (b.orient) {
        case Orient::LL: w = w * 2 / 3; break;
        case Orient::HL:
        case Orient::LH: w = w * 963 / 1000; break;
        case Orient::HH: w = w * 1392 / 1000; break;
    }
    return (uint32_t)std::max<uint64_t>(1, ((uint64_t)bg_step * w + 512) >> 10);
}

std::vector<uint8_t> encode_image(const GrayImage& img, const ROI* rois, int roi_count, const ImageParams& p) {
    const int w = img.width, h = img.height;
    std::vector<int32_t> c(img.pixels.begin(), img.pixels.end());
    dwt53_forward(c, w, h, p.levels);
    auto mask = roi_coefficient_mask(w, h, p.levels, rois, roi_count);

    std::vector<int32_t> q(c.size());
    rc::Encoder enc;
    CoefModel model;
    traverse(w, h, p, mask, [&](const Subband& b, int x, int y, size_t idx, int cls, int roi, int bk, uint32_t step) {
        q[idx] = quantize(c[idx], step);
        int32_t v = q[idx];
        if (b.orient == Orient::LL) v -= med_predict(q, w, b, x, y);
        encode_value(enc, model, cls, roi, bk, v);
        return (uint32_t)std::min<int64_t>(std::abs((int64_t)v), 1 << 16);
    });
    enc.finish();
    return std::move(enc.out);
}

bool decode_image(const std::vector<uint8_t>& payload, const ROI* rois, int roi_count,
                  const ImageParams& p, GrayImage& out) {
    const int w = out.width, h = out.height;
    if (w <= 0 || h <= 0 || p.roi_step == 0) return false;
    auto mask = roi_coefficient_mask(w, h, p.levels, rois, roi_count);

    std::vector<int32_t> q((size_t)w * h, 0), c((size_t)w * h, 0);
    rc::Decoder dec(payload.data(), payload.size());
    CoefModel model;
    traverse(w, h, p, mask, [&](const Subband& b, int x, int y, size_t idx, int cls, int roi, int bk, uint32_t step) {
        int32_t v = decode_value(dec, model, cls, roi, bk);
        int32_t value = v;
        if (b.orient == Orient::LL) {
            // Clamp keeps corrupted streams from overflowing the predictor chain
            value = std::clamp<int64_t>((int64_t)v + med_predict(q, w, b, x, y), -COEF_LIMIT, COEF_LIMIT);
        }
        q[idx] = value;
        c[idx] = dequantize(value, step);
        return (uint32_t)std::min<int64_t>(std::abs((int64_t)v), 1 << 16);
    });
    if (dec.overrun()) return false;

    dwt53_inverse(c, w, h, p.levels);
    out.pixels.resize(c.size());
    for (size_t i = 0; i < c.size(); ++i) out.pixels[i] = (uint8_t)std::clamp(c[i], 0, 255);
    return true;
}

// ---------------------------------------------------------------------------
// Byte pipeline: [mode u8] then either raw bytes (0) or an order-1 bitwise
// adaptive range-coded stream (1), whichever is smaller.
// ---------------------------------------------------------------------------

namespace {
constexpr uint8_t MODE_STORED = 0;
constexpr uint8_t MODE_ORDER1 = 1;
}

std::vector<uint8_t> encode_bytes(const std::vector<uint8_t>& in) {
    std::vector<uint16_t> probs(256 * 256, rc::PROB_INIT);
    rc::Encoder enc;
    enc.out.push_back(MODE_ORDER1);
    uint8_t prev = 0;
    for (uint8_t byte : in) {
        uint16_t* ctx = &probs[(size_t)prev << 8];
        unsigned node = 1;
        for (int i = 7; i >= 0; --i) {
            int b = (byte >> i) & 1;
            enc.bit(ctx[node], b);
            node = (node << 1) | (unsigned)b;
        }
        prev = byte;
    }
    enc.finish();
    if (enc.out.size() < in.size() + 1) return std::move(enc.out);

    std::vector<uint8_t> stored;
    stored.reserve(in.size() + 1);
    stored.push_back(MODE_STORED);
    stored.insert(stored.end(), in.begin(), in.end());
    return stored;
}

bool decode_bytes(const std::vector<uint8_t>& in, std::vector<uint8_t>& out, uint64_t expected_size) {
    out.clear();
    if (in.empty()) return false;
    if (in[0] == MODE_STORED) {
        if (in.size() - 1 != expected_size) return false;
        out.assign(in.begin() + 1, in.end());
        return true;
    }
    if (in[0] != MODE_ORDER1) return false;

    std::vector<uint16_t> probs(256 * 256, rc::PROB_INIT);
    rc::Decoder dec(in.data() + 1, in.size() - 1);
    out.reserve(expected_size);
    uint8_t prev = 0;
    for (uint64_t n = 0; n < expected_size; ++n) {
        uint16_t* ctx = &probs[(size_t)prev << 8];
        unsigned node = 1;
        for (int i = 0; i < 8; ++i) node = (node << 1) | (unsigned)dec.bit(ctx[node]);
        prev = (uint8_t)node;
        out.push_back(prev);
        if (dec.overrun()) { out.clear(); return false; }
    }
    return true;
}
