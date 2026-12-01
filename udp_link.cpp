#include "udp_link.h"
#include "aead.h"

#include <cerrno>
#include <cstring>
#include <iostream>
#include <thread>

#ifdef _WIN32
    #include <winsock2.h>
    #include <ws2tcpip.h>
    #pragma comment(lib, "ws2_32.lib")
    typedef int socklen_t;
#else
    #include <sys/socket.h>
    #include <netinet/in.h>
    #include <arpa/inet.h>
    #include <unistd.h>
    typedef int SOCKET;
    #define INVALID_SOCKET -1
    #define SOCKET_ERROR -1
    #define closesocket close
#endif

namespace {

void tiny_sleep(int us) {
    std::this_thread::sleep_for(std::chrono::microseconds(us));
}

// Global Networking Init (for Windows)
struct NetworkEnv {
    NetworkEnv() {
#ifdef _WIN32
        WSADATA wsa;
        WSAStartup(MAKEWORD(2, 2), &wsa);
#endif
    }
    ~NetworkEnv() {
#ifdef _WIN32
        WSACleanup();
#endif
    }
};
NetworkEnv net_env;

void put16(uint8_t* p, uint16_t v) { p[0] = v & 0xFF; p[1] = v >> 8; }
void put32(uint8_t* p, uint32_t v) { for (int i = 0; i < 4; ++i) p[i] = (v >> (8 * i)) & 0xFF; }
uint16_t get16(const uint8_t* p) { return (uint16_t)(p[0] | (p[1] << 8)); }
uint32_t get32(const uint8_t* p) { return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24); }

} // namespace

// --- Transmitter ---

QuasarTx::QuasarTx() {
    // Random starting frame id so separate sender processes don't collide on the receiver
    secure_random(reinterpret_cast<uint8_t*>(&frame_counter), sizeof(frame_counter));
    sock = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
}

QuasarTx::~QuasarTx() {
    if (sock != (decltype(sock))INVALID_SOCKET) closesocket(sock);
}

bool QuasarTx::send_frame(const std::vector<uint8_t>& full_data, const std::string& ip, int port) {
    if (sock == (decltype(sock))INVALID_SOCKET) { std::cerr << "[Tx] Socket creation failed" << std::endl; return false; }
    if (port <= 0 || port > 65535) { std::cerr << "[Tx] Invalid port" << std::endl; return false; }
    if (full_data.empty() || full_data.size() > udp::MAX_FRAME_BYTES) {
        std::cerr << "[Tx] Frame size " << full_data.size() << " out of range" << std::endl;
        return false;
    }

    sockaddr_in target{};
    target.sin_family = AF_INET;
    target.sin_port = htons((uint16_t)port);
    if (inet_pton(AF_INET, ip.c_str(), &target.sin_addr) != 1) {
        std::cerr << "[Tx] Invalid IPv4 address: " << ip << std::endl;
        return false;
    }

    uint16_t total_chunks = (uint16_t)((full_data.size() + udp::CHUNK_PAYLOAD - 1) / udp::CHUNK_PAYLOAD);
    frame_counter++;

    uint8_t pkt[udp::MAX_PACKET];
    for (uint16_t i = 0; i < total_chunks; ++i) {
        size_t offset = (size_t)i * udp::CHUNK_PAYLOAD;
        size_t remaining = full_data.size() - offset;
        uint16_t data_size = (uint16_t)(remaining > udp::CHUNK_PAYLOAD ? udp::CHUNK_PAYLOAD : remaining);

        put32(pkt, frame_counter);
        put16(pkt + 4, i);
        put16(pkt + 6, total_chunks);
        put16(pkt + 8, data_size);
        std::memcpy(pkt + udp::PACKET_HEADER, full_data.data() + offset, data_size);

        int len = (int)(udp::PACKET_HEADER + data_size);
        if (sendto(sock, (const char*)pkt, len, 0, (sockaddr*)&target, sizeof(target)) != len) {
            std::cerr << "[Tx] sendto failed on chunk " << i << std::endl;
            return false;
        }
        // Rate limiting to prevent receiver buffer overflow
        tiny_sleep(100);
    }
    std::cout << "[Tx] Sent Frame " << frame_counter << " (" << total_chunks << " chunks)" << std::endl;
    return true;
}

// --- Receiver ---

QuasarRx::QuasarRx(RxLimits l) : limits(l) {
    sock = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
}

QuasarRx::~QuasarRx() {
    if (sock != (decltype(sock))INVALID_SOCKET) closesocket(sock);
}

bool QuasarRx::open(int port) {
    if (bound) return true;
    if (sock == (decltype(sock))INVALID_SOCKET || port <= 0 || port > 65535) return false;
    sockaddr_in local{};
    local.sin_family = AF_INET;
    local.sin_port = htons((uint16_t)port);
    local.sin_addr.s_addr = INADDR_ANY;
    if (bind(sock, (sockaddr*)&local, sizeof(local)) == SOCKET_ERROR) {
        std::cerr << "[Rx] Bind failed" << std::endl;
        return false;
    }
    bound = true;
    return true;
}

void QuasarRx::evict(uint32_t id) {
    auto it = frames.find(id);
    if (it == frames.end()) return;
    buffered -= it->second.bytes;
    frames.erase(it);
}

void QuasarRx::evict_oldest() {
    if (frames.empty()) return;
    auto oldest = frames.begin();
    for (auto it = frames.begin(); it != frames.end(); ++it)
        if (it->second.last_update < oldest->second.last_update) oldest = it;
    evict(oldest->first);
}

void QuasarRx::evict_stale(Clock::time_point now) {
    for (auto it = frames.begin(); it != frames.end();) {
        if (now - it->second.last_update > limits.frame_timeout) {
            buffered -= it->second.bytes;
            it = frames.erase(it);
        } else {
            ++it;
        }
    }
}

bool QuasarRx::ingest(const uint8_t* pkt, size_t n, std::vector<uint8_t>& out_data) {
    auto drop = [&] { dropped++; return false; };

    if (n < udp::PACKET_HEADER || n > udp::MAX_PACKET) return drop();
    uint32_t frame_id = get32(pkt);
    uint16_t chunk_id = get16(pkt + 4);
    uint16_t total = get16(pkt + 6);
    uint16_t data_size = get16(pkt + 8);

    // Structural checks: size must match the datagram, and only the last chunk may be short
    if (data_size != n - udp::PACKET_HEADER) return drop();
    if (total == 0 || chunk_id >= total) return drop();
    if (data_size == 0) return drop();
    if (chunk_id + 1 < total && data_size != udp::CHUNK_PAYLOAD) return drop();
    if ((size_t)(total - 1) * udp::CHUNK_PAYLOAD + 1 > limits.max_frame_bytes) return drop();

    auto now = Clock::now();
    evict_stale(now);

    auto it = frames.find(frame_id);
    if (it == frames.end()) {
        while (frames.size() >= limits.max_inflight_frames) evict_oldest();
        it = frames.emplace(frame_id, FrameReassembler{}).first;
        it->second.total_chunks = total;
    } else if (it->second.total_chunks != total) {
        return drop(); // inconsistent with earlier chunks of this frame
    }
    auto& reasm = it->second;
    if (reasm.chunks.count(chunk_id)) return drop(); // duplicate

    // Keep total buffered memory bounded: evict other partial frames (oldest first)
    while (buffered + data_size > limits.max_buffered_bytes) {
        auto victim = frames.end();
        for (auto f = frames.begin(); f != frames.end(); ++f)
            if (f->first != frame_id && (victim == frames.end() || f->second.last_update < victim->second.last_update)) victim = f;
        if (victim == frames.end()) { evict(frame_id); return drop(); }
        evict(victim->first);
    }

    reasm.chunks.emplace(chunk_id, std::vector<uint8_t>(pkt + udp::PACKET_HEADER, pkt + n));
    reasm.bytes += data_size;
    reasm.last_update = now;
    buffered += data_size;

    if (reasm.chunks.size() < reasm.total_chunks) return false;

    out_data.clear();
    out_data.reserve(reasm.bytes);
    for (auto& [id, chunk] : reasm.chunks) out_data.insert(out_data.end(), chunk.begin(), chunk.end());
    evict(frame_id);
    std::cout << "[Rx] Completed Frame " << frame_id << std::endl;
    return true;
}

bool QuasarRx::receive(std::vector<uint8_t>& out_data) {
    if (!bound) return false;
    uint8_t pkt[udp::MAX_PACKET + 1]; // +1 detects oversized datagrams
    while (true) {
        sockaddr_in sender{};
        socklen_t addrLen = sizeof(sender);
        int n = recvfrom(sock, (char*)pkt, sizeof(pkt), 0, (sockaddr*)&sender, &addrLen);
        if (n < 0) {
#ifdef _WIN32
            if (WSAGetLastError() == WSAEMSGSIZE) { dropped++; continue; }
#else
            if (errno == EINTR) continue;
#endif
            std::cerr << "[Rx] recvfrom failed" << std::endl;
            return false;
        }
        if (ingest(pkt, (size_t)n, out_data)) return true;
    }
}
