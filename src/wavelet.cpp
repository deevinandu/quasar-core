#include "wavelet.h"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <fstream>
#include <iostream>

// ---------------------------------------------------------------------------
// PGM I/O
// ---------------------------------------------------------------------------

// Reads the next whitespace-delimited header token, skipping '#' comments.
static bool readPGMToken(std::istream& in, std::string& tok) {
    tok.clear();
    int c;
    while ((c = in.get()) != EOF) {
        if (c == '#') { while ((c = in.get()) != EOF && c != '\n') {} continue; }
        if (!std::isspace(c)) break;
    }
    if (c == EOF) return false;
    do { tok.push_back((char)c); } while ((c = in.peek()) != EOF && !std::isspace(c) && c != '#' && in.get());
    return true;
}

bool loadPGM(const std::string& path, GrayImage& img) {
    std::ifstream file(path, std::ios::binary);
    if (!file) return false;

    std::string format, ws, hs, ms;
    if (!readPGMToken(file, format) || format != "P5") return false;
    if (!readPGMToken(file, ws) || !readPGMToken(file, hs) || !readPGMToken(file, ms)) return false;

    long w, h, maxVal;
    try { w = std::stol(ws); h = std::stol(hs); maxVal = std::stol(ms); } catch (...) { return false; }
    // Only 8-bit PGM within the protocol's u16 dimension and pixel limits
    if (w <= 0 || h <= 0 || w > 0xFFFF || h > 0xFFFF || maxVal != 255) return false;
    if ((uint64_t)w * (uint64_t)h > qsr::MAX_PIXELS) return false;

    // Exactly one whitespace byte separates maxVal from the raster
    if (!std::isspace(file.get())) return false;

    std::vector<uint8_t> buffer((size_t)w * h);
    if (!file.read(reinterpret_cast<char*>(buffer.data()), (std::streamsize)buffer.size())) return false;

    img.width = (int)w;
    img.height = (int)h;
    img.pixels = std::move(buffer);
    return true;
}

bool savePGM(const std::string& path, const GrayImage& img) {
    std::ofstream file(path, std::ios::binary);
    if (!file) return false;
    file << "P5\n" << img.width << " " << img.height << "\n255\n";
    file.write(reinterpret_cast<const char*>(img.pixels.data()), (std::streamsize)img.pixels.size());
    return (bool)file;
}

// ---------------------------------------------------------------------------
// LeGall 5/3 lifting (1D). Output layout: [L0..L(nL-1) | H0..H(nH-1)].
// Boundaries use symmetric extension: H[-1] = H[0], H[nH] = H[nH-1], x[n] = x[n-2].
// Right shifts on signed values are arithmetic (floor) in C++20.
// ---------------------------------------------------------------------------

static void fwd53(int32_t* x, int n, int32_t* tmp) {
    if (n < 2) return;
    const int nL = (n + 1) / 2, nH = n / 2;
    int32_t* L = tmp;
    int32_t* H = tmp + nL;
    for (int i = 0; i < nH; ++i) {
        int32_t right = (2 * i + 2 < n) ? x[2 * i + 2] : x[2 * i];
        H[i] = x[2 * i + 1] - ((x[2 * i] + right) >> 1);
    }
    for (int i = 0; i < nL; ++i) {
        int32_t hl = H[i > 0 ? i - 1 : 0];
        int32_t hr = H[i < nH ? i : nH - 1];
        L[i] = x[2 * i] + ((hl + hr + 2) >> 2);
    }
    std::copy(tmp, tmp + n, x);
}

static void inv53(int32_t* x, int n, int32_t* tmp) {
    if (n < 2) return;
    const int nL = (n + 1) / 2, nH = n / 2;
    const int32_t* L = x;
    const int32_t* H = x + nL;
    for (int i = 0; i < nL; ++i) {
        int32_t hl = H[i > 0 ? i - 1 : 0];
        int32_t hr = H[i < nH ? i : nH - 1];
        tmp[2 * i] = L[i] - ((hl + hr + 2) >> 2);
    }
    for (int i = 0; i < nH; ++i) {
        int32_t right = (i + 1 < nL) ? tmp[2 * i + 2] : tmp[2 * i];
        tmp[2 * i + 1] = H[i] + ((tmp[2 * i] + right) >> 1);
    }
    std::copy(tmp, tmp + n, x);
}

// Mask equivalent of inv53's data dependencies: if sample k is needed, mark every
// L/H coefficient the inverse reads to produce it (a conservative +/-1 neighbourhood).
static void dilate53(uint8_t* m, int n, uint8_t* tmp) {
    if (n < 2) return;
    const int nL = (n + 1) / 2, nH = n / 2;
    std::fill(tmp, tmp + n, 0);
    for (int k = 0; k < n; ++k) {
        if (!m[k]) continue;
        int c = k / 2;
        for (int j = std::max(0, c - 1); j <= std::min(nL - 1, c + 1); ++j) tmp[j] = 1;
        for (int j = std::max(0, c - 1); j <= std::min(nH - 1, c + 1); ++j) tmp[nL + j] = 1;
    }
    std::copy(tmp, tmp + n, m);
}

// Vertical passes work on whole rows at a time (contiguous, auto-vectorizable) instead
// of gathering one column at a time, which thrashes the cache on large images.

// Vertical forward lifting of the top-left w x h region
static void vert_fwd(std::vector<int32_t>& c, int stride, int w, int h, std::vector<int32_t>& tmp) {
    if (h < 2) return;
    const int nL = (h + 1) / 2, nH = h / 2;
    tmp.resize((size_t)h * w);
    auto row = [&](int y) { return &c[(size_t)y * stride]; };
    auto T = [&](int y) { return &tmp[(size_t)y * w]; };
    for (int i = 0; i < nH; ++i) {
        const int32_t* e = row(2 * i);
        const int32_t* o = row(2 * i + 1);
        const int32_t* r = row(2 * i + 2 < h ? 2 * i + 2 : 2 * i);
        int32_t* H = T(nL + i);
        for (int x = 0; x < w; ++x) H[x] = o[x] - ((e[x] + r[x]) >> 1);
    }
    for (int i = 0; i < nL; ++i) {
        const int32_t* e = row(2 * i);
        const int32_t* hl = T(nL + (i > 0 ? i - 1 : 0));
        const int32_t* hr = T(nL + (i < nH ? i : nH - 1));
        int32_t* L = T(i);
        for (int x = 0; x < w; ++x) L[x] = e[x] + ((hl[x] + hr[x] + 2) >> 2);
    }
    for (int y = 0; y < h; ++y) std::copy(T(y), T(y) + w, row(y));
}

static void vert_inv(std::vector<int32_t>& c, int stride, int w, int h, std::vector<int32_t>& tmp) {
    if (h < 2) return;
    const int nL = (h + 1) / 2, nH = h / 2;
    tmp.resize((size_t)h * w);
    auto row = [&](int y) { return &c[(size_t)y * stride]; };
    auto T = [&](int y) { return &tmp[(size_t)y * w]; };
    for (int i = 0; i < nL; ++i) {
        const int32_t* L = row(i);
        const int32_t* hl = row(nL + (i > 0 ? i - 1 : 0));
        const int32_t* hr = row(nL + (i < nH ? i : nH - 1));
        int32_t* e = T(2 * i);
        for (int x = 0; x < w; ++x) e[x] = L[x] - ((hl[x] + hr[x] + 2) >> 2);
    }
    for (int i = 0; i < nH; ++i) {
        const int32_t* H = row(nL + i);
        const int32_t* e = T(2 * i);
        const int32_t* r = T(i + 1 < nL ? 2 * i + 2 : 2 * i);
        int32_t* o = T(2 * i + 1);
        for (int x = 0; x < w; ++x) o[x] = H[x] + ((e[x] + r[x]) >> 1);
    }
    for (int y = 0; y < h; ++y) std::copy(T(y), T(y) + w, row(y));
}

// Vertical form of dilate53: output L/H row j depends on input rows 2j-2 .. 2j+3
static void vert_dilate(std::vector<uint8_t>& m, int stride, int w, int h, std::vector<uint8_t>& tmp) {
    if (h < 2) return;
    const int nL = (h + 1) / 2, nH = h / 2;
    tmp.assign((size_t)h * w, 0);
    for (int part = 0; part < 2; ++part) {
        int count = part == 0 ? nL : nH, base = part == 0 ? 0 : nL;
        for (int j = 0; j < count; ++j) {
            uint8_t* out = &tmp[(size_t)(base + j) * w];
            for (int k = std::max(0, 2 * j - 2); k <= std::min(h - 1, 2 * j + 3); ++k) {
                const uint8_t* in = &m[(size_t)k * stride];
                for (int x = 0; x < w; ++x) out[x] |= in[x];
            }
        }
    }
    for (int y = 0; y < h; ++y) std::copy(&tmp[(size_t)y * w], &tmp[(size_t)y * w] + w, &m[(size_t)y * stride]);
}

template <typename T, typename Op>
static void each_row(std::vector<T>& c, int stride, int w, int h, Op op) {
    std::vector<T> tmp(w);
    for (int y = 0; y < h; ++y) op(&c[(size_t)y * stride], w, tmp.data());
}

void dwt53_forward(std::vector<int32_t>& c, int width, int height, int levels) {
    std::vector<int32_t> tmp;
    int w = width, h = height;
    for (int l = 0; l < levels && (w > 1 || h > 1); ++l) {
        each_row(c, width, w, h, fwd53);
        vert_fwd(c, width, w, h, tmp);
        w = (w + 1) / 2; h = (h + 1) / 2;
    }
}

void dwt53_inverse(std::vector<int32_t>& c, int width, int height, int levels) {
    std::vector<std::pair<int, int>> dims;
    int w = width, h = height;
    for (int l = 0; l < levels && (w > 1 || h > 1); ++l) {
        dims.push_back({w, h});
        w = (w + 1) / 2; h = (h + 1) / 2;
    }
    std::vector<int32_t> tmp;
    for (auto it = dims.rbegin(); it != dims.rend(); ++it) {
        vert_inv(c, width, it->first, it->second, tmp);
        each_row(c, width, it->first, it->second, inv53);
    }
}

int default_levels(int width, int height) {
    int levels = 0, m = std::min(width, height);
    while (levels < 6 && m >= 16) { m = (m + 1) / 2; ++levels; }
    return levels;
}

std::vector<Subband> subbands(int width, int height, int levels) {
    struct Dim { int w, h, lw, lh; };
    std::vector<Dim> dims;
    int w = width, h = height;
    for (int l = 0; l < levels && (w > 1 || h > 1); ++l) {
        int lw = (w + 1) / 2, lh = (h + 1) / 2;
        dims.push_back({w, h, lw, lh});
        w = lw; h = lh;
    }
    std::vector<Subband> out;
    int L = (int)dims.size();
    out.push_back({0, 0, w, h, L, Orient::LL});
    for (int l = L; l >= 1; --l) {
        const Dim& d = dims[l - 1];
        out.push_back({d.lw, 0, d.w - d.lw, d.lh, l, Orient::HL});
        out.push_back({0, d.lh, d.lw, d.h - d.lh, l, Orient::LH});
        out.push_back({d.lw, d.lh, d.w - d.lw, d.h - d.lh, l, Orient::HH});
    }
    return out;
}

std::vector<uint8_t> roi_coefficient_mask(int width, int height, int levels, const ROI* rois, int roi_count) {
    std::vector<uint8_t> m((size_t)width * height, 0);
    // Fill each circle row by row as a horizontal span
    for (int k = 0; k < roi_count; ++k) {
        const int64_t cx = rois[k].x, cy = rois[k].y, r = rois[k].r;
        for (int64_t y = std::max<int64_t>(0, cy - r); y <= std::min<int64_t>(height - 1, cy + r); ++y) {
            int64_t dy = y - cy, rem = r * r - dy * dy;
            int64_t half = (int64_t)std::sqrt((double)rem);
            while (half * half > rem) --half;                 // exact integer sqrt
            while ((half + 1) * (half + 1) <= rem) ++half;
            int64_t x0 = std::max<int64_t>(0, cx - half), x1 = std::min<int64_t>(width - 1, cx + half);
            if (x0 <= x1) std::fill(&m[(size_t)y * width + x0], &m[(size_t)y * width + x1] + 1, 1);
        }
    }
    // Propagate through each level exactly like the forward transform's layout
    std::vector<uint8_t> tmp;
    int w = width, h = height;
    for (int l = 0; l < levels && (w > 1 || h > 1); ++l) {
        each_row(m, width, w, h, dilate53);
        vert_dilate(m, width, w, h, tmp);
        w = (w + 1) / 2; h = (h + 1) / 2;
    }
    return m;
}
