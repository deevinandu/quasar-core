// Header serialization/validation and UDP reassembly hardening.
#include "quasar_format.h"
#include "udp_link.h"

#include <cstring>
#include <iostream>
#include <vector>

static int failures = 0;
static void check(bool ok, const char* name) {
    std::cout << (ok ? "[PASS] " : "[FAIL] ") << name << std::endl;
    if (!ok) failures++;
}

static std::vector<uint8_t> packet(uint32_t frame, uint16_t chunk, uint16_t total, uint16_t size, size_t actual) {
    std::vector<uint8_t> p(udp::PACKET_HEADER + actual, 0xAB);
    for (int i = 0; i < 4; ++i) p[i] = (frame >> (8 * i)) & 0xFF;
    p[4] = chunk & 0xFF; p[5] = chunk >> 8;
    p[6] = total & 0xFF; p[7] = total >> 8;
    p[8] = size & 0xFF; p[9] = size >> 8;
    return p;
}

static QuasarHeader valid_image_header() {
    QuasarHeader h;
    h.file_type = 2;
    h.flags = qsr::FLAG_WAVELET | qsr::FLAG_ENCRYPTED;
    h.width = 640; h.height = 480; h.original_size = 640 * 480;
    h.bg_step = 24; h.roi_step = 1; h.levels = 5;
    h.timestamp_ms = 1764547200123ull;
    h.est_x = 1.5f; h.est_y = -2.25f; h.est_z = 30.0f;
    h.target_id = 0xDEADBEEF;
    h.roi_count = 2;
    h.targets[0] = {100, 200, 50};
    h.targets[1] = {300, 400, 75};
    for (int i = 0; i < 12; ++i) h.nonce[i] = (uint8_t)i;
    return h;
}

int main() {
    std::string err;

    // --- Header ---
    {
        QuasarHeader h = valid_image_header();
        std::vector<uint8_t> buf(qsr::HEADER_SIZE + 8, 0xEE);
        h.serialize(buf.data());
        check(buf[qsr::HEADER_SIZE] == 0xEE, "serialize writes exactly HEADER_SIZE bytes");
        check(std::memcmp(buf.data(), "QSR2", 4) == 0, "magic is QSR2");
        check(buf[6] == (uint8_t)(640 * 480) && buf[7] == (uint8_t)((640 * 480) >> 8), "original_size is little-endian on the wire");

        auto p = QuasarHeader::parse(buf.data(), qsr::HEADER_SIZE, err);
        check(p && p->width == 640 && p->height == 480 && p->timestamp_ms == h.timestamp_ms &&
              p->est_y == -2.25f && p->target_id == 0xDEADBEEF && p->roi_count == 2 &&
              p->targets[1].r == 75 && std::memcmp(p->nonce, h.nonce, 12) == 0, "header round trip");

        check(!QuasarHeader::parse(buf.data(), qsr::HEADER_SIZE - 1, err), "rejects truncated header");

        auto mutate = [&](auto fn) { QuasarHeader m = valid_image_header(); fn(m); std::vector<uint8_t> b(qsr::HEADER_SIZE); m.serialize(b.data()); return QuasarHeader::parse(b.data(), b.size(), err).has_value(); };
        check(!mutate([](QuasarHeader& m) { m.roi_count = 9; }), "rejects roi_count > 8");
        check(!mutate([](QuasarHeader& m) { m.flags |= 0x10; }), "rejects unknown flags");
        check(!mutate([](QuasarHeader& m) { m.width = 65535; m.height = 65535; m.original_size = 65535ull * 65535; }), "rejects oversized image");
        check(!mutate([](QuasarHeader& m) { m.original_size = 5; }), "rejects size/dimension mismatch");
        check(!mutate([](QuasarHeader& m) { m.roi_step = 0; }), "rejects zero ROI step");
        check(!mutate([](QuasarHeader& m) { m.levels = 7; }), "rejects too many levels");
        check(!mutate([](QuasarHeader& m) { m.flags = qsr::FLAG_BINARY; m.original_size = qsr::MAX_ORIGINAL_SIZE + 1; }), "rejects oversized binary");

        std::vector<uint8_t> v1(qsr::HEADER_SIZE, 0); std::memcpy(v1.data(), "QSR1", 4);
        check(!QuasarHeader::parse(v1.data(), v1.size(), err), "rejects legacy QSR1 archives");
    }

    // --- UDP reassembly ---
    {
        QuasarRx rx;
        std::vector<uint8_t> out;
        auto feed = [&](const std::vector<uint8_t>& p) { return rx.ingest(p.data(), p.size(), out); };

        size_t d0 = rx.dropped_packets();
        feed(packet(1, 0, 2, 1400, 1300));     // data_size disagrees with datagram
        feed(packet(1, 2, 2, 10, 10));         // chunk_id >= total
        feed(packet(1, 0, 0, 10, 10));         // total == 0
        feed(packet(1, 0, 2, 10, 10));         // non-final chunk shorter than 1400
        feed(packet(1, 0, 1, 0, 0));           // empty payload
        std::vector<uint8_t> tiny(5, 0); rx.ingest(tiny.data(), tiny.size(), out);
        check(rx.dropped_packets() - d0 == 6 && rx.inflight_frames() == 0, "drops malformed packets without buffering");

        check(!feed(packet(7, 0, 2, 1400, 1400)), "partial frame not delivered");
        check(!feed(packet(7, 0, 2, 1400, 1400)) && rx.buffered_bytes() == 1400, "duplicate chunk ignored");
        check(!feed(packet(7, 1, 3, 5, 5)), "inconsistent total_chunks rejected");
        check(feed(packet(7, 1, 2, 5, 5)) && out.size() == 1405, "frame reassembled");
        check(rx.inflight_frames() == 0 && rx.buffered_bytes() == 0, "completed frame released");

        for (uint32_t f = 100; f < 120; ++f) feed(packet(f, 0, 3, 1400, 1400));
        check(rx.inflight_frames() <= 4, "in-flight frames capped");

        RxLimits small; small.max_buffered_bytes = 5000;
        QuasarRx rx2(small);
        std::vector<uint8_t> o2;
        for (uint16_t c = 0; c < 10; ++c) { auto p = packet(9, c, 20, 1400, 1400); rx2.ingest(p.data(), p.size(), o2); }
        check(rx2.buffered_bytes() <= 5000, "buffered bytes capped");

        RxLimits tiny_frames; tiny_frames.max_frame_bytes = 3000;
        QuasarRx rx3(tiny_frames);
        auto big = packet(1, 0, 100, 1400, 1400);
        check(!rx3.ingest(big.data(), big.size(), o2) && rx3.inflight_frames() == 0, "oversized frame announcement rejected");
    }

    std::cout << (failures ? "Protocol tests FAILED" : "Protocol tests SUCCESSFUL") << std::endl;
    return failures ? 1 : 0;
}
