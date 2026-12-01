#ifndef UDP_LINK_H
#define UDP_LINK_H

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <map>
#include <string>
#include <vector>

// Wire packet (all fields little-endian, serialized explicitly):
//   frame_id u32 | chunk_id u16 | total_chunks u16 | data_size u16 | payload[data_size]
// Every chunk except the last carries exactly CHUNK_PAYLOAD bytes.
namespace udp {
constexpr size_t PACKET_HEADER = 10;
constexpr size_t CHUNK_PAYLOAD = 1400;
constexpr size_t MAX_PACKET    = PACKET_HEADER + CHUNK_PAYLOAD;
constexpr size_t MAX_FRAME_BYTES = 0xFFFF * CHUNK_PAYLOAD; // limited by the u16 chunk count
}

class QuasarTx {
public:
    QuasarTx();
    ~QuasarTx();
    QuasarTx(const QuasarTx&) = delete;
    QuasarTx& operator=(const QuasarTx&) = delete;

    // Returns false if the address is invalid, the frame is empty/too large, or a send fails.
    bool send_frame(const std::vector<uint8_t>& full_data, const std::string& ip, int port);

private:
    uint32_t frame_counter;
#ifdef _WIN32
    uintptr_t sock;
#else
    int sock;
#endif
};

struct RxLimits {
    size_t max_frame_bytes = 70 * 1024 * 1024;  // largest frame accepted
    size_t max_buffered_bytes = 128 * 1024 * 1024; // total across all partial frames
    size_t max_inflight_frames = 4;
    std::chrono::milliseconds frame_timeout{2000};
};

class QuasarRx {
public:
    explicit QuasarRx(RxLimits limits = {});
    ~QuasarRx();
    QuasarRx(const QuasarRx&) = delete;
    QuasarRx& operator=(const QuasarRx&) = delete;

    bool open(int port);

    // Blocks until a complete frame is reassembled. Malformed packets are dropped.
    // Returns false only on a socket error.
    bool receive(std::vector<uint8_t>& out_data);

    // Feeds one raw datagram into the reassembler (used by receive() and tests).
    // Returns true and fills `out_data` when this packet completes a frame.
    bool ingest(const uint8_t* pkt, size_t n, std::vector<uint8_t>& out_data);

    size_t dropped_packets() const { return dropped; }
    size_t buffered_bytes() const { return buffered; }
    size_t inflight_frames() const { return frames.size(); }

private:
    using Clock = std::chrono::steady_clock;
    struct FrameReassembler {
        uint16_t total_chunks = 0;
        size_t bytes = 0;
        Clock::time_point last_update;
        std::map<uint16_t, std::vector<uint8_t>> chunks;
    };
    void evict(uint32_t id);
    void evict_oldest();
    void evict_stale(Clock::time_point now);

    RxLimits limits;
    std::map<uint32_t, FrameReassembler> frames;
    size_t buffered = 0;
    size_t dropped = 0;
    bool bound = false;
#ifdef _WIN32
    uintptr_t sock;
#else
    int sock;
#endif
};

#endif // UDP_LINK_H
