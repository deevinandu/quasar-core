#ifndef QUASAR_ARCHIVE_H
#define QUASAR_ARCHIVE_H

// High-level Quasar API: build and open .qsr archives (the unit carried by the
// UDP transport). Everything the CLI does with archives goes through here.

#include <cstdint>
#include <optional>
#include <string>
#include <vector>

#include "codec.h"
#include "quasar_format.h"
#include "wavelet.h"

namespace quasar {

// Mission metadata carried (authenticated, unencrypted) in the header
struct Mission {
    float est_x = 0, est_y = 0, est_z = 0; // drone pose
    uint32_t target_id = 0;
    std::vector<ROI> rois;                 // at most 8
    uint64_t timestamp_ms = 0;             // 0 = current time
};

struct Decoded {
    QuasarHeader header;
    std::vector<uint8_t> data; // binary archives
    GrayImage image;           // image archives
    bool is_image() const { return header.flags & qsr::FLAG_WAVELET; }
};

// `key` is a 32-byte PSK, or nullptr for an unencrypted archive.
// The image's wavelet depth is chosen automatically (params.levels is ignored).
// Throws std::invalid_argument on more than 8 ROIs or out-of-range sizes.
std::vector<uint8_t> pack_image(const GrayImage& img, const ImageParams& params, const Mission& mission, const uint8_t* key);
std::vector<uint8_t> pack_bytes(const std::vector<uint8_t>& data, const Mission& mission, const uint8_t* key);

// Validates, authenticates/decrypts and decompresses an archive. Never throws on
// malformed input: returns nullopt and sets `error` instead.
std::optional<Decoded> unpack(const std::vector<uint8_t>& archive, const uint8_t* key, std::string& error);

// Receiver policy: optionally rejects unauthenticated frames, and rejects
// authenticated frames whose timestamp is not newer than the last accepted one.
class FrameGate {
public:
    explicit FrameGate(bool require_authentication) : require_auth(require_authentication) {}
    bool accept(const QuasarHeader& header, std::string& reason);

private:
    bool require_auth;
    uint64_t last_timestamp = 0;
};

// Strict PSK parsing: exactly 64 hex characters, surrounding whitespace ignored.
bool parse_hex_key(std::string hex, uint8_t key[32]);

uint64_t now_ms();

} // namespace quasar

#endif // QUASAR_ARCHIVE_H
