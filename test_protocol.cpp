// Header serialization/validation and UDP reassembly hardening.
#include "quasar_format.h"
#include "udp_link.h"

#include <cstring>
#include <iostream>
#include <random>
#include <string>
#include <vector>

static int failures = 0;
static void check(bool ok, const std::string& name) {
    std::cout << (ok ? "[PASS] " : "[FAIL] ") << name << std::endl;
    if (!ok) failures++;
}

// Raw packet: frame_id | frame_bytes | index | group | parity | payload
static std::vector<uint8_t> packet(uint32_t frame, uint32_t bytes, uint16_t index, uint8_t group, uint8_t parity, size_t payload) {
    std::vector<uint8_t> p(udp::PACKET_HEADER + payload, 0xAB);
    for (int i = 0; i < 4; ++i) { p[i] = (frame >> (8 * i)) & 0xFF; p[4 + i] = (bytes >> (8 * i)) & 0xFF; }
    p[8] = index & 0xFF; p[9] = index >> 8;
    p[10] = group; p[11] = parity;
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
        auto feed = [&](const std::vector<uint8_t>& p, const std::string& src = "A") { return rx.ingest(src, p.data(), p.size(), out); };

        size_t d0 = rx.stats().dropped;
        feed(packet(1, 2800, 0, 16, 2, 1300));   // payload shorter than a full data shard
        feed(packet(1, 2800, 4, 16, 2, 1400));   // index beyond data + parity
        feed(packet(1, 0, 0, 16, 2, 10));        // zero-length frame
        feed(packet(1, 2800, 0, 0, 2, 1400));    // group size 0
        feed(packet(1, 2800, 0, 16, 33, 1400));  // too much parity
        feed(packet(1, 1405, 1, 16, 0, 10));     // final shard wrong length (should be 5)
        std::vector<uint8_t> tiny(5, 0); rx.ingest("A", tiny.data(), tiny.size(), out);
        check(rx.stats().dropped - d0 == 7 && rx.inflight_frames() == 0, "drops malformed packets without buffering");

        check(!feed(packet(7, 1405, 0, 16, 0, 1400)), "partial frame not delivered");
        check(!feed(packet(7, 1405, 0, 16, 0, 1400)) && rx.buffered_bytes() == 1400, "duplicate packet ignored");
        check(!feed(packet(7, 2805, 1, 16, 0, 1400)), "inconsistent frame size rejected");
        check(feed(packet(7, 1405, 1, 16, 0, 5)) && out.size() == 1405, "frame reassembled");
        check(rx.inflight_frames() == 0 && rx.buffered_bytes() == 0, "completed frame released");

        // Same frame id from two senders does not mix
        feed(packet(9, 1405, 0, 16, 0, 1400), "A");
        check(!feed(packet(9, 1405, 1, 16, 0, 5), "B") && rx.inflight_frames() == 2, "frames keyed per sender");

        QuasarRx rx_cap;
        for (uint32_t f = 100; f < 120; ++f) { auto p = packet(f, 4200, 0, 16, 0, 1400); rx_cap.ingest("S" + std::to_string(f), p.data(), p.size(), out); }
        check(rx_cap.inflight_frames() <= 8, "in-flight frames capped");

        RxLimits small; small.max_buffered_bytes = 5000;
        QuasarRx rx2(small);
        std::vector<uint8_t> o2;
        for (uint16_t c = 0; c < 10; ++c) { auto p = packet(9, 28000, c, 16, 0, 1400); rx2.ingest("A", p.data(), p.size(), o2); }
        check(rx2.buffered_bytes() <= 5000, "buffered bytes capped");

        RxLimits tiny_frames; tiny_frames.max_frame_bytes = 3000;
        QuasarRx rx3(tiny_frames);
        auto big = packet(1, 140000, 0, 16, 0, 1400);
        check(!rx3.ingest("A", big.data(), big.size(), o2) && rx3.inflight_frames() == 0, "oversized frame announcement rejected");
    }

    // --- FEC under packet loss ---
    {
        std::mt19937 rng(5);
        std::vector<uint8_t> frame(45 * 1400 + 321); // 46 data shards, balanced groups of 16/15/15
        for (auto& b : frame) b = (uint8_t)rng();
        TxOptions opts; opts.group = 16; opts.parity = 2;
        std::vector<std::vector<uint8_t>> pkts;
        check(QuasarTx::packetize(frame, 77, opts, pkts) && pkts.size() == 46 + 3 * 2, "packetize 46 data + 6 parity");

        auto deliver = [&](const std::vector<bool>& lost, std::vector<uint8_t>& out, QuasarRx& rx) {
            bool done = false;
            for (size_t i = 0; i < pkts.size(); ++i)
                if (!lost[i]) done |= rx.ingest("D", pkts[i].data(), pkts[i].size(), out);
            return done;
        };

        // Interleaving: a burst of 6 consecutive losses is spread 2 per group and fully repaired
        bool burst_ok = true;
        for (size_t start = 0; start + 6 <= pkts.size(); ++start) {
            std::vector<bool> lost(pkts.size(), false);
            for (size_t i = start; i < start + 6; ++i) lost[i] = true;
            QuasarRx rx; std::vector<uint8_t> out;
            burst_ok &= deliver(lost, out, rx) && out == frame;
        }
        check(burst_ok, "any 6-packet burst loss is repaired (interleaved groups)");

        // Random loss: success iff every group lost <= parity packets
        int ok = 0, expected_ok = 0, wrong = 0;
        for (int trial = 0; trial < 400; ++trial) {
            std::vector<bool> lost(pkts.size());
            for (size_t i = 0; i < lost.size(); ++i) lost[i] = (rng() % 100) < 5;
            QuasarRx rx; std::vector<uint8_t> out;
            bool done = deliver(lost, out, rx);
            int per_group[3] = {0, 0, 0};
            for (size_t i = 0; i < pkts.size(); ++i) {
                if (!lost[i]) continue;
                uint16_t idx = (uint16_t)(pkts[i][8] | (pkts[i][9] << 8));
                per_group[idx < 46 ? (idx < 16 ? 0 : (idx - 16) / 15 + 1) : (idx - 46) / 2]++;
            }
            bool recoverable = per_group[0] <= 2 && per_group[1] <= 2 && per_group[2] <= 2;
            expected_ok += recoverable;
            ok += done && out == frame;
            wrong += done && out != frame;
        }
        check(ok == expected_ok && wrong == 0, "5% random loss: " + std::to_string(ok) + "/400 frames delivered, exactly the recoverable ones");

        // Same loss without FEC loses most frames
        TxOptions nofec; nofec.parity = 0;
        std::vector<std::vector<uint8_t>> plain;
        QuasarTx::packetize(frame, 78, nofec, plain);
        int plain_ok = 0;
        for (int trial = 0; trial < 400; ++trial) {
            QuasarRx rx; std::vector<uint8_t> out; bool done = false;
            for (auto& p : plain) if ((rng() % 100) >= 5) done |= rx.ingest("D", p.data(), p.size(), out);
            plain_ok += done;
        }
        check(plain_ok < ok, "without FEC only " + std::to_string(plain_ok) + "/400 frames survive 5% loss");

        // Newest frame wins: a completed newer frame discards an older partial one from the same sender
        QuasarRx rx; std::vector<uint8_t> out;
        std::vector<std::vector<uint8_t>> older, newer;
        QuasarTx::packetize(frame, 200, opts, older);
        QuasarTx::packetize(std::vector<uint8_t>(3000, 7), 201, opts, newer);
        for (size_t i = 0; i < 10; ++i) rx.ingest("D", older[i].data(), older[i].size(), out);
        bool got = false;
        for (auto& p : newer) got |= rx.ingest("D", p.data(), p.size(), out);
        check(got && rx.inflight_frames() == 0 && rx.stats().superseded == 1, "newer frame supersedes older partial frame");
    }

    std::cout << (failures ? "Protocol tests FAILED" : "Protocol tests SUCCESSFUL") << std::endl;
    return failures ? 1 : 0;
}
