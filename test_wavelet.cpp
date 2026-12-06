// Integer 5/3 wavelet: perfect reconstruction and ROI mask dependency coverage.
#include "wavelet.h"

#include <iostream>
#include <random>

static int failures = 0;
static void check(bool ok, const std::string& name) {
    std::cout << (ok ? "[PASS] " : "[FAIL] ") << name << std::endl;
    if (!ok) failures++;
}

int main() {
    std::mt19937 rng(7);
    const int sizes[][2] = {{1, 1}, {2, 3}, {7, 5}, {16, 16}, {33, 17}, {64, 48}, {101, 77}};

    for (auto& s : sizes) {
        int w = s[0], h = s[1];
        std::vector<int32_t> img((size_t)w * h);
        for (auto& v : img) v = (int32_t)(rng() % 256);
        for (int levels = 0; levels <= 6; ++levels) {
            auto c = img;
            dwt53_forward(c, w, h, levels);
            dwt53_inverse(c, w, h, levels);
            if (c != img) { check(false, "perfect reconstruction " + std::to_string(w) + "x" + std::to_string(h) + " L" + std::to_string(levels)); goto next; }
        }
        check(true, "perfect reconstruction " + std::to_string(w) + "x" + std::to_string(h) + " (levels 0-6)");
    next:;
    }

    // Subbands tile the image exactly once
    {
        int w = 101, h = 77, L = 4;
        std::vector<int> cover((size_t)w * h, 0);
        for (auto& b : subbands(w, h, L))
            for (int y = b.y0; y < b.y0 + b.h; ++y)
                for (int x = b.x0; x < b.x0 + b.w; ++x) cover[(size_t)y * w + x]++;
        bool ok = true;
        for (int v : cover) ok &= (v == 1);
        check(ok, "subbands partition the coefficient plane");
    }

    // Randomising every coefficient outside the ROI mask must leave ROI pixels unchanged
    {
        int w = 101, h = 77, L = 4;
        ROI rois[2] = {{30, 20, 12}, {80, 60, 9}};
        auto mask = roi_coefficient_mask(w, h, L, rois, 2);
        bool ok = true;
        for (int trial = 0; trial < 20 && ok; ++trial) {
            std::vector<int32_t> img((size_t)w * h);
            for (auto& v : img) v = (int32_t)(rng() % 256);
            auto c = img;
            dwt53_forward(c, w, h, L);
            for (size_t i = 0; i < c.size(); ++i) if (!mask[i]) c[i] = (int32_t)(rng() % 2001) - 1000;
            dwt53_inverse(c, w, h, L);
            for (int y = 0; y < h; ++y)
                for (int x = 0; x < w; ++x) {
                    bool in = false;
                    for (auto& r : rois) in |= (x - r.x) * (x - r.x) + (y - r.y) * (y - r.y) <= r.r * r.r;
                    if (in && c[(size_t)y * w + x] != img[(size_t)y * w + x]) ok = false;
                }
        }
        size_t marked = 0; for (auto m : mask) marked += m;
        check(ok, "ROI pixels depend only on masked coefficients (" + std::to_string(marked) + "/" + std::to_string(mask.size()) + " marked)");
    }

    std::cout << (failures ? "Wavelet tests FAILED" : "Wavelet tests SUCCESSFUL") << std::endl;
    return failures ? 1 : 0;
}
