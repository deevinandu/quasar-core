// Image and byte codecs: exact ROI reconstruction, round trips and corrupted-stream safety.
#include "codec.h"
#include "range_coder.h"

#include <cmath>
#include <iostream>
#include <random>

static int failures = 0;
static void check(bool ok, const std::string& name) {
    std::cout << (ok ? "[PASS] " : "[FAIL] ") << name << std::endl;
    if (!ok) failures++;
}

// Smooth gradient + texture + noise, roughly photo-like
static GrayImage synth(int w, int h, std::mt19937& rng) {
    GrayImage img(w, h);
    for (int y = 0; y < h; ++y)
        for (int x = 0; x < w; ++x) {
            double v = 128 + 60 * std::sin(x * 0.05) * std::cos(y * 0.07) + 30 * std::sin((x + y) * 0.3) + (int)(rng() % 9) - 4;
            img.pixels[(size_t)y * w + x] = (uint8_t)std::clamp(v, 0.0, 255.0);
        }
    return img;
}

static bool in_roi(int x, int y, const ROI* r, int n) {
    for (int k = 0; k < n; ++k)
        if ((int64_t)(x - r[k].x) * (x - r[k].x) + (int64_t)(y - r[k].y) * (y - r[k].y) <= (int64_t)r[k].r * r[k].r) return true;
    return false;
}

int main() {
    std::mt19937 rng(11);

    // Range coder round trip on skewed bits
    {
        std::vector<int> bits(20000);
        for (auto& b : bits) b = (rng() % 10) == 0;
        rc::Encoder enc;
        uint16_t pe = rc::PROB_INIT;
        for (int b : bits) enc.bit(pe, b);
        for (int i = 0; i < 100; ++i) enc.direct(i & 1);
        enc.finish();
        rc::Decoder dec(enc.out.data(), enc.out.size());
        uint16_t pd = rc::PROB_INIT;
        bool ok = true;
        for (int b : bits) ok &= dec.bit(pd) == b;
        for (int i = 0; i < 100; ++i) ok &= dec.direct() == (i & 1);
        check(ok && !dec.overrun(), "range coder round trip (" + std::to_string(enc.out.size()) + " B for 20000 skewed bits)");
    }

    // Image codec across sizes, steps and ROI layouts
    const int sizes[][2] = {{1, 1}, {7, 5}, {64, 48}, {101, 77}, {320, 240}};
    for (auto& s : sizes) {
        int w = s[0], h = s[1];
        GrayImage img = synth(w, h, rng);
        ROI rois[2] = {{(uint16_t)(w / 3), (uint16_t)(h / 3), (uint16_t)std::max(1, w / 6)},
                       {(uint16_t)(w * 3 / 4), (uint16_t)(h * 2 / 3), (uint16_t)std::max(1, w / 8)}};
        for (uint16_t bg : {0, 8, 40}) {
            ImageParams p; p.bg_step = bg; p.levels = (uint8_t)default_levels(w, h);
            auto enc = encode_image(img, rois, 2, p);
            GrayImage out(w, h);
            bool ok = decode_image(enc, rois, 2, p, out);
            bool roi_exact = true;
            for (int y = 0; y < h; ++y)
                for (int x = 0; x < w; ++x)
                    if (in_roi(x, y, rois, 2) && out.pixels[(size_t)y * w + x] != img.pixels[(size_t)y * w + x]) roi_exact = false;
            if (!ok || !roi_exact) {
                check(false, "image " + std::to_string(w) + "x" + std::to_string(h) + " bg=" + std::to_string(bg) + " ROI exact");
                goto next_size;
            }
        }
        check(true, "image " + std::to_string(w) + "x" + std::to_string(h) + ": ROI pixels exact at bg steps 0/8/40");
    next_size:;
    }

    // Whole-image ROI = fully lossless; ROI step > 1 stays within step/2
    {
        GrayImage img = synth(200, 150, rng);
        ROI all = {100, 75, 400};
        ImageParams p; p.levels = (uint8_t)default_levels(200, 150);
        auto enc = encode_image(img, &all, 1, p);
        GrayImage out(200, 150);
        check(decode_image(enc, &all, 1, p, out) && out.pixels == img.pixels,
              "full-frame ROI is lossless (" + std::to_string(enc.size()) + " B for 30000 px)");

        p.roi_step = 4;
        auto enc4 = encode_image(img, &all, 1, p);
        decode_image(enc4, &all, 1, p, out);
        double se = 0;
        for (size_t i = 0; i < img.pixels.size(); ++i) se += std::pow((int)img.pixels[i] - (int)out.pixels[i], 2);
        double psnr = 10 * std::log10(255.0 * 255.0 / (se / img.pixels.size()));
        check(enc4.size() < enc.size() && psnr > 35, "ROI step 4 is smaller and near-lossless (PSNR " + std::to_string((int)psnr) + " dB)");
    }

    // Byte codec
    {
        std::string text;
        for (int i = 0; i < 400; ++i) text += "telemetry frame " + std::to_string(i % 17) + " nominal; ";
        std::vector<uint8_t> in(text.begin(), text.end()), out;
        auto enc = encode_bytes(in);
        check(decode_bytes(enc, out, in.size()) && out == in && enc.size() < in.size() / 3,
              "text compresses " + std::to_string(in.size()) + " -> " + std::to_string(enc.size()) + " B");

        std::vector<uint8_t> noise(5000);
        for (auto& b : noise) b = (uint8_t)rng();
        auto encn = encode_bytes(noise);
        check(encn.size() == noise.size() + 1 && encn[0] == 0 && decode_bytes(encn, out, noise.size()) && out == noise,
              "incompressible data falls back to stored (+1 B)");

        std::vector<uint8_t> empty_enc = encode_bytes({});
        check(decode_bytes(empty_enc, out, 0) && out.empty(), "empty input round trip");
        check(!decode_bytes({1, 0, 0}, out, 50'000'000), "tiny stream claiming 50 MB is rejected");
        check(!decode_bytes(encn, out, noise.size() - 1), "stored length mismatch rejected");
    }

    // Corrupted streams must never crash or read out of bounds (run under ASan/UBSan)
    {
        GrayImage img = synth(96, 64, rng);
        ROI r = {40, 30, 20};
        ImageParams p; p.bg_step = 16; p.levels = (uint8_t)default_levels(96, 64);
        auto enc = encode_image(img, &r, 1, p);
        std::vector<uint8_t> bytes_in(3000);
        for (auto& b : bytes_in) b = (uint8_t)(rng() % 5);
        auto encb = encode_bytes(bytes_in);
        for (int trial = 0; trial < 1500; ++trial) {
            auto m = enc;
            for (int f = 0, n = 1 + rng() % 6; f < n; ++f) m[rng() % m.size()] ^= (uint8_t)(1 + rng() % 255);
            if (rng() % 3 == 0) m.resize(rng() % m.size());
            GrayImage out(96, 64);
            decode_image(m, &r, 1, p, out);

            auto mb = encb;
            for (int f = 0, n = 1 + rng() % 6; f < n; ++f) mb[1 + rng() % (mb.size() - 1)] ^= (uint8_t)(1 + rng() % 255);
            if (rng() % 3 == 0) mb.resize(1 + rng() % (mb.size() - 1));
            std::vector<uint8_t> ob;
            decode_bytes(mb, ob, bytes_in.size());
        }
        check(true, "1500 corrupted image + byte streams decoded safely");
    }

    std::cout << (failures ? "Codec tests FAILED" : "Codec tests SUCCESSFUL") << std::endl;
    return failures ? 1 : 0;
}
