/**
 * Quasar Protocol - Comprehensive Mission Edition (v2.4)
 *
 * Author: Deevinandu
 * Purpose: Multipurpose telemetry/archive tool for ISRO IRoC-U and Thesis.
 *
 * Command-line front end. All archive logic lives in archive.h (libquasar).
 */

#include <cctype>
#include <cstdlib>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <iomanip>
#include <iostream>
#include <optional>
#include <stdexcept>
#include <string>
#include <vector>

#include "aead.h"
#include "archive.h"
#include "udp_link.h"

namespace fs = std::filesystem;

namespace {

void print_hex(const std::string& label, const uint8_t* data, size_t len) {
    std::cout << label << ": ";
    for (size_t i = 0; i < len; ++i)
        std::cout << std::hex << std::setw(2) << std::setfill('0') << static_cast<int>(data[i]);
    std::cout << std::dec << std::endl;
}

struct KeySource {
    std::string key_file;
    std::string key_arg;
};

// Resolution order: --key-file, $QUASAR_KEY, --key. Returns nullopt if none was given;
// throws on a malformed key so a typo can never silently become a weak key.
std::optional<std::vector<uint8_t>> load_key(const KeySource& src) {
    std::string text, origin;
    if (!src.key_file.empty()) {
        std::ifstream f(src.key_file);
        if (!f) throw std::runtime_error("cannot read key file: " + src.key_file);
        std::getline(f, text);
        origin = "key file";
    } else if (const char* env = std::getenv("QUASAR_KEY"); env && *env) {
        text = env;
        origin = "$QUASAR_KEY";
    } else if (!src.key_arg.empty()) {
        text = src.key_arg;
        origin = "--key";
        std::cerr << "[Security] Warning: --key exposes the PSK in process listings and shell history; "
                     "prefer --key-file or $QUASAR_KEY." << std::endl;
    } else {
        return std::nullopt;
    }
    std::vector<uint8_t> key(32);
    if (!quasar::parse_hex_key(text, key.data()))
        throw std::runtime_error("invalid PSK from " + origin + ": expected exactly 64 hex characters");
    return key;
}

int parse_port(const char* s) {
    int p = std::stoi(s);
    if (p <= 0 || p > 65535) throw std::out_of_range("port out of range");
    return p;
}

uint16_t parse_u16(const char* s) {
    unsigned long v = std::stoul(s);
    if (v > 0xFFFF) throw std::out_of_range("value exceeds 65535");
    return (uint16_t)v;
}

bool read_file(const std::string& path, uint64_t limit, std::vector<uint8_t>& out, std::string& error) {
    std::error_code ec;
    uint64_t size = fs::file_size(path, ec);
    if (ec) { error = "cannot open " + path; return false; }
    if (size > limit) { error = path + " exceeds the size limit"; return false; }
    out.resize(size);
    std::ifstream in(path, std::ios::binary);
    if (!in.read((char*)out.data(), (std::streamsize)size)) { error = "read failed: " + path; return false; }
    return true;
}

bool write_output(const quasar::Decoded& d, const std::string& base, std::string& written) {
    if (d.is_image()) {
        written = base + ".pgm";
        return savePGM(written, d.image);
    }
    written = base + ".bin";
    std::ofstream out(written, std::ios::binary);
    out.write((const char*)d.data.data(), (std::streamsize)d.data.size());
    return (bool)out;
}

void print_usage(const char* prog) {
    std::cerr << "Quasar Protocol v2.4 | Systems Engineer: Deevinandu\n"
              << "Usage: " << prog << " <input/port> [options...]\n\n"
              << "Modes:\n"
              << "  --tx <host> <port>    Stream mission data to GCS via UDP (IPv4, IPv6 or hostname)\n"
              << "  --rx <port>           Listen as GCS (Base Station)\n"
              << "  --unpack              Restore a local .qsr file to disk\n\n"
              << "Multi-ROI Logic (ISRO IRoC-U):\n"
              << "  --roi <x> <y> <r>     Define high-detail target (Max 8)\n"
              << "  --est_x, --est_y, --est_z   Drone pose telemetry\n"
              << "  --id <uint>           Target feature identification ID\n\n"
              << "Security:\n"
              << "  --encrypt             Enable ChaCha20-Poly1305 authenticated encryption\n"
              << "  --key-file <path>     Read 256-bit PSK (64 hex chars) from file (preferred)\n"
              << "                        $QUASAR_KEY is used if no key file is given\n"
              << "  --key <hex>           PSK on the command line (visible in process list)\n"
              << "  --allow-plaintext     Rx: accept unencrypted frames even when a PSK is set\n"
              << "\nTransport (--tx):\n"
              << "  --fec <0-32>          Reed-Solomon parity packets per 16 data packets (default 2; 0 = off)\n"
              << "  --rate <kbps>         Pacing rate in kbit/s (default 100000; 0 = unpaced)\n"
              << "\nCompression (images):\n"
              << "  --roi-step <1-255>    ROI quantization step (default 1 = lossless)\n"
              << "  --bg-step <0-65535>   Background quantization step (default 24; 0 = drop background)\n";
}

struct Options {
    std::string input;
    bool unpack = false, tx = false, rx = false, encrypt = false, allow_plaintext = false;
    std::string tx_host = "127.0.0.1";
    int tx_port = 0, rx_port = 0;
    KeySource key_src;
    ImageParams image;
    TxOptions transport;
    quasar::Mission mission;
};

Options parse_args(int argc, char* argv[]) {
    Options o;
    o.input = argv[1];
    for (int i = 1; i < argc; ++i) {
        std::string arg = argv[i];
        auto need = [&](int n) {
            if (i + n >= argc) throw std::invalid_argument("needs " + std::to_string(n) + " value(s)");
        };
        try {
            if (arg == "--unpack") o.unpack = true;
            else if (arg == "--tx") { need(2); o.tx = true; o.tx_host = argv[++i]; o.tx_port = parse_port(argv[++i]); }
            else if (arg == "--rx") { need(1); o.rx = true; o.rx_port = parse_port(argv[++i]); }
            else if (arg == "--encrypt") o.encrypt = true;
            else if (arg == "--allow-plaintext") o.allow_plaintext = true;
            else if (arg == "--key") { need(1); o.key_src.key_arg = argv[++i]; }
            else if (arg == "--key-file") { need(1); o.key_src.key_file = argv[++i]; }
            else if (arg == "--scale") throw std::invalid_argument("--scale was replaced by --roi-step / --bg-step");
            else if (arg == "--bg-step") { need(1); o.image.bg_step = parse_u16(argv[++i]); }
            else if (arg == "--roi-step") {
                need(1);
                uint16_t v = parse_u16(argv[++i]);
                if (v < 1 || v > 255) throw std::out_of_range("--roi-step must be 1-255");
                o.image.roi_step = (uint8_t)v;
            }
            else if (arg == "--fec") {
                need(1);
                unsigned long v = std::stoul(argv[++i]);
                if (v > udp::MAX_PARITY) throw std::out_of_range("--fec must be 0-32");
                o.transport.parity = (uint8_t)v;
            }
            else if (arg == "--rate") {
                need(1);
                unsigned long v = std::stoul(argv[++i]);
                if (v > UINT32_MAX) throw std::out_of_range("--rate too large");
                o.transport.rate_kbps = (uint32_t)v;
            }
            else if (arg == "--roi") {
                need(3);
                ROI r;
                r.x = parse_u16(argv[++i]);
                r.y = parse_u16(argv[++i]);
                r.r = parse_u16(argv[++i]);
                o.mission.rois.push_back(r);
            }
            else if (arg == "--est_x") { need(1); o.mission.est_x = std::stof(argv[++i]); }
            else if (arg == "--est_y") { need(1); o.mission.est_y = std::stof(argv[++i]); }
            else if (arg == "--est_z") { need(1); o.mission.est_z = std::stof(argv[++i]); }
            else if (arg == "--id") {
                need(1);
                unsigned long v = std::stoul(argv[++i]);
                if (v > UINT32_MAX) throw std::out_of_range("id exceeds 32 bits");
                o.mission.target_id = (uint32_t)v;
            }
            else if (arg.rfind("--", 0) == 0) throw std::invalid_argument("unknown option");
        } catch (const std::invalid_argument& e) {
            throw std::invalid_argument("'" + arg + "': " + e.what());
        } catch (const std::out_of_range& e) {
            throw std::invalid_argument("'" + arg + "': " + e.what());
        }
    }
    if (o.mission.rois.size() > qsr::MAX_ROIS) throw std::invalid_argument("at most 8 --roi targets are supported");
    return o;
}

// =========================================================================
//                            RECEIVER MODE (GCS)
// =========================================================================
int run_receiver(const Options& o, const std::optional<std::vector<uint8_t>>& key) {
    QuasarRx rx;
    if (!rx.open(o.rx_port)) return 1;
    std::cout << "[GCS] Listening on UDP Port " << o.rx_port << "..." << std::endl;
    if (key && !o.allow_plaintext) std::cout << "[GCS] PSK loaded: unencrypted frames will be rejected." << std::endl;

    quasar::FrameGate gate(key && !o.allow_plaintext);
    RxStats last_stats;
    std::vector<uint8_t> frame;

    while (rx.receive(frame)) {
        const RxStats& now = rx.stats();
        std::cout << "[Rx] Frame reassembled (" << frame.size() << " bytes";
        if (now.recovered > last_stats.recovered) std::cout << ", FEC repaired " << now.recovered - last_stats.recovered << " packets";
        if (now.superseded > last_stats.superseded) std::cout << ", " << now.superseded - last_stats.superseded << " older frame(s) superseded";
        if (now.expired > last_stats.expired) std::cout << ", " << now.expired - last_stats.expired << " incomplete frame(s) expired";
        std::cout << ")" << std::endl;
        last_stats = now;

        std::string error;
        auto decoded = quasar::unpack(frame, key ? key->data() : nullptr, error);
        if (!decoded) { std::cerr << "[Rx] Dropped frame: " << error << std::endl; continue; }
        const QuasarHeader& header = decoded->header;
        if (!gate.accept(header, error)) { std::cerr << "[Rx] Dropped frame: " << error << std::endl; continue; }

        bool encrypted = header.flags & qsr::FLAG_ENCRYPTED;
        std::cout << "\n----------------------------------------" << std::endl;
        std::cout << "[!] INCOMING MISSION DATA | Target ID: " << header.target_id
                  << (encrypted ? " [authenticated]" : " [UNAUTHENTICATED]") << std::endl;
        std::cout << " -> Drone Pose: (" << header.est_x << ", " << header.est_y << ", " << header.est_z << ")" << std::endl;
        std::cout << " -> Saliency Bubbles Active: " << (int)header.roi_count << std::endl;
        for (int k = 0; k < header.roi_count; k++) {
            std::cout << "    [" << k << "] Focus Point: (" << header.targets[k].x << ", " << header.targets[k].y
                      << ") | Radius: " << header.targets[k].r << "px" << std::endl;
        }
        std::cout << "----------------------------------------" << std::endl;

        std::string written;
        std::string base = "rx_" + std::to_string(std::time(nullptr)) + "_" + std::to_string(header.timestamp_ms % 1000);
        if (write_output(*decoded, base, written))
            std::cout << "[Rx] Data Recovered: " << written << std::endl;
        else
            std::cerr << "[Rx] Failed to write " << written << std::endl;
    }
    return 1; // receive() only returns false on a socket error
}

// =========================================================================
//                         TRANSMITTER / PACK MODE
// =========================================================================
int run_pack(Options& o, std::optional<std::vector<uint8_t>>& key) {
    if (o.encrypt && !key) {
        key = std::vector<uint8_t>(32);
        secure_random(key->data(), 32);
        std::cout << "[Security] No PSK supplied; generated a one-off key." << std::endl;
        print_hex("Generated PSK", key->data(), 32);
    }
    const uint8_t* k = o.encrypt ? key->data() : nullptr;

    std::vector<uint8_t> archive;
    try {
        if (fs::path(o.input).extension() == ".pgm") {
            std::cout << "[Vision] Processing PGM with Multi-ROI Support..." << std::endl;
            GrayImage img;
            if (!loadPGM(o.input, img)) { std::cerr << "Failed to load PGM (must be binary P5, 8-bit, <= 4096x4096): " << o.input << std::endl; return 1; }
            if (o.mission.rois.empty()) {
                o.mission.rois.push_back({(uint16_t)(img.width / 2), (uint16_t)(img.height / 2), 150});
                std::cout << " -> No ROI specified. Using center fallback." << std::endl;
            }
            archive = quasar::pack_image(img, o.image, o.mission, k);
            std::cout << " -> " << img.pixels.size() << " px -> " << archive.size() << " byte archive (ROI step "
                      << (int)o.image.roi_step << ", background step " << o.image.bg_step << ")" << std::endl;
        } else {
            std::cout << "[Binary] Processing generic archive..." << std::endl;
            std::vector<uint8_t> data;
            std::string error;
            if (!read_file(o.input, qsr::MAX_ORIGINAL_SIZE, data, error)) { std::cerr << error << std::endl; return 1; }
            archive = quasar::pack_bytes(data, o.mission, k);
        }
    } catch (const std::exception& e) {
        std::cerr << "Pack failed: " << e.what() << std::endl;
        return 1;
    }
    if (k) std::cout << "[Security] Encrypted and authenticated (ChaCha20-Poly1305)." << std::endl;

    if (o.tx) {
        std::cout << "[Tx] Blasting " << archive.size() << " bytes to " << o.tx_host << ":" << o.tx_port << std::endl;
        QuasarTx tx(o.transport);
        return tx.send_frame(archive, o.tx_host, o.tx_port) ? 0 : 1;
    }
    std::string outputPath = o.input + ".qsr";
    std::ofstream out(outputPath, std::ios::binary);
    out.write((const char*)archive.data(), (std::streamsize)archive.size());
    if (!out) { std::cerr << "Write failed: " << outputPath << std::endl; return 1; }
    std::cout << "[Disk] Saved archive to: " << outputPath << std::endl;
    return 0;
}

// =========================================================================
//                          UNPACK MODE (Disk Utility)
// =========================================================================
int run_unpack(const Options& o, std::optional<std::vector<uint8_t>>& key) {
    std::cout << "[Unpack] Reading local archive " << o.input << "..." << std::endl;
    std::vector<uint8_t> archive;
    std::string error;
    if (!read_file(o.input, qsr::HEADER_SIZE + qsr::MAX_PAYLOAD_SIZE + AEAD_TAG_SIZE, archive, error)) {
        std::cerr << error << std::endl;
        return 1;
    }

    // Prompt for the PSK only if the archive is encrypted and none was supplied
    auto peek = QuasarHeader::parse(archive.data(), archive.size(), error);
    if (!peek) { std::cerr << "Invalid archive: " << error << std::endl; return 1; }
    if ((peek->flags & qsr::FLAG_ENCRYPTED) && !key) {
        std::cout << "Encrypted. Enter PSK: ";
        std::string s; std::cin >> s;
        std::vector<uint8_t> k(32);
        if (!quasar::parse_hex_key(s, k.data())) { std::cerr << "Invalid PSK: expected 64 hex characters." << std::endl; return 1; }
        key = k;
    }

    auto decoded = quasar::unpack(archive, key ? key->data() : nullptr, error);
    if (!decoded) { std::cerr << "Unpack failed: " << error << std::endl; return 1; }

    std::string written;
    if (!write_output(*decoded, o.input + ".recovered", written)) { std::cerr << "Write failed: " << written << std::endl; return 1; }
    std::cout << "[Unpack] Reconstructed: " << written << std::endl;
    return 0;
}

} // namespace

int main(int argc, char* argv[]) {
    if (argc < 2) { print_usage(argv[0]); return 1; }

    Options opts;
    try {
        opts = parse_args(argc, argv);
    } catch (const std::exception& e) {
        std::cerr << "Argument error: " << e.what() << "\n\n";
        print_usage(argv[0]);
        return 1;
    }

    std::optional<std::vector<uint8_t>> key;
    try {
        key = load_key(opts.key_src);
    } catch (const std::exception& e) {
        std::cerr << "[Security] " << e.what() << std::endl;
        return 1;
    }

    if (opts.rx) return run_receiver(opts, key);
    if (opts.unpack) return run_unpack(opts, key);
    return run_pack(opts, key);
}
