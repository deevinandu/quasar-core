#ifndef UDP_LINK_H
#define UDP_LINK_H

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <map>
#include <set>
#include <string>
#include <utility>
#include <vector>

// Wire packet (all fields little-endian, serialized explicitly):
//   frame_id u32 | frame_bytes u32 | index u16 | group u8 | parity u8 | payload
// The frame is cut into D = ceil(frame_bytes / 1400) data shards (index 0..D-1).
// Data shards are grouped `group` at a time, and each group gets `parity`
// Reed-Solomon shards (index D + g*parity + j, always 1400 bytes). Any `group`
// shards of a group recover it, so up to `parity` losses per group are repaired.
namespace udp {
constexpr size_t PACKET_HEADER = 12;
constexpr size_t CHUNK_PAYLOAD = 1400;
constexpr size_t MAX_PACKET    = PACKET_HEADER + CHUNK_PAYLOAD;
constexpr int    MAX_GROUP     = 64;
constexpr int    MAX_PARITY    = 32;
constexpr size_t MAX_PACKETS   = 0xFFFF;
}

struct TxOptions {
    uint8_t group = 16;          // data shards per FEC group (1-64)
    uint8_t parity = 2;          // parity shards per group (0-32), 0 disables FEC
    uint32_t rate_kbps = 100000; // pacing rate; 0 = unpaced
};

class QuasarTx {
public:
    explicit QuasarTx(TxOptions opts = {});
    ~QuasarTx();
    QuasarTx(const QuasarTx&) = delete;
    QuasarTx& operator=(const QuasarTx&) = delete;

    // `host` may be an IPv4/IPv6 literal or a hostname. Returns false if the address
    // does not resolve, the frame is empty or too large, or a send fails.
    bool send_frame(const std::vector<uint8_t>& full_data, const std::string& host, int port);

    // Serializes a frame into datagrams in transmission order (interleaved across
    // FEC groups so a burst loss is spread over several groups). Used by send_frame and tests.
    static bool packetize(const std::vector<uint8_t>& data, uint32_t frame_id, const TxOptions& opts,
                          std::vector<std::vector<uint8_t>>& packets);

private:
    TxOptions opts;
    uint32_t frame_counter;
    int family = -1;
#ifdef _WIN32
    uintptr_t sock;
#else
    int sock;
#endif
};

struct RxLimits {
    size_t max_frame_bytes = 70 * 1024 * 1024;     // largest frame accepted
    size_t max_buffered_bytes = 128 * 1024 * 1024; // total across all partial frames
    size_t max_inflight_frames = 8;
    std::chrono::milliseconds frame_timeout{2000};
};

struct RxStats {
    size_t dropped = 0;      // malformed, inconsistent or duplicate packets
    size_t recovered = 0;    // data shards rebuilt by FEC
    size_t superseded = 0;   // partial frames discarded because a newer one from the same sender completed
    size_t expired = 0;      // partial frames that timed out or were evicted for space
};

class QuasarRx {
public:
    explicit QuasarRx(RxLimits limits = {});
    ~QuasarRx();
    QuasarRx(const QuasarRx&) = delete;
    QuasarRx& operator=(const QuasarRx&) = delete;

    // Binds a dual-stack (IPv6 + IPv4) socket, falling back to IPv4 only.
    bool open(int port);

    // Blocks until a complete frame is reassembled. Malformed packets are dropped.
    // Returns false only on a socket error.
    bool receive(std::vector<uint8_t>& out_data);

    // Feeds one datagram from `source` (opaque sender address) into the reassembler.
    // Returns true and fills `out_data` when this packet completes a frame.
    bool ingest(const std::string& source, const uint8_t* pkt, size_t n, std::vector<uint8_t>& out_data);

    const RxStats& stats() const { return st; }
    size_t buffered_bytes() const { return buffered; }
    size_t inflight_frames() const { return frames.size(); }

private:
    using Clock = std::chrono::steady_clock;
    using Key = std::pair<std::string, uint32_t>;
    struct Frame {
        uint32_t bytes = 0;
        uint8_t group = 0, parity = 0;
        uint16_t data_shards = 0, groups = 0;
        std::vector<std::vector<uint8_t>> shards; // empty = not received
        std::vector<uint16_t> have;               // shards received per group
        size_t groups_ready = 0;
        size_t stored = 0;
        uint64_t seq = 0;                         // arrival order of the first packet
        Clock::time_point last_update;
    };
    void evict(std::map<Key, Frame>::iterator it);
    bool evict_lru(const Key& keep);
    void evict_stale(Clock::time_point now);
    bool assemble(Frame& f, std::vector<uint8_t>& out);

    RxLimits limits;
    RxStats st;
    std::map<Key, Frame> frames;
    std::set<Key> completed;          // recently delivered frames, so late packets don't reopen them
    std::deque<Key> completed_order;
    size_t buffered = 0;
    uint64_t next_seq = 0;
    bool bound = false;
#ifdef _WIN32
    uintptr_t sock;
#else
    int sock;
#endif
};

#endif // UDP_LINK_H
