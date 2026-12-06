// Fuzzes the receiver's archive path: header parsing, AEAD verification and
// image/byte decoding of a hostile .qsr frame.
#include "archive.h"
#include "fuzz_common.h"

#include <cmath>
#include <string>

static const uint8_t kKey[32] = {1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 16,
                                 17, 18, 19, 20, 21, 22, 23, 24, 25, 26, 27, 28, 29, 30, 31, 32};

extern "C" int LLVMFuzzerTestOneInput(const uint8_t* data, size_t size) {
    std::vector<uint8_t> archive(data, data + size);
    std::string error;
    quasar::unpack(archive, kKey, error);
    quasar::unpack(archive, nullptr, error);
    return 0;
}

std::vector<std::vector<uint8_t>> fuzz_seeds() {
    quasar::Mission m;
    m.rois = {{12, 10, 6}, {40, 20, 5}};
    m.timestamp_ms = 1;
    GrayImage img(48, 32);
    for (size_t i = 0; i < img.pixels.size(); ++i) img.pixels[i] = (uint8_t)(100 + 80 * std::sin(i * 0.1));
    ImageParams p; p.bg_step = 12;
    std::vector<uint8_t> blob(600);
    for (size_t i = 0; i < blob.size(); ++i) blob[i] = (uint8_t)("telemetry "[i % 10]);
    return {
        quasar::pack_image(img, p, m, nullptr),
        quasar::pack_image(img, p, m, kKey),
        quasar::pack_bytes(blob, m, nullptr),
        quasar::pack_bytes(blob, m, kKey),
    };
}
