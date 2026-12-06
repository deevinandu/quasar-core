#ifndef WAVELET_H
#define WAVELET_H

#include <cstdint>
#include <string>
#include <vector>
#include "quasar_format.h"

// 8-bit grayscale image
struct GrayImage {
    int width = 0;
    int height = 0;
    std::vector<uint8_t> pixels;

    GrayImage() = default;
    GrayImage(int w, int h) : width(w), height(h), pixels((size_t)w * h, 0) {}
};

// PGM (binary P5, 8-bit) helpers
bool loadPGM(const std::string& path, GrayImage& img);
bool savePGM(const std::string& path, const GrayImage& img);

// --- Reversible integer LeGall 5/3 wavelet (as in lossless JPEG 2000) ---
// Coefficients are stored in place in Mallat layout. Any width/height (odd included)
// is supported, and inverse(forward(x)) == x exactly.

void dwt53_forward(std::vector<int32_t>& c, int width, int height, int levels);
void dwt53_inverse(std::vector<int32_t>& c, int width, int height, int levels);

// Decomposition depth used by the encoder: stop once the low band is ~8 px.
int default_levels(int width, int height);

enum class Orient : uint8_t { LL = 0, HL = 1, LH = 2, HH = 3 };

struct Subband {
    int x0, y0, w, h;
    int level;      // 1 = finest
    Orient orient;
};

// Subbands in coding order: LL (coarsest) first, then HL/LH/HH from coarse to fine.
std::vector<Subband> subbands(int width, int height, int levels);

// Marks every coefficient that the inverse transform reads when reconstructing
// a pixel inside any ROI. If those coefficients are exact, ROI pixels are exact.
std::vector<uint8_t> roi_coefficient_mask(int width, int height, int levels, const ROI* rois, int roi_count);

#endif // WAVELET_H
