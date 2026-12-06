// Fuzzes UDP reassembly and FEC recovery with a hostile packet sequence.
// Input format: repeated [source u8][length u16 LE][datagram bytes].
#include "fuzz_common.h"
#include "udp_link.h"

#include <string>

extern "C" int LLVMFuzzerTestOneInput(const uint8_t* data, size_t size) {
    RxLimits limits;
    limits.max_frame_bytes = 256 * 1024; // keep memory small; logic is identical at any size
    limits.max_buffered_bytes = 512 * 1024;
    limits.max_inflight_frames = 4;
    QuasarRx rx(limits);
    std::vector<uint8_t> out;
    size_t pos = 0;
    while (pos + 3 <= size) {
        std::string source(1, (char)(data[pos] & 0x03));
        size_t len = data[pos + 1] | (data[pos + 2] << 8);
        pos += 3;
        if (len > size - pos) len = size - pos;
        rx.ingest(source, data + pos, len, out);
        pos += len;
    }
    return 0;
}

std::vector<std::vector<uint8_t>> fuzz_seeds() {
    std::vector<std::vector<uint8_t>> seeds;
    for (uint8_t parity : {0, 2}) {
        std::vector<uint8_t> frame(5000);
        for (size_t i = 0; i < frame.size(); ++i) frame[i] = (uint8_t)(i * 7);
        TxOptions opts; opts.group = 3; opts.parity = parity;
        std::vector<std::vector<uint8_t>> pkts;
        QuasarTx::packetize(frame, 42, opts, pkts);
        std::vector<uint8_t> seed;
        for (size_t i = 0; i < pkts.size(); ++i) {
            if (parity && i == 1) continue; // one loss so FEC has to repair it
            seed.push_back(0);
            seed.push_back((uint8_t)(pkts[i].size() & 0xFF));
            seed.push_back((uint8_t)(pkts[i].size() >> 8));
            seed.insert(seed.end(), pkts[i].begin(), pkts[i].end());
        }
        seeds.push_back(seed);
    }
    return seeds;
}
