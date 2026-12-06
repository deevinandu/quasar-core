#ifndef QUASAR_FORMAT_H
#define QUASAR_FORMAT_H

#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>

// QSR2 wire format. Every field is serialized explicitly in little-endian order,
// so the bytes on the wire never depend on host endianness or struct padding.
// Archive layout: [header (QSR_HEADER_SIZE)] [payload] [16-byte tag if encrypted]
// When encrypted, the serialized header is the AEAD associated data: it is
// authenticated but stays readable.

struct ROI {
    uint16_t x;
    uint16_t y;
    uint16_t r;
};

namespace qsr {

constexpr char     MAGIC[4]        = {'Q', 'S', 'R', '2'};
constexpr size_t   MAX_ROIS        = 8;
constexpr size_t   HEADER_SIZE     = 107;

// Flags
constexpr uint8_t  FLAG_BINARY     = 0x01; // generic byte pipeline
constexpr uint8_t  FLAG_WAVELET    = 0x02;
constexpr uint8_t  FLAG_ENCRYPTED  = 0x80;
constexpr uint8_t  KNOWN_FLAGS     = FLAG_BINARY | FLAG_WAVELET | FLAG_ENCRYPTED;
constexpr uint8_t  MAX_LEVELS      = 6;

// Resource limits applied to every archive (local or received)
constexpr uint64_t MAX_ORIGINAL_SIZE = 64ull * 1024 * 1024;  // 64 MiB of source data
constexpr uint32_t MAX_PIXELS        = 4096u * 4096u;          // 16 MP
constexpr size_t   MAX_PAYLOAD_SIZE  = 1024 + 4 * MAX_PIXELS + 1024; // generous bound on compressed size

} // namespace qsr

struct QuasarHeader {
    uint8_t  file_type = 0;          // 0=Binary, 2=PGM
    uint8_t  flags = 0;              // qsr::FLAG_*
    uint64_t original_size = 0;      // Original size in bytes
    uint8_t  nonce[12] = {0};        // 96-bit ChaCha20 nonce
    uint16_t bg_step = 0;            // Background quantization step (0 = background discarded)
    uint8_t  roi_step = 0;           // ROI quantization step (1 = lossless)
    uint8_t  levels = 0;             // Wavelet decomposition depth
    uint16_t width = 0;
    uint16_t height = 0;
    uint64_t timestamp_ms = 0;       // Sender wall clock, ms since epoch (replay ordering)
    float    est_x = 0, est_y = 0, est_z = 0; // Drone pose
    uint32_t target_id = 0;
    uint8_t  roi_count = 0;          // 0..8
    ROI      targets[qsr::MAX_ROIS] = {};

    // Writes exactly qsr::HEADER_SIZE bytes.
    void serialize(uint8_t* out) const;

    // Parses and validates a header. Returns nullopt and sets `error` if the
    // bytes are not a well-formed QSR2 header within the resource limits.
    static std::optional<QuasarHeader> parse(const uint8_t* in, size_t len, std::string& error);
};

#endif // QUASAR_FORMAT_H
