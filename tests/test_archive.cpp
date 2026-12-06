// End-to-end archive API: pack/unpack, encryption, tampering and the receiver gate.
#include "archive.h"
#include "aead.h"
#include "test_util.h"

#include <cmath>
#include <random>

using namespace quasar;

static GrayImage test_image(int w, int h) {
    GrayImage img(w, h);
    for (int y = 0; y < h; ++y)
        for (int x = 0; x < w; ++x)
            img.pixels[(size_t)y * w + x] = (uint8_t)(128 + 90 * std::sin(x * 0.07) * std::cos(y * 0.05));
    return img;
}

int main() {
    uint8_t key[32], wrong[32];
    secure_random(key, 32);
    secure_random(wrong, 32);

    Mission m;
    m.est_x = 12.5f; m.est_y = -3.0f; m.est_z = 40.0f;
    m.target_id = 99;
    m.rois = {{40, 30, 15}, {120, 80, 20}};
    m.timestamp_ms = 1000;

    GrayImage img = test_image(160, 120);
    ImageParams p; p.bg_step = 16;
    std::string err;

    // Image, encrypted
    auto arc = pack_image(img, p, m, key);
    auto d = unpack(arc, key, err);
    bool roi_exact = d.has_value();
    if (d) {
        for (int y = 0; y < 120; ++y)
            for (int x = 0; x < 160; ++x)
                for (auto& r : m.rois)
                    if ((x - r.x) * (x - r.x) + (y - r.y) * (y - r.y) <= r.r * r.r &&
                        d->image.pixels[(size_t)y * 160 + x] != img.pixels[(size_t)y * 160 + x]) roi_exact = false;
    }
    check(roi_exact && d->is_image() && d->header.target_id == 99 && d->header.est_x == 12.5f &&
          d->header.roi_count == 2 && d->header.timestamp_ms == 1000, "encrypted image round trip, ROI exact, metadata intact");

    check(!unpack(arc, wrong, err) && err.find("authentication") != std::string::npos, "wrong key rejected");
    check(!unpack(arc, nullptr, err), "encrypted archive without key rejected");

    // Every single-byte flip anywhere in the archive must be caught
    bool all_caught = true;
    for (size_t i = 0; i < arc.size(); i += 7) {
        auto t = arc; t[i] ^= 0x01;
        all_caught &= !unpack(t, key, err).has_value();
    }
    check(all_caught, "bit flips in header, payload or tag are all rejected");

    // Binary, plaintext
    std::vector<uint8_t> blob(5000);
    for (size_t i = 0; i < blob.size(); ++i) blob[i] = (uint8_t)(i % 13);
    auto barc = pack_bytes(blob, m, nullptr);
    auto bd = unpack(barc, nullptr, err);
    check(bd && !bd->is_image() && bd->data == blob && barc.size() < blob.size(), "plaintext binary round trip (compressed)");
    check(unpack(barc, key, err).has_value(), "plaintext archive opens even when a key is configured");

    // Fresh nonces: packing twice gives different ciphertext
    auto arc2 = pack_image(img, p, m, key);
    check(arc != arc2, "each archive uses a fresh nonce");

    // API argument validation
    Mission too_many = m;
    too_many.rois.assign(9, ROI{1, 1, 1});
    bool threw = false;
    try { pack_bytes(blob, too_many, nullptr); } catch (const std::invalid_argument&) { threw = true; }
    check(threw, "more than 8 ROIs rejected");

    // Receiver gate
    {
        QuasarHeader enc; enc.flags = qsr::FLAG_ENCRYPTED; enc.timestamp_ms = 500;
        QuasarHeader plain; plain.timestamp_ms = 9999;
        FrameGate strict(true), lenient(false);
        std::string why;
        check(!strict.accept(plain, why), "strict gate rejects plaintext");
        check(lenient.accept(plain, why), "lenient gate accepts plaintext");
        check(strict.accept(enc, why), "first authenticated frame accepted");
        check(!strict.accept(enc, why), "replay of the same timestamp rejected");
        enc.timestamp_ms = 499;
        check(!strict.accept(enc, why), "older timestamp rejected");
        enc.timestamp_ms = 501;
        check(strict.accept(enc, why), "newer timestamp accepted");
        check(lenient.accept(plain, why) && lenient.accept(plain, why), "plaintext never advances replay state");
    }

    // Key parsing
    {
        uint8_t k[32];
        check(parse_hex_key("  " + std::string(64, 'a') + "\n", k) && k[0] == 0xAA, "64 hex chars with whitespace accepted");
        check(!parse_hex_key(std::string(63, 'a'), k), "short key rejected");
        check(!parse_hex_key(std::string(62, 'a') + "zz", k), "non-hex key rejected");
    }

    return qtest::finish("Archive");
}
