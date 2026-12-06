# Quasar: Content-Aware Secure Telemetry Middleware
### High-Performance C++20 Protocol for Constrained Robotics Environments

![Standard](https://img.shields.io/badge/Standard-C%2B%2B20-blue.svg?style=flat-square)
![Platform](https://img.shields.io/badge/Platform-ARMv8%20%7C%20x86__64-orange)
[![CI](https://github.com/deevinandu/quasar-core/actions/workflows/ci.yml/badge.svg)](https://github.com/deevinandu/quasar-core/actions/workflows/ci.yml)

Quasar is a specialized telemetry pipeline designed for autonomous systems operating under extreme bandwidth, latency, or security constraints. By combining Digital Signal Processing (DSP) with Information Theory, Quasar enables robots to prioritize critical "Region of Interest" (ROI) data, achieving significant data reduction without sacrificing scientific precision.

## ⚡ Performance Benchmarks
Three 1024×768 8-bit grayscale photos (768 KB raw each), with two ROIs (r=120 and r=100) covering about 11% of the frame. Measured on x86-64 at `-O2`.

| Pipeline | Archive size | ROI pixels | Background |
| :--- | :--- | :--- | :--- |
| v2.1 (Haar + 32-bit quantization + byte Huffman) | 473–485 KB | float round trip | discarded (black) |
| **Current, `--bg-step 0`** | **29–41 KB** | **bit-exact (lossless)** | discarded |
| **Current, default (`--bg-step 24`)** | **31–63 KB** | **bit-exact (lossless)** | kept, 32–40 dB PSNR |
| Current, whole frame as ROI | 202–339 KB | bit-exact | — (5–20% smaller than optimized PNG) |

| Metric | Value |
| :--- | :--- |
| **Encode / decode latency** | ~9 ms / ~10 ms per 1024×768 frame (single thread) |
| **Frames delivered at 5% packet loss** | 19/20 with default FEC (12.5% overhead) vs 3/20 without |
| **Generic binary data** | 200 KB word list → 69 KB (v2.1: 117 KB) |
| **Security** | ChaCha20-Poly1305 (256-bit), RFC 8439 authenticated encryption |

## 🏗 Systems Architecture
Quasar is a small static library (`libquasar_core`) with a command-line front end. Each stage below is its own module and is tested separately.

### 1. Vision Engine (Wavelet Domain)
*   **Reversible LeGall 5/3 Wavelet:** The integer lifting transform used by lossless JPEG 2000, applied over up to 6 levels. It handles any width or height (odd included) and reconstructs exactly.
*   **Foveated ROI Mask:** For each ROI, Quasar works out exactly which wavelet coefficients the inverse transform reads to rebuild those pixels. Keeping those coefficients exact makes every ROI pixel come back bit-exact, and the unit tests prove it by randomizing every other coefficient.

### 2. Quantization Layer
*   **ROI:** step `--roi-step` (default 1 = lossless).
*   **Background:** dead-zone quantization with a step per subband, derived from `--bg-step`. Coarse levels, whose errors spread over more pixels, get finer steps. With `--bg-step 0` the background is dropped. All step arithmetic is integer-only, so sender and receiver always agree.

### 3. Entropy Encoding (The Librarian)
*   **Context-Modelled Range Coding:** An adaptive binary range coder codes each coefficient as zero/sign/exponent/mantissa. Contexts come from the subband, whether the coefficient is in an ROI, and the magnitudes of already-coded neighbours, so the long zero runs in the background cost almost nothing. The low-pass band is predicted with the LOCO-I median predictor.
*   **Binary Pipeline:** An order-1 adaptive bitwise range coder. Data that doesn't compress is stored with 1 byte of overhead. There is no per-frame frequency table.

### 4. Cryptographic Shield
*   **ChaCha20-Poly1305 AEAD:** RFC 8439 authenticated encryption, verified against the RFC test vectors. Chosen for its ARX (Add-Rotate-XOR) design, providing high throughput on embedded CPUs without dedicated AES hardware.
*   **Authenticated Header:** The mission header (pose, ROIs, target ID, timestamp) is the AEAD associated data, so it stays readable but any modification is detected. Tampered frames, or frames sent with the wrong key, are dropped.
*   **Replay Protection:** The receiver accepts an authenticated frame only if its timestamp is newer than the last one it accepted.
*   **OS Randomness:** Keys and nonces come from the OS CSPRNG (`getrandom` / `getentropy` / `BCryptGenRandom`).

### 5. Transport Layer (UDP Fragmentation)
*   **MTU-Aware Slicing:** Frames are split into 1400-byte UDP packets (1412 bytes on the wire), which fit IPv4 and IPv6 paths with a 1500-byte MTU and avoid TCP head-of-line blocking.
*   **Reed-Solomon FEC:** Data packets are split into balanced groups of up to 16, and each group gets `--fec` parity packets (default 2, using a Cauchy Reed-Solomon code over GF(2^8)). Any 16 of a group's 18 packets rebuild it, so losing a packet no longer loses the frame.
*   **Burst Interleaving:** Packets are sent position by position across groups, so a burst of consecutive losses is spread evenly over the groups. A 6-packet burst on a 3-group frame is always repaired.
*   **Paced Transmission:** `--rate <kbps>` sets the sending rate from an absolute schedule (default 100 Mbit/s; 0 = unpaced), so radio links aren't flooded. This replaces the fixed 100 µs sleep.
*   **IPv4, IPv6 and Hostnames:** The sender resolves any address or name. The receiver binds a dual-stack socket and falls back to IPv4 only.

## 🛠 Engineering Decisions
*   **Deterministic Integer Pipeline:** Transform, quantization and entropy coding are all integer arithmetic, so a frame encoded on an ARM drone decodes identically on an x86 ground station. Building needs no SIMD flags.
*   **Reliability vs. Latency:** The reassembler keeps frames separate per sender, so several drones can stream to one ground station. When a newer frame from a sender completes, that sender's older partial frames are dropped, so the newest state estimate always wins. Late packets of an already-delivered frame are ignored.
*   **Security Architecture:** Uses a **Pre-Shared Key (PSK)** with a random 96-bit nonce per frame. Keys must be exactly 64 hex characters. When a PSK is loaded, the receiver rejects unencrypted frames unless `--allow-plaintext` is given.
*   **Untrusted-Input Hardening:** Every header field, UDP packet and coded stream is validated against fixed limits (64 MiB source, 4096×4096 image, 8 in-flight frames, 128 MiB reassembly buffer, 2 s frame timeout) before anything is allocated. The archive parser, codecs and UDP reassembler are continuously fuzzed (see [Fuzzing](#fuzzing)).

## 📡 Wire Protocol Specification (.qsr, v2)

Archive = `header (107 B) | payload | tag (16 B, only if encrypted)`. All integers and floats are **little-endian** and serialized field by field (host layout and endianness don't matter). QSR1 archives are rejected.

| Offset | Size (Bytes) | Field | Description |
| :--- | :--- | :--- | :--- |
| 0x00 | 4 | Magic | `QSR2` (0x51 0x53 0x52 0x32) |
| 0x04 | 1 | Type | 0x02 = PGM Image, 0x00 = Binary |
| 0x05 | 1 | Flags | 0x80=Encrypted, 0x02=Wavelet image, 0x01=Binary |
| 0x06 | 8 | Size | Original uncompressed size |
| 0x0E | 12 | Nonce | ChaCha20 nonce (random per frame) |
| 0x1A | 2 | BG step | Background quantization step (0 = dropped) |
| 0x1C | 1 | ROI step | ROI quantization step (1 = lossless) |
| 0x1D | 1 | Levels | Wavelet decomposition depth (0–6) |
| 0x1E | 2 | Width | Image width |
| 0x20 | 2 | Height | Image height |
| 0x22 | 8 | Timestamp | Sender time, ms since Unix epoch (replay ordering) |
| 0x2A | 12 | Pose | est_x, est_y, est_z (float32 ×3) |
| 0x36 | 4 | Target ID | uint32 |
| 0x3A | 1 | ROI count | 0–8 |
| 0x3B | 48 | ROIs | 8 × (x u16, y u16, r u16) |

**UDP packet:** `frame_id u32 | frame_bytes u32 | index u16 | group u8 | parity u8 | payload`, all little-endian.
- The frame has D = ⌈frame_bytes / 1400⌉ data packets (`index` 0…D−1), each 1400 bytes except the last.
- They are split into ⌈D / group⌉ groups whose sizes differ by at most one.
- Group *g* gets `parity` packets at `index` D + g·parity + j, always 1400 bytes.
- Each sender process starts at a random `frame_id`.

## 🚀 Deployment

### Build from Source
Requires CMake 3.16+ and a C++20 compiler (GCC 11+, Clang 14+ or MSVC 2022). There are no other dependencies.
```bash
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release && cmake --build build --parallel
```
This produces `build/quasar` (the CLI) and `build/libquasar_core.a`.

| CMake option | Default | Effect |
| :--- | :--- | :--- |
| `QUASAR_BUILD_TESTS` | ON | Unit tests and fuzz smoke tests (CTest) |
| `QUASAR_SANITIZE` | OFF | Build everything with AddressSanitizer + UBSan |
| `QUASAR_FUZZ` | OFF | Also build libFuzzer targets (Clang only) |
| `QUASAR_WERROR` | OFF | Treat warnings as errors |

### Run Tests
```bash
cmake -S . -B build-asan -DQUASAR_SANITIZE=ON -DCMAKE_BUILD_TYPE=Debug && cmake --build build-asan --parallel && ctest --test-dir build-asan --output-on-failure
```
The suites cover the RFC 8439 ChaCha20 and AEAD test vectors, wavelet perfect reconstruction and ROI exactness, the codecs, the archive API and replay gate, header and packet validation, and FEC under simulated loss. CI runs them on Linux (GCC, Release with `-Werror`, and ASan/UBSan), macOS and Windows.

### Fuzzing
There are three fuzz targets in `fuzz/`: `archive` (a hostile `.qsr` frame), `codec` (image and byte decoders with arbitrary parameters) and `udp` (hostile packet sequences through reassembly and FEC).
- Each target also builds as `fuzz_<target>_smoke` with a portable mutation driver, and CTest runs that driver on every build.
- To run longer: `QUASAR_FUZZ_ITERS=1000000 ./build/fuzz_codec_smoke`.
- To replay a crash file: `./build/fuzz_codec_smoke crash-file`.

With Clang, use libFuzzer:
```bash
CXX=clang++ cmake -S . -B build-fuzz -DQUASAR_FUZZ=ON && cmake --build build-fuzz --parallel
./build-fuzz/fuzz_codec_smoke --write-seeds corpus/codec && ./build-fuzz/fuzz_codec corpus/codec -max_total_time=600
```

### Library Use
```cpp
#include "archive.h"   // link quasar_core

quasar::Mission m;
m.rois = {{320, 240, 150}};
std::vector<uint8_t> frame = quasar::pack_image(img, ImageParams{}, m, key);  // key = 32-byte PSK or nullptr

std::string error;
if (auto d = quasar::unpack(frame, key, error)) { /* d->image, d->header */ }
```

### Project Layout
| Path | Contents |
| :--- | :--- |
| `src/` | Library sources and `main.cpp` (CLI) |
| `tests/` | Unit test suites (CTest) |
| `fuzz/` | Fuzz targets and the portable mutation driver |
| `dashboard.py` | Live viewer: watches the working directory for `rx_*.pgm` files from `--rx` and plots the decoded data volume (this is output size, not link bandwidth). Needs `matplotlib` and `watchdog`. |

### Key Setup
```bash
python3 -c "import os; print(os.urandom(32).hex())" > mission.psk && chmod 600 mission.psk
```
The PSK is read from `--key-file`, then `$QUASAR_KEY`, then `--key`. `--key` still works but prints a warning, because the key would show up in `ps` and in shell history.

### Transmit (Agent Node)
```bash
./quasar telemetry.pgm --roi 320 240 150 --bg-step 24 --encrypt --tx [GCS_HOST] 9000 --key-file mission.psk --fec 2 --rate 20000
```

### Receive (Ground Control)
```bash
./quasar --rx 9000 --key-file mission.psk
```

## 🧪 Visual Verification
![Visual Verification](assets/recovered.pgm.png)

*Figure 1: Saliency-masked reconstruction from the v1 pipeline, where the background was discarded. Since v2.2 the ROI is bit-exact and the background is kept at reduced quality (`--bg-step`).*

---
**Status:** v2.4: authenticated QSR2 archives, 5/3 wavelet and range-coder pipeline, Reed-Solomon FEC transport, and a CMake build with CI and fuzzing. Archives are not compatible with QSR1, and packets are not compatible with v2.2 receivers.
