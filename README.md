# Quasar: Content-Aware Secure Telemetry Middleware
### High-Performance C++20 Protocol for Constrained Robotics Environments

![Standard](https://img.shields.io/badge/Standard-C%2B%2B20-blue.svg?style=flat-square)
![Platform](https://img.shields.io/badge/Platform-ARMv8%20%7C%20x86__64-orange)
![Status](https://img.shields.io/badge/Status-Operational-brightgreen)

Quasar is a specialized telemetry pipeline designed for autonomous systems operating under extreme bandwidth, latency, or security constraints. By combining Digital Signal Processing (DSP) with Information Theory, Quasar enables robots to prioritize critical "Region of Interest" (ROI) data, achieving significant data reduction without sacrificing scientific precision.

## ⚡ Performance Benchmarks
Three 1024×768 8-bit grayscale photos (768 KB raw each), with two ROIs (r=120 and r=100) covering about 11% of the frame. Measured on x86-64 at `-O2`.

| Pipeline | Archive size | ROI pixels | Background |
| :--- | :--- | :--- | :--- |
| v2.1 (Haar + 32-bit quantization + byte Huffman) | 473–485 KB | float round trip | discarded (black) |
| **v2.2, `--bg-step 0`** | **29–41 KB** | **bit-exact (lossless)** | discarded |
| **v2.2, default (`--bg-step 24`)** | **31–63 KB** | **bit-exact (lossless)** | kept, 32–40 dB PSNR |
| v2.2, whole frame as ROI | 202–339 KB | bit-exact | — (5–20% smaller than optimized PNG) |

| Metric | Value |
| :--- | :--- |
| **Encode / decode latency** | ~18 ms each per 1024×768 frame (single thread) |
| **Generic binary data** | 200 KB word list → 69 KB (v2.1: 117 KB) |
| **Security** | ChaCha20-Poly1305 (256-bit), RFC 8439 authenticated encryption |

## 🏗 Systems Architecture
Quasar follows a modular, pipelined architecture designed for zero-copy efficiency and minimal memory footprint.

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
*   **MTU-Aware Slicing:** A custom protocol that handles fragmentation and reassembly of large telemetry frames into 1400-byte UDP packets, bypassing TCP head-of-line blocking.

## 🛠 Engineering Decisions
*   **Deterministic Integer Pipeline:** Transform, quantization and entropy coding are all integer arithmetic, so a frame encoded on an ARM drone decodes identically on an x86 ground station. Building needs no SIMD flags.
*   **Reliability vs. Latency:** Implemented a custom UDP reassembler with sequence-tracking to prioritize the most recent state estimate, a critical requirement for multi-agent swarm coordination.
*   **Security Architecture:** Uses a **Pre-Shared Key (PSK)** with a random 96-bit nonce per frame. Keys must be exactly 64 hex characters. When a PSK is loaded, the receiver rejects unencrypted frames unless `--allow-plaintext` is given.
*   **Untrusted-Input Hardening:** Every header field, UDP chunk and Huffman table is validated against fixed limits (64 MiB source, 4096×4096 image, 4 in-flight frames, 128 MiB reassembly buffer, 2 s frame timeout) before anything is allocated.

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

**UDP packet:** `frame_id u32 | chunk_id u16 | total_chunks u16 | data_size u16 | payload`, all little-endian. Every chunk except the last carries exactly 1400 bytes. Each sender process starts at a random `frame_id`.

## 🚀 Deployment

### Build from Source
```bash
g++ -std=c++20 -O2 main.cpp aead.cpp chacha.cpp codec.cpp wavelet.cpp udp_link.cpp quasar_format.cpp -o quasar
```

### Run Tests
```bash
for t in aead protocol codec chacha wavelet; do g++ -std=c++20 -fsanitize=address,undefined test_$t.cpp aead.cpp chacha.cpp codec.cpp wavelet.cpp udp_link.cpp quasar_format.cpp -o test_$t && ./test_$t || break; done
```

### Key Setup
```bash
python3 -c "import os; print(os.urandom(32).hex())" > mission.psk && chmod 600 mission.psk
```
The PSK is read from `--key-file`, then `$QUASAR_KEY`, then `--key`. `--key` still works but prints a warning, because the key would show up in `ps` and in shell history.

### Transmit (Agent Node)
```bash
./quasar telemetry.pgm --roi 320 240 150 --bg-step 24 --encrypt --tx [GCS_IP] 9000 --key-file mission.psk
```

### Receive (Ground Control)
```bash
./quasar --rx 9000 --key-file mission.psk
```

## 🧪 Visual Verification
![Visual Verification](assets/recovered.pgm.png)

*Figure 1: Saliency-masked reconstruction from the v1 pipeline, where the background was discarded. Since v2.2 the ROI is bit-exact and the background is kept at reduced quality (`--bg-step`).*

---
**Status:** v2.2: authenticated QSR2 wire format with the 5/3 wavelet and range-coder pipeline (not compatible with QSR1)
