#include "archive.h"
#include "aead.h"

#include <algorithm>
#include <cctype>
#include <chrono>
#include <stdexcept>

namespace quasar {

namespace {

QuasarHeader base_header(const Mission& m) {
    if (m.rois.size() > qsr::MAX_ROIS) throw std::invalid_argument("at most 8 ROIs are supported");
    QuasarHeader h;
    h.timestamp_ms = m.timestamp_ms ? m.timestamp_ms : now_ms();
    h.est_x = m.est_x; h.est_y = m.est_y; h.est_z = m.est_z;
    h.target_id = m.target_id;
    h.roi_count = (uint8_t)m.rois.size();
    for (size_t k = 0; k < m.rois.size(); ++k) h.targets[k] = m.rois[k];
    return h;
}

// header || payload [|| tag], encrypting with the serialized header as associated data
std::vector<uint8_t> seal(QuasarHeader& h, std::vector<uint8_t> payload, const uint8_t* key) {
    if (key) {
        h.flags |= qsr::FLAG_ENCRYPTED;
        secure_random(h.nonce, sizeof(h.nonce));
    }
    std::vector<uint8_t> out(qsr::HEADER_SIZE);
    h.serialize(out.data());
    uint8_t tag[AEAD_TAG_SIZE];
    if (key) aead_encrypt(payload, key, h.nonce, out.data(), qsr::HEADER_SIZE, tag);
    out.insert(out.end(), payload.begin(), payload.end());
    if (key) out.insert(out.end(), tag, tag + AEAD_TAG_SIZE);
    return out;
}

int hex_value(char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

} // namespace

std::vector<uint8_t> pack_image(const GrayImage& img, const ImageParams& params, const Mission& mission, const uint8_t* key) {
    if (img.width <= 0 || img.height <= 0 || img.width > 0xFFFF || img.height > 0xFFFF ||
        (uint64_t)img.width * img.height > qsr::MAX_PIXELS || img.pixels.size() != (size_t)img.width * img.height)
        throw std::invalid_argument("image dimensions out of range");
    if (params.roi_step == 0) throw std::invalid_argument("ROI step must be at least 1");

    QuasarHeader h = base_header(mission);
    ImageParams p = params;
    p.levels = (uint8_t)default_levels(img.width, img.height);
    h.file_type = 2;
    h.flags = qsr::FLAG_WAVELET;
    h.original_size = (uint64_t)img.width * img.height;
    h.width = (uint16_t)img.width;
    h.height = (uint16_t)img.height;
    h.bg_step = p.bg_step;
    h.roi_step = p.roi_step;
    h.levels = p.levels;
    return seal(h, encode_image(img, mission.rois.data(), (int)mission.rois.size(), p), key);
}

std::vector<uint8_t> pack_bytes(const std::vector<uint8_t>& data, const Mission& mission, const uint8_t* key) {
    if (data.size() > qsr::MAX_ORIGINAL_SIZE) throw std::invalid_argument("data exceeds 64 MiB limit");
    QuasarHeader h = base_header(mission);
    h.flags = qsr::FLAG_BINARY;
    h.original_size = data.size();
    return seal(h, encode_bytes(data), key);
}

std::optional<Decoded> unpack(const std::vector<uint8_t>& archive, const uint8_t* key, std::string& error) {
    auto parsed = QuasarHeader::parse(archive.data(), archive.size(), error);
    if (!parsed) return std::nullopt;
    Decoded out{*parsed, {}, {}};
    const QuasarHeader& h = out.header;

    size_t body_len = archive.size() - qsr::HEADER_SIZE;
    std::vector<uint8_t> payload;

    if (h.flags & qsr::FLAG_ENCRYPTED) {
        if (!key) { error = "frame is encrypted but no PSK is configured"; return std::nullopt; }
        if (body_len < AEAD_TAG_SIZE) { error = "truncated (missing auth tag)"; return std::nullopt; }
        size_t ct_len = body_len - AEAD_TAG_SIZE;
        if (ct_len > qsr::MAX_PAYLOAD_SIZE) { error = "payload exceeds limit"; return std::nullopt; }
        payload.assign(archive.begin() + qsr::HEADER_SIZE, archive.begin() + qsr::HEADER_SIZE + ct_len);
        const uint8_t* tag = archive.data() + qsr::HEADER_SIZE + ct_len;
        if (!aead_decrypt(payload, key, h.nonce, archive.data(), qsr::HEADER_SIZE, tag)) {
            error = "authentication failed (wrong PSK or tampered frame)";
            return std::nullopt;
        }
    } else {
        if (body_len > qsr::MAX_PAYLOAD_SIZE) { error = "payload exceeds limit"; return std::nullopt; }
        payload.assign(archive.begin() + qsr::HEADER_SIZE, archive.end());
    }

    bool ok;
    if (out.is_image()) {
        ImageParams p;
        p.bg_step = h.bg_step;
        p.roi_step = h.roi_step;
        p.levels = h.levels;
        out.image = GrayImage(h.width, h.height);
        ok = decode_image(payload, h.targets, h.roi_count, p, out.image);
    } else {
        ok = decode_bytes(payload, out.data, h.original_size);
    }
    if (!ok) { error = "corrupt compressed stream"; return std::nullopt; }
    return out;
}

bool FrameGate::accept(const QuasarHeader& h, std::string& reason) {
    if (!(h.flags & qsr::FLAG_ENCRYPTED)) {
        if (require_auth) { reason = "unencrypted (use --allow-plaintext to accept)"; return false; }
        return true; // plaintext timestamps are unauthenticated, so they can't drive replay state
    }
    if (h.timestamp_ms <= last_timestamp) { reason = "replayed or out-of-order timestamp"; return false; }
    last_timestamp = h.timestamp_ms;
    return true;
}

bool parse_hex_key(std::string hex, uint8_t key[32]) {
    auto not_space = [](unsigned char c) { return !std::isspace(c); };
    hex.erase(hex.begin(), std::find_if(hex.begin(), hex.end(), not_space));
    hex.erase(std::find_if(hex.rbegin(), hex.rend(), not_space).base(), hex.end());
    if (hex.size() != 64) return false;
    for (size_t i = 0; i < 32; ++i) {
        int hi = hex_value(hex[2 * i]), lo = hex_value(hex[2 * i + 1]);
        if (hi < 0 || lo < 0) return false;
        key[i] = (uint8_t)((hi << 4) | lo);
    }
    return true;
}

uint64_t now_ms() {
    using namespace std::chrono;
    return (uint64_t)duration_cast<milliseconds>(system_clock::now().time_since_epoch()).count();
}

} // namespace quasar
