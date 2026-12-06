#include "udp_link.h"
#include "aead.h"
#include "fec.h"

#include <algorithm>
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
    #include <netdb.h>
    #include <unistd.h>
    typedef int SOCKET;
    #define INVALID_SOCKET -1
    #define SOCKET_ERROR -1
    #define closesocket close
#endif

namespace {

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

// Data shards are split into ceil(D / group) groups of balanced size (sizes differ by
// at most one), so the interleaved send order spreads any burst evenly across groups.
struct Layout {
    uint32_t data_shards, groups, total, parity, base, extra;
    uint32_t group_size(uint32_t g) const { return base + (g < extra ? 1 : 0); }
    uint32_t group_start(uint32_t g) const { return g * base + std::min(g, extra); }
    uint32_t group_of(uint32_t index) const {
        if (index >= data_shards) return (index - data_shards) / parity;
        uint32_t big = extra * (base + 1);
        return index < big ? index / (base + 1) : extra + (index - big) / base;
    }
};

Layout layout(uint32_t bytes, uint32_t group, uint32_t parity) {
    Layout l;
    l.data_shards = (uint32_t)((bytes + udp::CHUNK_PAYLOAD - 1) / udp::CHUNK_PAYLOAD);
    l.groups = (l.data_shards + group - 1) / group;
    l.total = l.data_shards + l.groups * parity;
    l.parity = parity;
    l.base = l.groups ? l.data_shards / l.groups : 0;
    l.extra = l.groups ? l.data_shards % l.groups : 0;
    return l;
}

bool valid_socket(uintptr_t s) { return s != (uintptr_t)INVALID_SOCKET; }

} // namespace

// --- Transmitter ---

QuasarTx::QuasarTx(TxOptions o) : opts(o), sock((decltype(sock))INVALID_SOCKET) {
    // Random starting frame id so separate sender processes don't collide on the receiver
    secure_random(reinterpret_cast<uint8_t*>(&frame_counter), sizeof(frame_counter));
}

QuasarTx::~QuasarTx() {
    if (valid_socket((uintptr_t)sock)) closesocket(sock);
}

bool QuasarTx::packetize(const std::vector<uint8_t>& data, uint32_t frame_id, const TxOptions& o,
                         std::vector<std::vector<uint8_t>>& packets) {
    packets.clear();
    if (data.empty() || data.size() > UINT32_MAX) return false;
    if (o.group < 1 || o.group > udp::MAX_GROUP || o.parity > udp::MAX_PARITY) return false;
    Layout l = layout((uint32_t)data.size(), o.group, o.parity);
    if (l.total > udp::MAX_PACKETS) return false;

    auto header = [&](std::vector<uint8_t>& p, uint32_t index) {
        put32(p.data(), frame_id);
        put32(p.data() + 4, (uint32_t)data.size());
        put16(p.data() + 8, (uint16_t)index);
        p[10] = o.group;
        p[11] = o.parity;
    };

    // Build data and parity packets per group
    std::vector<std::vector<uint8_t>> by_index(l.total);
    std::vector<uint8_t> pad(udp::CHUNK_PAYLOAD);
    for (uint32_t g = 0; g < l.groups; ++g) {
        uint32_t k = l.group_size(g);
        std::vector<const uint8_t*> shards;
        for (uint32_t s = 0; s < k; ++s) {
            uint32_t idx = l.group_start(g) + s;
            size_t off = (size_t)idx * udp::CHUNK_PAYLOAD;
            size_t len = std::min(udp::CHUNK_PAYLOAD, data.size() - off);
            auto& p = by_index[idx];
            p.resize(udp::PACKET_HEADER + len);
            header(p, idx);
            std::memcpy(p.data() + udp::PACKET_HEADER, data.data() + off, len);
            if (len < udp::CHUNK_PAYLOAD) { // only the final shard; parity sees it zero-padded
                std::fill(pad.begin(), pad.end(), 0);
                std::memcpy(pad.data(), data.data() + off, len);
                shards.push_back(pad.data());
            } else {
                shards.push_back(data.data() + off);
            }
        }
        std::vector<uint8_t*> parity_out;
        for (uint32_t j = 0; j < o.parity; ++j) {
            uint32_t idx = l.data_shards + g * o.parity + j;
            auto& p = by_index[idx];
            p.resize(udp::PACKET_HEADER + udp::CHUNK_PAYLOAD);
            header(p, idx);
            parity_out.push_back(p.data() + udp::PACKET_HEADER);
        }
        if (!parity_out.empty()) fec::encode(shards, udp::CHUNK_PAYLOAD, parity_out);
    }

    // Interleave: position 0 of every group, then position 1, ... so bursts hit many groups
    packets.reserve(l.total);
    for (uint32_t pos = 0; pos < (uint32_t)o.group + o.parity; ++pos) {
        for (uint32_t g = 0; g < l.groups; ++g) {
            uint32_t k = l.group_size(g);
            if (pos < k) packets.push_back(std::move(by_index[l.group_start(g) + pos]));
            else if (pos < k + o.parity) packets.push_back(std::move(by_index[l.data_shards + g * o.parity + (pos - k)]));
        }
    }
    return true;
}

bool QuasarTx::send_frame(const std::vector<uint8_t>& full_data, const std::string& host, int port) {
    if (port <= 0 || port > 65535) { std::cerr << "[Tx] Invalid port" << std::endl; return false; }

    addrinfo hints{};
    hints.ai_family = AF_UNSPEC;
    hints.ai_socktype = SOCK_DGRAM;
    hints.ai_protocol = IPPROTO_UDP;
    addrinfo* res = nullptr;
    if (getaddrinfo(host.c_str(), std::to_string(port).c_str(), &hints, &res) != 0 || !res) {
        std::cerr << "[Tx] Cannot resolve host: " << host << std::endl;
        return false;
    }
    sockaddr_storage target{};
    std::memcpy(&target, res->ai_addr, res->ai_addrlen);
    socklen_t target_len = (socklen_t)res->ai_addrlen;
    int fam = res->ai_family;
    freeaddrinfo(res);

    if (fam != family) {
        if (valid_socket((uintptr_t)sock)) closesocket(sock);
        sock = (decltype(sock))socket(fam, SOCK_DGRAM, IPPROTO_UDP);
        family = fam;
    }
    if (!valid_socket((uintptr_t)sock)) { std::cerr << "[Tx] Socket creation failed" << std::endl; return false; }

    std::vector<std::vector<uint8_t>> packets;
    frame_counter++;
    if (!packetize(full_data, frame_counter, opts, packets)) {
        std::cerr << "[Tx] Frame of " << full_data.size() << " bytes cannot be packetized with these FEC settings" << std::endl;
        return false;
    }

    // Pace against an absolute schedule so sleep granularity never accumulates as drift
    using namespace std::chrono;
    auto next = steady_clock::now();
    for (size_t i = 0; i < packets.size(); ++i) {
        const auto& p = packets[i];
        if (opts.rate_kbps) {
            std::this_thread::sleep_until(next);
            next += nanoseconds((uint64_t)p.size() * 8'000'000ull / opts.rate_kbps);
        }
        if (sendto(sock, (const char*)p.data(), (int)p.size(), 0, (sockaddr*)&target, target_len) != (int)p.size()) {
            std::cerr << "[Tx] sendto failed on packet " << i << std::endl;
            return false;
        }
    }
    Layout l = layout((uint32_t)full_data.size(), opts.group, opts.parity);
    std::cout << "[Tx] Sent Frame " << frame_counter << " (" << l.data_shards << " data + "
              << (l.total - l.data_shards) << " parity packets)" << std::endl;
    return true;
}

// --- Receiver ---

QuasarRx::QuasarRx(RxLimits l) : limits(l), sock((decltype(sock))INVALID_SOCKET) {}

QuasarRx::~QuasarRx() {
    if (valid_socket((uintptr_t)sock)) closesocket(sock);
}

bool QuasarRx::open(int port) {
    if (bound) return true;
    if (port <= 0 || port > 65535) return false;

    // Prefer a dual-stack IPv6 socket (also receives IPv4 as mapped addresses)
    sock = (decltype(sock))socket(AF_INET6, SOCK_DGRAM, IPPROTO_UDP);
    if (valid_socket((uintptr_t)sock)) {
        int off = 0;
        setsockopt(sock, IPPROTO_IPV6, IPV6_V6ONLY, (const char*)&off, sizeof(off));
        sockaddr_in6 local{};
        local.sin6_family = AF_INET6;
        local.sin6_port = htons((uint16_t)port);
        local.sin6_addr = in6addr_any;
        if (bind(sock, (sockaddr*)&local, sizeof(local)) == SOCKET_ERROR) {
            closesocket(sock);
            sock = (decltype(sock))INVALID_SOCKET;
        }
    }
    if (!valid_socket((uintptr_t)sock)) {
        sock = (decltype(sock))socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
        if (!valid_socket((uintptr_t)sock)) return false;
        sockaddr_in local{};
        local.sin_family = AF_INET;
        local.sin_port = htons((uint16_t)port);
        local.sin_addr.s_addr = INADDR_ANY;
        if (bind(sock, (sockaddr*)&local, sizeof(local)) == SOCKET_ERROR) {
            std::cerr << "[Rx] Bind failed" << std::endl;
            return false;
        }
    }
    // Larger kernel buffer absorbs bursts while a frame is being decoded
    int rcvbuf = 4 * 1024 * 1024;
    setsockopt(sock, SOL_SOCKET, SO_RCVBUF, (const char*)&rcvbuf, sizeof(rcvbuf));
    bound = true;
    return true;
}

void QuasarRx::evict(std::map<Key, Frame>::iterator it) {
    buffered -= it->second.stored;
    frames.erase(it);
}

// Evicts the least recently updated frame other than `keep`. Returns false if none.
bool QuasarRx::evict_lru(const Key& keep) {
    auto victim = frames.end();
    for (auto f = frames.begin(); f != frames.end(); ++f)
        if (f->first != keep && (victim == frames.end() || f->second.last_update < victim->second.last_update)) victim = f;
    if (victim == frames.end()) return false;
    evict(victim);
    st.expired++;
    return true;
}

void QuasarRx::evict_stale(Clock::time_point now) {
    for (auto it = frames.begin(); it != frames.end();) {
        if (now - it->second.last_update > limits.frame_timeout) {
            auto next = std::next(it);
            evict(it);
            st.expired++;
            it = next;
        } else {
            ++it;
        }
    }
}

bool QuasarRx::assemble(Frame& f, std::vector<uint8_t>& out) {
    const size_t P = udp::CHUNK_PAYLOAD;
    out.assign((size_t)f.data_shards * P, 0);
    for (uint32_t s = 0; s < f.data_shards; ++s)
        if (!f.shards[s].empty()) std::memcpy(out.data() + (size_t)s * P, f.shards[s].data(), f.shards[s].size());

    Layout l = layout(f.bytes, f.group, f.parity);
    for (uint32_t g = 0; g < f.groups; ++g) {
        uint32_t first = l.group_start(g);
        uint32_t k = l.group_size(g);
        std::vector<const uint8_t*> shards(k + f.parity, nullptr);
        std::vector<uint8_t*> outs(k, nullptr);
        bool missing = false;
        for (uint32_t s = 0; s < k; ++s) {
            outs[s] = out.data() + (size_t)(first + s) * P; // zero-padded view of the shard
            if (!f.shards[first + s].empty()) shards[s] = outs[s];
            else missing = true;
        }
        if (!missing) continue;
        for (uint32_t j = 0; j < f.parity; ++j) {
            auto& p = f.shards[f.data_shards + g * f.parity + j];
            if (!p.empty()) shards[k + j] = p.data();
        }
        if (!fec::decode((int)k, f.parity, P, shards, outs)) return false;
        for (uint32_t s = 0; s < k; ++s) if (!shards[s]) st.recovered++;
    }
    out.resize(f.bytes);
    return true;
}

bool QuasarRx::ingest(const std::string& source, const uint8_t* pkt, size_t n, std::vector<uint8_t>& out_data) {
    auto drop = [&] { st.dropped++; return false; };

    if (n < udp::PACKET_HEADER || n > udp::MAX_PACKET) return drop();
    uint32_t frame_id = get32(pkt);
    uint32_t bytes = get32(pkt + 4);
    uint16_t index = get16(pkt + 8);
    uint8_t group = pkt[10], parity = pkt[11];
    size_t len = n - udp::PACKET_HEADER;

    // Structural checks
    if (bytes == 0 || bytes > limits.max_frame_bytes) return drop();
    if (group < 1 || group > udp::MAX_GROUP || parity > udp::MAX_PARITY) return drop();
    Layout l = layout(bytes, group, parity);
    if (l.total > udp::MAX_PACKETS || index >= l.total) return drop();
    size_t expected = index < l.data_shards
        ? std::min<size_t>(udp::CHUNK_PAYLOAD, bytes - (size_t)index * udp::CHUNK_PAYLOAD)
        : udp::CHUNK_PAYLOAD;
    if (len != expected) return drop();

    auto now = Clock::now();
    evict_stale(now);

    Key key{source, frame_id};
    if (completed.count(key)) return false; // late or redundant packet of a delivered frame
    auto it = frames.find(key);
    if (it == frames.end()) {
        while (frames.size() >= limits.max_inflight_frames && evict_lru(key)) {}
        Frame f;
        f.bytes = bytes; f.group = group; f.parity = parity;
        f.data_shards = (uint16_t)l.data_shards; f.groups = (uint16_t)l.groups;
        f.shards.resize(l.total);
        f.have.assign(l.groups, 0);
        f.seq = next_seq++;
        it = frames.emplace(key, std::move(f)).first;
    } else if (it->second.bytes != bytes || it->second.group != group || it->second.parity != parity) {
        return drop(); // inconsistent with earlier packets of this frame
    }
    Frame& f = it->second;
    if (!f.shards[index].empty()) return drop(); // duplicate

    uint32_t g = l.group_of(index);
    if (f.have[g] >= l.group_size(g)) { f.last_update = now; return false; } // group already recoverable

    // Keep total buffered memory bounded: evict other partial frames (LRU first)
    while (buffered + len > limits.max_buffered_bytes) {
        if (!evict_lru(key)) { evict(frames.find(key)); st.expired++; return drop(); }
    }

    f.shards[index].assign(pkt + udp::PACKET_HEADER, pkt + n);
    f.stored += len;
    buffered += len;
    f.last_update = now;
    if (++f.have[g] == l.group_size(g)) f.groups_ready++;
    if (f.groups_ready < f.groups) return false;

    bool ok = assemble(f, out_data);
    uint64_t seq = f.seq;
    evict(frames.find(key));
    completed.insert(key);
    completed_order.push_back(key);
    if (completed_order.size() > 64) { completed.erase(completed_order.front()); completed_order.pop_front(); }
    if (!ok) { st.dropped++; return false; }

    // Newest frame wins: older partial frames from the same sender are now stale
    for (auto o = frames.begin(); o != frames.end();) {
        auto next = std::next(o);
        if (o->first.first == source && o->second.seq < seq) { evict(o); st.superseded++; }
        o = next;
    }
    return true;
}

bool QuasarRx::receive(std::vector<uint8_t>& out_data) {
    if (!bound) return false;
    uint8_t pkt[udp::MAX_PACKET + 1]; // +1 detects oversized datagrams
    while (true) {
        sockaddr_storage sender{};
        socklen_t addrLen = sizeof(sender);
        int n = recvfrom(sock, (char*)pkt, sizeof(pkt), 0, (sockaddr*)&sender, &addrLen);
        if (n < 0) {
#ifdef _WIN32
            if (WSAGetLastError() == WSAEMSGSIZE) { st.dropped++; continue; }
#else
            if (errno == EINTR) continue;
#endif
            std::cerr << "[Rx] recvfrom failed" << std::endl;
            return false;
        }
        // Sender identity = address + port
        std::string source;
        if (sender.ss_family == AF_INET6) {
            auto* a = (sockaddr_in6*)&sender;
            source.assign((const char*)&a->sin6_addr, sizeof(a->sin6_addr));
            source.append((const char*)&a->sin6_port, sizeof(a->sin6_port));
        } else if (sender.ss_family == AF_INET) {
            auto* a = (sockaddr_in*)&sender;
            source.assign((const char*)&a->sin_addr, sizeof(a->sin_addr));
            source.append((const char*)&a->sin_port, sizeof(a->sin_port));
        }
        if (ingest(source, pkt, (size_t)n, out_data)) return true;
    }
}
