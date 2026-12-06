/**
 * Quasar Protocol - Comprehensive Mission Edition (v2.3)
 *
 * Author: Deevinandu
 * Purpose: Multipurpose telemetry/archive tool for ISRO IRoC-U and Thesis.
 */

#include <algorithm>
#include <cctype>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <iomanip>
#include <iostream>
#include <optional>
#include <stdexcept>
#include <string>
#include <vector>

// Core Quasar Libraries
#include "aead.h"
#include "codec.h"
#include "quasar_format.h"
#include "udp_link.h"
#include "wavelet.h"

namespace fs = std::filesystem;

// --- Helper Functions ---

static void print_hex(const std::string& label, const uint8_t* data, size_t len) {
    std::cout << label << ": ";
    for (size_t i = 0; i < len; ++i) {
        std::cout << std::hex << std::setw(2) << std::setfill('0') << static_cast<int>(data[i]);
    }
    std::cout << std::dec << std::endl;
}

static int hex_value(char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

// Strict: exactly 64 hex characters (surrounding whitespace ignored).
static bool parse_hex_key(std::string hex, uint8_t key[32]) {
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

struct KeySource {
    std::string key_file;
    std::string key_arg;
};

// Resolution order: --key-file, $QUASAR_KEY, --key. Returns nullopt if none was given;
// throws on a malformed key so a typo can never silently become a weak key.
static std::optional<std::vector<uint8_t>> load_key(const KeySource& src) {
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
    if (!parse_hex_key(text, key.data()))
        throw std::runtime_error("invalid PSK from " + origin + ": expected exactly 64 hex characters");
    return key;
}

static uint64_t now_ms() {
    using namespace std::chrono;
    return (uint64_t)duration_cast<milliseconds>(system_clock::now().time_since_epoch()).count();
}

static int parse_port(const char* s) {
    int p = std::stoi(s);
    if (p <= 0 || p > 65535) throw std::out_of_range("port out of range");
    return p;
}

static uint16_t parse_u16(const char* s) {
    unsigned long v = std::stoul(s);
    if (v > 0xFFFF) throw std::out_of_range("value exceeds 65535");
    return (uint16_t)v;
}

// --- Shared decode path for --rx and --unpack ---

struct Decoded {
    QuasarHeader header;
    std::vector<uint8_t> data; // binary pipeline output
    GrayImage image;           // image pipeline output
};

static ImageParams image_params(const QuasarHeader& h) {
    ImageParams p;
    p.bg_step = h.bg_step;
    p.roi_step = h.roi_step;
    p.levels = h.levels;
    return p;
}

// Validates, authenticates/decrypts and decompresses one archive.
// `key` may be null; encrypted archives then fail. Returns nullopt with `error` set on any problem.
static std::optional<Decoded> decode_archive(const std::vector<uint8_t>& archive, const uint8_t* key, std::string& error) {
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
    if (h.flags & qsr::FLAG_WAVELET) {
        out.image = GrayImage(h.width, h.height);
        ok = decode_image(payload, h.targets, h.roi_count, image_params(h), out.image);
    } else {
        ok = decode_bytes(payload, out.data, h.original_size);
    }
    if (!ok) {
        error = "corrupt compressed stream";
        return std::nullopt;
    }
    return out;
}

static bool write_output(const Decoded& d, const std::string& base, std::string& written) {
    if (d.header.flags & qsr::FLAG_WAVELET) {
        written = base + ".pgm";
        return savePGM(written, d.image);
    }
    written = base + ".bin";
    std::ofstream out(written, std::ios::binary);
    out.write((const char*)d.data.data(), (std::streamsize)d.data.size());
    return (bool)out;
}

static void print_usage(const char* prog) {
    std::cerr << "Quasar Protocol v2.3 | Systems Engineer: Deevinandu\n"
              << "Usage: " << prog << " <input/port> [options...]\n\n"
              << "Modes:\n"
              << "  --tx <host> <port>    Stream mission data to GCS via UDP (IPv4, IPv6 or hostname)\n"
              << "  --rx <port>           Listen as GCS (Base Station)\n"
              << "  --unpack              Restore a local .qsr file to disk\n\n"
              << "Multi-ROI Logic (ISRO IRoC-U):\n"
              << "  --roi <x> <y> <r>     Define high-detail target (Max 8)\n"
              << "  --est_x, --est_y, --est_z   Drone pose telemetry\n"
              << "  --id <uint>           Target feature identification ID\n\n"
              << "Security & Precision:\n"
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

// --- MAIN ---

int main(int argc, char* argv[]) {
    if (argc < 2) { print_usage(argv[0]); return 1; }

    std::string arg1 = argv[1];

    bool mode_unpack = false, mode_tx = false, mode_rx = false, do_encrypt = false, allow_plaintext = false;
    std::string tx_ip = "127.0.0.1";
    KeySource key_src;
    int tx_port = 0, rx_port = 0;
    ImageParams img_params;
    TxOptions tx_opts;

    std::vector<ROI> mission_targets;
    float est_x = 0.0f, est_y = 0.0f, est_z = 0.0f;
    uint32_t target_id = 0;

    // --- ARGUMENT PARSER LOOP ---
    std::string current_opt;
    try {
        for (int i = 1; i < argc; ++i) {
            std::string arg = argv[i];
            current_opt = arg;
            if (arg == "--unpack") mode_unpack = true;
            else if (arg == "--tx" && i + 2 < argc) { mode_tx = true; tx_ip = argv[++i]; tx_port = parse_port(argv[++i]); }
            else if (arg == "--rx" && i + 1 < argc) { mode_rx = true; rx_port = parse_port(argv[++i]); }
            else if (arg == "--encrypt") do_encrypt = true;
            else if (arg == "--allow-plaintext") allow_plaintext = true;
            else if (arg == "--scale") throw std::invalid_argument("--scale was replaced by --roi-step / --bg-step");
            else if (arg == "--fec" && i + 1 < argc) {
                unsigned long v = std::stoul(argv[++i]);
                if (v > udp::MAX_PARITY) throw std::out_of_range("--fec must be 0-32");
                tx_opts.parity = (uint8_t)v;
            }
            else if (arg == "--rate" && i + 1 < argc) {
                unsigned long v = std::stoul(argv[++i]);
                if (v > UINT32_MAX) throw std::out_of_range("--rate too large");
                tx_opts.rate_kbps = (uint32_t)v;
            }
            else if (arg == "--bg-step" && i + 1 < argc) img_params.bg_step = parse_u16(argv[++i]);
            else if (arg == "--roi-step" && i + 1 < argc) {
                uint16_t v = parse_u16(argv[++i]);
                if (v < 1 || v > 255) throw std::out_of_range("--roi-step must be 1-255");
                img_params.roi_step = (uint8_t)v;
            }
            else if (arg == "--key" && i + 1 < argc) key_src.key_arg = argv[++i];
            else if (arg == "--key-file" && i + 1 < argc) key_src.key_file = argv[++i];
            else if (arg == "--roi" && i + 3 < argc) {
                ROI r;
                r.x = parse_u16(argv[++i]);
                r.y = parse_u16(argv[++i]);
                r.r = parse_u16(argv[++i]);
                mission_targets.push_back(r);
            }
            else if (arg == "--est_x" && i + 1 < argc) est_x = std::stof(argv[++i]);
            else if (arg == "--est_y" && i + 1 < argc) est_y = std::stof(argv[++i]);
            else if (arg == "--est_z" && i + 1 < argc) est_z = std::stof(argv[++i]);
            else if (arg == "--id" && i + 1 < argc) {
                unsigned long v = std::stoul(argv[++i]);
                if (v > UINT32_MAX) throw std::out_of_range("id exceeds 32 bits");
                target_id = (uint32_t)v;
            }
            else if (arg.rfind("--", 0) == 0) throw std::invalid_argument("unknown or incomplete option " + arg);
        }
        if (mission_targets.size() > qsr::MAX_ROIS) throw std::invalid_argument("at most 8 --roi targets are supported");
    } catch (const std::exception& e) {
        std::cerr << "Argument error at '" << current_opt << "': " << e.what() << "\n\n";
        print_usage(argv[0]);
        return 1;
    }

    std::optional<std::vector<uint8_t>> key;
    try {
        key = load_key(key_src);
    } catch (const std::exception& e) {
        std::cerr << "[Security] " << e.what() << std::endl;
        return 1;
    }

    // =========================================================================
    //                            RECEIVER MODE (GCS)
    // =========================================================================
    if (mode_rx) {
        QuasarRx rx;
        if (!rx.open(rx_port)) return 1;
        std::cout << "[GCS] Listening on UDP Port " << rx_port << "..." << std::endl;
        if (key && !allow_plaintext) std::cout << "[GCS] PSK loaded: unencrypted frames will be rejected." << std::endl;

        uint64_t last_timestamp = 0; // replay protection for authenticated frames
        std::vector<uint8_t> frame;

        RxStats last_stats;
        while (rx.receive(frame)) {
            const RxStats& now = rx.stats();
            std::cout << "[Rx] Frame reassembled (" << frame.size() << " bytes";
            if (now.recovered > last_stats.recovered) std::cout << ", FEC repaired " << now.recovered - last_stats.recovered << " packets";
            if (now.superseded > last_stats.superseded) std::cout << ", " << now.superseded - last_stats.superseded << " older frame(s) superseded";
            if (now.expired > last_stats.expired) std::cout << ", " << now.expired - last_stats.expired << " incomplete frame(s) expired";
            std::cout << ")" << std::endl;
            last_stats = now;
            std::string error;
            auto decoded = decode_archive(frame, key ? key->data() : nullptr, error);
            if (!decoded) { std::cerr << "[Rx] Dropped frame: " << error << std::endl; continue; }
            const QuasarHeader& header = decoded->header;

            bool encrypted = header.flags & qsr::FLAG_ENCRYPTED;
            if (!encrypted && key && !allow_plaintext) {
                std::cerr << "[Rx] Dropped frame: unencrypted (use --allow-plaintext to accept)" << std::endl;
                continue;
            }
            if (encrypted) {
                if (header.timestamp_ms <= last_timestamp) {
                    std::cerr << "[Rx] Dropped frame: replayed or out-of-order timestamp" << std::endl;
                    continue;
                }
                last_timestamp = header.timestamp_ms;
            }

            // --- DISPLAY MISSION TELEMETRY ---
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
    if (!mode_unpack) {
        std::vector<uint8_t> finalData;
        QuasarHeader header;

        if (fs::path(arg1).extension() == ".pgm") {
            std::cout << "[Vision] Processing PGM with Multi-ROI Support..." << std::endl;
            GrayImage img;
            if (!loadPGM(arg1, img)) { std::cerr << "Failed to load PGM (must be binary P5, 8-bit, <= 4096x4096): " << arg1 << std::endl; return 1; }
            header.file_type = 2;
            header.original_size = (uint64_t)img.width * img.height;
            header.width = (uint16_t)img.width; header.height = (uint16_t)img.height;

            if (mission_targets.empty()) {
                mission_targets.push_back({(uint16_t)(img.width / 2), (uint16_t)(img.height / 2), 150});
                std::cout << " -> No ROI specified. Using center fallback." << std::endl;
            }

            img_params.levels = (uint8_t)default_levels(img.width, img.height);
            finalData = encode_image(img, mission_targets.data(), (int)mission_targets.size(), img_params);
            header.flags |= qsr::FLAG_WAVELET;
            header.bg_step = img_params.bg_step;
            header.roi_step = img_params.roi_step;
            header.levels = img_params.levels;
            std::cout << " -> " << img.pixels.size() << " px -> " << finalData.size() << " bytes (ROI step "
                      << (int)img_params.roi_step << ", background step " << img_params.bg_step << ", "
                      << (int)img_params.levels << " levels)" << std::endl;
        } else {
            std::cout << "[Binary] Processing generic archive..." << std::endl;
            std::error_code ec;
            uint64_t size = fs::file_size(arg1, ec);
            if (ec) { std::cerr << "File not found: " << arg1 << std::endl; return 1; }
            if (size > qsr::MAX_ORIGINAL_SIZE) { std::cerr << "File exceeds 64 MiB limit." << std::endl; return 1; }
            std::ifstream inputFile(arg1, std::ios::binary);
            std::vector<uint8_t> fileData(size);
            if (!inputFile.read((char*)fileData.data(), (std::streamsize)size)) { std::cerr << "Read failed: " << arg1 << std::endl; return 1; }
            finalData = encode_bytes(fileData);
            header.original_size = size;
            header.flags |= qsr::FLAG_BINARY;
        }

        header.timestamp_ms = now_ms();
        header.est_x = est_x; header.est_y = est_y; header.est_z = est_z;
        header.target_id = target_id;
        header.roi_count = (uint8_t)mission_targets.size();
        for (size_t k = 0; k < mission_targets.size(); ++k) header.targets[k] = mission_targets[k];

        // Security layer: ChaCha20-Poly1305 with the serialized header as associated data
        uint8_t tag[AEAD_TAG_SIZE];
        if (do_encrypt) {
            if (!key) {
                key = std::vector<uint8_t>(32);
                secure_random(key->data(), 32);
                std::cout << "[Security] No PSK supplied; generated a one-off key." << std::endl;
                print_hex("Generated PSK", key->data(), 32);
            }
            secure_random(header.nonce, sizeof(header.nonce));
            header.flags |= qsr::FLAG_ENCRYPTED;
        }

        std::vector<uint8_t> fullArchive(qsr::HEADER_SIZE);
        header.serialize(fullArchive.data());
        if (do_encrypt) {
            std::cout << "[Security] Encrypting and authenticating stream..." << std::endl;
            aead_encrypt(finalData, key->data(), header.nonce, fullArchive.data(), qsr::HEADER_SIZE, tag);
        }
        fullArchive.insert(fullArchive.end(), finalData.begin(), finalData.end());
        if (do_encrypt) fullArchive.insert(fullArchive.end(), tag, tag + AEAD_TAG_SIZE);

        if (mode_tx) {
            std::cout << "[Tx] Blasting " << fullArchive.size() << " bytes to " << tx_ip << ":" << tx_port << std::endl;
            QuasarTx tx(tx_opts);
            if (!tx.send_frame(fullArchive, tx_ip, tx_port)) return 1;
        } else {
            std::string outputPath = arg1 + ".qsr";
            std::ofstream out(outputPath, std::ios::binary);
            out.write((const char*)fullArchive.data(), (std::streamsize)fullArchive.size());
            if (!out) { std::cerr << "Write failed: " << outputPath << std::endl; return 1; }
            std::cout << "[Disk] Saved archive to: " << outputPath << std::endl;
        }
        return 0;
    }

    // =========================================================================
    //                          UNPACK MODE (Disk Utility)
    // =========================================================================
    std::cout << "[Unpack] Reading local archive " << arg1 << "..." << std::endl;
    std::error_code ec;
    uint64_t size = fs::file_size(arg1, ec);
    if (ec) { std::cerr << "File Error." << std::endl; return 1; }
    if (size > qsr::HEADER_SIZE + qsr::MAX_PAYLOAD_SIZE + AEAD_TAG_SIZE) { std::cerr << "Archive exceeds size limit." << std::endl; return 1; }
    std::vector<uint8_t> archive(size);
    std::ifstream in(arg1, std::ios::binary);
    if (!in.read((char*)archive.data(), (std::streamsize)size)) { std::cerr << "Read failed." << std::endl; return 1; }

    // Prompt for the PSK only if the archive is encrypted and none was supplied
    std::string error;
    auto peek = QuasarHeader::parse(archive.data(), archive.size(), error);
    if (!peek) { std::cerr << "Invalid archive: " << error << std::endl; return 1; }
    if ((peek->flags & qsr::FLAG_ENCRYPTED) && !key) {
        std::cout << "Encrypted. Enter PSK: ";
        std::string s; std::cin >> s;
        std::vector<uint8_t> k(32);
        if (!parse_hex_key(s, k.data())) { std::cerr << "Invalid PSK: expected 64 hex characters." << std::endl; return 1; }
        key = k;
    }

    auto decoded = decode_archive(archive, key ? key->data() : nullptr, error);
    if (!decoded) { std::cerr << "Unpack failed: " << error << std::endl; return 1; }

    std::string written;
    if (!write_output(*decoded, arg1 + ".recovered", written)) { std::cerr << "Write failed: " << written << std::endl; return 1; }
    std::cout << "[Unpack] Reconstructed: " << written << std::endl;
    return 0;
}
