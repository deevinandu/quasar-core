#include "quasar_format.h"

#include <bit>
#include <cstring>

namespace {

struct Writer {
    uint8_t* p;
    void u8(uint8_t v) { *p++ = v; }
    void u16(uint16_t v) { for (int i = 0; i < 2; ++i) *p++ = (v >> (8 * i)) & 0xFF; }
    void u32(uint32_t v) { for (int i = 0; i < 4; ++i) *p++ = (v >> (8 * i)) & 0xFF; }
    void u64(uint64_t v) { for (int i = 0; i < 8; ++i) *p++ = (v >> (8 * i)) & 0xFF; }
    void f32(float v) { u32(std::bit_cast<uint32_t>(v)); }
    void bytes(const void* src, size_t n) { std::memcpy(p, src, n); p += n; }
};

struct Reader {
    const uint8_t* p;
    uint8_t u8() { return *p++; }
    uint16_t u16() { uint16_t v = 0; for (int i = 0; i < 2; ++i) v |= (uint16_t)(*p++) << (8 * i); return v; }
    uint32_t u32() { uint32_t v = 0; for (int i = 0; i < 4; ++i) v |= (uint32_t)(*p++) << (8 * i); return v; }
    uint64_t u64() { uint64_t v = 0; for (int i = 0; i < 8; ++i) v |= (uint64_t)(*p++) << (8 * i); return v; }
    float f32() { return std::bit_cast<float>(u32()); }
    void bytes(void* dst, size_t n) { std::memcpy(dst, p, n); p += n; }
};

} // namespace

void QuasarHeader::serialize(uint8_t* out) const {
    Writer w{out};
    w.bytes(qsr::MAGIC, 4);
    w.u8(file_type);
    w.u8(flags);
    w.u64(original_size);
    w.bytes(nonce, 12);
    w.u16(bg_step);
    w.u8(roi_step);
    w.u8(levels);
    w.u16(width);
    w.u16(height);
    w.u64(timestamp_ms);
    w.f32(est_x); w.f32(est_y); w.f32(est_z);
    w.u32(target_id);
    w.u8(roi_count);
    for (size_t i = 0; i < qsr::MAX_ROIS; ++i) {
        w.u16(targets[i].x); w.u16(targets[i].y); w.u16(targets[i].r);
    }
}

std::optional<QuasarHeader> QuasarHeader::parse(const uint8_t* in, size_t len, std::string& error) {
    if (len < qsr::HEADER_SIZE) { error = "truncated header"; return std::nullopt; }
    if (std::memcmp(in, qsr::MAGIC, 4) != 0) { error = "bad magic (not a QSR2 archive)"; return std::nullopt; }

    Reader r{in + 4};
    QuasarHeader h;
    h.file_type = r.u8();
    h.flags = r.u8();
    h.original_size = r.u64();
    r.bytes(h.nonce, 12);
    h.bg_step = r.u16();
    h.roi_step = r.u8();
    h.levels = r.u8();
    h.width = r.u16();
    h.height = r.u16();
    h.timestamp_ms = r.u64();
    h.est_x = r.f32(); h.est_y = r.f32(); h.est_z = r.f32();
    h.target_id = r.u32();
    h.roi_count = r.u8();
    for (size_t i = 0; i < qsr::MAX_ROIS; ++i) {
        h.targets[i].x = r.u16(); h.targets[i].y = r.u16(); h.targets[i].r = r.u16();
    }

    if (h.flags & ~qsr::KNOWN_FLAGS) { error = "unknown flag bits"; return std::nullopt; }
    if (h.roi_count > qsr::MAX_ROIS) { error = "roi_count > 8"; return std::nullopt; }
    if (h.original_size > qsr::MAX_ORIGINAL_SIZE) { error = "original_size exceeds limit"; return std::nullopt; }

    bool wavelet = h.flags & qsr::FLAG_WAVELET;
    bool binary = h.flags & qsr::FLAG_BINARY;
    if (wavelet == binary) { error = "exactly one of wavelet/binary pipeline must be set"; return std::nullopt; }
    if (wavelet) {
        uint64_t px = (uint64_t)h.width * h.height;
        if (h.width == 0 || h.height == 0 || px > qsr::MAX_PIXELS) { error = "image dimensions out of range"; return std::nullopt; }
        if (h.original_size != px) { error = "original_size does not match dimensions"; return std::nullopt; }
        if (h.roi_step == 0) { error = "invalid ROI quantization step"; return std::nullopt; }
        if (h.levels > qsr::MAX_LEVELS) { error = "too many wavelet levels"; return std::nullopt; }
    }
    return h;
}
