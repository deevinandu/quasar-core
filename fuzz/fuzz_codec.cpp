// Fuzzes the image and byte decoders directly with arbitrary parameters, including
// combinations the header validator would allow but an encoder never produces.
// Input format: [w u8][h u8][levels u8][roi_step u8][bg_step u16][roi x,y,r u8 x3][stream...]
#include "codec.h"
#include "fuzz_common.h"

#include <cmath>

extern "C" int LLVMFuzzerTestOneInput(const uint8_t* data, size_t size) {
    if (size < 9) return 0;
    int w = 1 + data[0], h = 1 + data[1];
    ImageParams p;
    p.levels = data[2] % (qsr::MAX_LEVELS + 1);
    p.roi_step = (uint8_t)(1 + data[3] % 255);
    p.bg_step = (uint16_t)(data[4] | (data[5] << 8));
    ROI roi{data[6], data[7], data[8]};
    std::vector<uint8_t> stream(data + 9, data + size);

    GrayImage out(w, h);
    decode_image(stream, &roi, 1, p, out);

    std::vector<uint8_t> bytes;
    decode_bytes(stream, bytes, (uint64_t)w * h);
    return 0;
}

std::vector<std::vector<uint8_t>> fuzz_seeds() {
    std::vector<std::vector<uint8_t>> seeds;
    int w = 40, h = 30;
    GrayImage img(w, h);
    for (size_t i = 0; i < img.pixels.size(); ++i) img.pixels[i] = (uint8_t)(128 + 100 * std::sin(i * 0.05));
    ROI roi{10, 10, 8};
    for (uint16_t bg : {0, 20}) {
        ImageParams p; p.bg_step = bg; p.levels = (uint8_t)default_levels(w, h);
        auto enc = encode_image(img, &roi, 1, p);
        std::vector<uint8_t> s = {(uint8_t)(w - 1), (uint8_t)(h - 1), p.levels, 0, (uint8_t)(bg & 0xFF), (uint8_t)(bg >> 8), 10, 10, 8};
        s.insert(s.end(), enc.begin(), enc.end());
        seeds.push_back(s);
    }
    return seeds;
}
