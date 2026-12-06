#include "wavelet.h"

#include <algorithm>
#include <cctype>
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

// Applies a 1D operation to every row, then every column, of the top-left w x h region.
template <typename T, typename Op>
static void rows_then_cols(std::vector<T>& c, int stride, int w, int h, Op op, bool cols_first = false) {
    std::vector<T> line(std::max(w, h)), tmp(std::max(w, h));
    auto do_rows = [&] {
        for (int y = 0; y < h; ++y) op(&c[(size_t)y * stride], w, tmp.data());
    };
    auto do_cols = [&] {
        for (int x = 0; x < w; ++x) {
            for (int y = 0; y < h; ++y) line[y] = c[(size_t)y * stride + x];
            op(line.data(), h, tmp.data());
            for (int y = 0; y < h; ++y) c[(size_t)y * stride + x] = line[y];
        }
    };
    if (cols_first) { do_cols(); do_rows(); } else { do_rows(); do_cols(); }
}

void dwt53_forward(std::vector<int32_t>& c, int width, int height, int levels) {
    int w = width, h = height;
    for (int l = 0; l < levels && (w > 1 || h > 1); ++l) {
        rows_then_cols(c, width, w, h, fwd53);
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
    for (auto it = dims.rbegin(); it != dims.rend(); ++it)
        rows_then_cols(c, width, it->first, it->second, inv53, /*cols_first=*/true);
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
    for (int y = 0; y < height; ++y) {
        for (int x = 0; x < width; ++x) {
            for (int k = 0; k < roi_count; ++k) {
                int64_t dx = x - (int64_t)rois[k].x, dy = y - (int64_t)rois[k].y, r = rois[k].r;
                if (dx * dx + dy * dy <= r * r) { m[(size_t)y * width + x] = 1; break; }
            }
        }
    }
    // Propagate through each level exactly like the forward transform's layout
    int w = width, h = height;
    for (int l = 0; l < levels && (w > 1 || h > 1); ++l) {
        rows_then_cols(m, width, w, h, dilate53);
        w = (w + 1) / 2; h = (h + 1) / 2;
    }
    return m;
}
