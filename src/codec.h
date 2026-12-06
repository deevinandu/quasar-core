#ifndef QUASAR_CODEC_H
#define QUASAR_CODEC_H

#include <cstdint>
#include <vector>
#include "quasar_format.h"
#include "wavelet.h"

// Image pipeline: integer 5/3 wavelet -> ROI-aware per-subband quantization ->
// context-modelled adaptive range coding.
struct ImageParams {
    uint16_t bg_step = 24;  // background quantization step (0 = discard background)
    uint8_t roi_step = 1;   // ROI quantization step (1 = lossless)
    uint8_t levels = 0;     // wavelet decomposition depth
};

// Quantization step for a subband outside the ROIs. Integer-only, so the encoder and
// decoder always agree. Finer steps go to bands whose errors spread over more pixels.
uint32_t band_step(uint16_t bg_step, const Subband& band);

std::vector<uint8_t> encode_image(const GrayImage& img, const ROI* rois, int roi_count, const ImageParams& p);

// `out` must be sized (width/height set) by the caller. Returns false on a corrupt stream.
bool decode_image(const std::vector<uint8_t>& payload, const ROI* rois, int roi_count,
                  const ImageParams& p, GrayImage& out);

// Generic byte pipeline: order-1 (previous byte) adaptive bitwise range coder,
// falling back to stored bytes when the data does not compress.
std::vector<uint8_t> encode_bytes(const std::vector<uint8_t>& in);
bool decode_bytes(const std::vector<uint8_t>& in, std::vector<uint8_t>& out, uint64_t expected_size);

#endif // QUASAR_CODEC_H
