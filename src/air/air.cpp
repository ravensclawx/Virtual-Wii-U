#include "air/air.h"
#include <arpa/inet.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <mutex>
#include <string>
#include <vector>

namespace {
struct End {
    std::mutex m;
    std::condition_variable cv;
    std::deque<std::vector<uint8_t>> q;
};
End g_end[2];
std::atomic<uint64_t> g_latestTime{0};
constexpr size_t kMost = 8192;   // messages waiting at one end: some seconds of a whole stream

// The UDP carrier: the station is the sender of the last datagram.
struct Udp {
    int fd = -1;
    sockaddr_in peer{};
    bool havePeer = false;
};
Udp g_udp;
Udp& TheUdp() { return g_udp; }
}

extern "C" int air_listen_udp(const char* address, int port) {
    Udp& u = g_udp;
    if (u.fd >= 0) return 1;
    sockaddr_in a{};
    a.sin_family = AF_INET; a.sin_port = htons(uint16_t(port));
    const int fd = ::socket(AF_INET, SOCK_DGRAM, 0);
    if (fd < 0 || ::inet_pton(AF_INET, address, &a.sin_addr) != 1 || ::bind(fd, reinterpret_cast<sockaddr*>(&a), sizeof a) < 0) {
        std::fprintf(stderr, "[AIR] cannot listen on UDP %s:%d\n", address, port);
        if (fd >= 0) ::close(fd);
        return 0;
    }
    ::fcntl(fd, F_SETFL, ::fcntl(fd, F_GETFL, 0) | O_NONBLOCK);
    u.fd = fd;
    std::printf("[AIR] the access point listens on UDP %s:%d; the station is outside this process\n", address, port);
    return 1;
}

extern "C" int air_external(void) { return TheUdp().fd >= 0; }

extern "C" void air_put(int to, const uint8_t* msg, int len) {
    if (len <= 0) return;
    Udp& u = TheUdp();
    if (u.fd >= 0) {
        if (to == AIR_STATION && u.havePeer) ::sendto(u.fd, msg, size_t(len), 0, reinterpret_cast<const sockaddr*>(&u.peer), sizeof u.peer);
        return;
    }
    if (to == AIR_STATION && len >= 9 && msg[0] == 'T') {
        uint64_t t = 0;
        for (int i = 0; i < 8; i++) t |= uint64_t(msg[1 + i]) << (8 * i);
        g_latestTime.store(t, std::memory_order_release);
    }
    End& e = g_end[to & 1];
    {
        std::lock_guard<std::mutex> lk(e.m);
        if (e.q.size() >= kMost) return;
        e.q.emplace_back(msg, msg + len);
    }
    e.cv.notify_one();
}

extern "C" int air_get(int at, uint8_t* buf, int max) {
    Udp& u = TheUdp();
    if (u.fd >= 0) {
        if (at != AIR_ACCESS_POINT) return 0;
        sockaddr_in from{}; socklen_t fl = sizeof from;
        const ssize_t n = ::recvfrom(u.fd, buf, size_t(max), 0, reinterpret_cast<sockaddr*>(&from), &fl);
        if (n <= 0) return 0;
        u.peer = from; u.havePeer = true;
        return int(n);
    }
    End& e = g_end[at & 1];
    std::lock_guard<std::mutex> lk(e.m);
    if (e.q.empty()) return 0;
    const std::vector<uint8_t>& f = e.q.front();
    const int n = int(f.size()) < max ? int(f.size()) : max;
    std::memcpy(buf, f.data(), size_t(n));
    e.q.pop_front();
    return n;
}

extern "C" int air_wait(int at, int ms) {
    End& e = g_end[at & 1];
    std::unique_lock<std::mutex> lk(e.m);
    return e.cv.wait_for(lk, std::chrono::milliseconds(ms), [&] { return !e.q.empty(); }) ? 1 : 0;
}

extern "C" void air_clear(int at) {
    End& e = g_end[at & 1];
    std::lock_guard<std::mutex> lk(e.m);
    e.q.clear();
}

extern "C" unsigned air_depth(int at) {
    End& e = g_end[at & 1];
    std::lock_guard<std::mutex> lk(e.m);
    return unsigned(e.q.size());
}

extern "C" uint64_t air_latest_time(void) {
    return g_latestTime.load(std::memory_order_acquire);
}
