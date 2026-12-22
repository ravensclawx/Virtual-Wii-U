// STAND-IN for the home network's way out: the router carries the station's UDP and TCP to the
// internet over the host's sockets. Towards the console it speaks real TCP (sequence numbers, the
// console's receive window, retransmission); the far side of each connection is a host socket.
// See network.h.
#include "debug/switches.h"
#include "host/network/network.h"
#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include "host/net.h"
#include <cerrno>

namespace host {

static uint64_t NowMs() {
    return uint64_t(std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now().time_since_epoch()).count());
}
static bool TraceNet() { static const bool on = debug::Value("net.trace") != nullptr; return on; }

static int OpenNonBlockingSocket(int type) {
    int fd = host::net::OpenSocket(AF_INET, type, 0);
    if (fd < 0) return fd;
    host::net::SetNonBlocking(fd);
    return fd;
}

void Network::ForwardUdp(uint32_t dstIp, uint16_t srcPort, uint16_t dstPort, const uint8_t* pay, size_t payLen) {
    int fd = -1;
    for (auto& s : udpSocks_) {
        if (s.localPort == srcPort) { fd = s.fd; break; }
    }
    if (fd < 0) {
        fd = OpenNonBlockingSocket(SOCK_DGRAM);
        if (fd >= 0) udpSocks_.push_back({ fd, srcPort });
    }
    if (fd >= 0) {
        const uint32_t hostIp = (customNetwork_ && dstIp == kVirtualServerIp) ? 0x7F000001u : dstIp;
        struct sockaddr_in dst{};
        dst.sin_family = AF_INET;
        dst.sin_addr.s_addr = htonl(hostIp);
        dst.sin_port = htons(dstPort);
        (void)host::net::SendTo(fd, pay, payLen, reinterpret_cast<struct sockaddr*>(&dst), sizeof(dst));
    }
}

void Network::TcpFromStation(const uint8_t* ip, uint8_t ihl, uint16_t ipTotalLen, uint32_t dstIp) {
    const uint8_t* tcp = ip + ihl;
    uint16_t srcPort = uint16_t(tcp[0] << 8) | tcp[1];
    uint16_t dstPort = uint16_t(tcp[2] << 8) | tcp[3];
    uint32_t seq = (uint32_t(tcp[4]) << 24) | (uint32_t(tcp[5]) << 16) | (uint32_t(tcp[6]) << 8) | tcp[7];
    uint8_t  doff = uint8_t((tcp[12] >> 4) * 4u);
    uint8_t  flags = tcp[13];
    if (doff < 20 || ihl + doff > ipTotalLen) return;
    const uint8_t* pay = tcp + doff;
    size_t payLen = ipTotalLen - ihl - doff;

    auto findConn = [&]() -> TcpConn* {
        for (auto& c : tcpConns_)
            if (c.localPort == srcPort && c.remoteIp == dstIp && c.remotePort == dstPort)
                return &c;
        return nullptr;
    };

    if ((flags & 0x02) && !(flags & 0x10)) { // SYN
        if (auto* old = findConn()) {
            if (old->fd >= 0) host::net::CloseSocket(old->fd);
            old->fd = -1;
        }
        int fd = OpenNonBlockingSocket(SOCK_STREAM);
        if (fd < 0) {
            SendIpv4Tcp(dstIp, dstPort, srcPort, 0, seq + 1, 0x14, nullptr, 0); // RST+ACK
            return;
        }
        const bool toLocalVnn = customNetwork_ && dstIp == kVirtualServerIp;
        const uint32_t hostIp = toLocalVnn ? 0x7F000001u : dstIp;
        const uint16_t hostPort = !toLocalVnn ? dstPort
            : (dstPort == 80 ? kVirtualHttpPort : dstPort == 443 ? kVirtualHttpsPort : dstPort);
        struct sockaddr_in dst{};
        dst.sin_family = AF_INET;
        dst.sin_addr.s_addr = htonl(hostIp);
        dst.sin_port = htons(hostPort);
        int cr = connect(fd, reinterpret_cast<struct sockaddr*>(&dst), sizeof(dst));
        const int cerr = cr < 0 ? host::net::LastError() : 0;
        if (TraceNet()) std::printf("[BCM-TCP] SYN %u.%u.%u.%u:%u (sport=%u) -> cr=%d error=%d\n",
                    (dstIp >> 24) & 0xFF, (dstIp >> 16) & 0xFF, (dstIp >> 8) & 0xFF, dstIp & 0xFF,
                    dstPort, srcPort, cr, cerr);
        if (cr < 0 && !host::net::InProgress(cerr)) {
            host::net::CloseSocket(fd);
            SendIpv4Tcp(dstIp, dstPort, srcPort, 0, seq + 1, 0x14, nullptr, 0);
            return;
        }
        TcpConn conn;
        conn.fd = fd;
        conn.remoteIp = dstIp;
        conn.remotePort = dstPort;
        conn.localPort = srcPort;
        conn.guestSeq = seq + 1;
        conn.sndUna = conn.sndNxt = nextHostIsn_;
        nextHostIsn_ += 0x10000u;
        conn.guestWnd = uint32_t(tcp[14] << 8) | tcp[15];
        conn.connected = (cr == 0);
        if (conn.connected) {
            SendIpv4Tcp(dstIp, dstPort, srcPort, conn.sndNxt, conn.guestSeq, 0x12, nullptr, 0); // SYN+ACK
            conn.sndUna = ++conn.sndNxt;
        }
        tcpConns_.push_back(conn);
        return;
    }

    TcpConn* c = findConn();
    if (!c || c->dead) {
        if (!(flags & 0x04))
            SendIpv4Tcp(dstIp, dstPort, srcPort, 0, seq + uint32_t(payLen) + ((flags & 1) ? 1 : 0), 0x14, nullptr, 0);
        return;
    }
    if (flags & 0x04) { // RST
        if (c->fd >= 0) host::net::CloseSocket(c->fd);
        c->fd = -1; c->dead = true;
        return;
    }
    if (flags & 0x10) { // the console's acknowledgement and receive window
        const uint32_t ack = (uint32_t(tcp[8]) << 24) | (uint32_t(tcp[9]) << 16) | (uint32_t(tcp[10]) << 8) | tcp[11];
        c->guestWnd = uint32_t(tcp[14] << 8) | tcp[15];
        const uint32_t acked = ack - c->sndUna, outstanding = c->sndNxt - c->sndUna;
        if (acked != 0 && acked <= outstanding) {
            size_t drop = acked < c->sndBuf.size() ? acked : c->sndBuf.size(); // a FIN takes a number but no byte
            c->sndBuf.erase(c->sndBuf.begin(), c->sndBuf.begin() + long(drop));
            c->sndUna = ack; c->dupAcks = 0; c->lastProgressMs = NowMs();
        } else if (acked == 0 && outstanding != 0 && payLen == 0 && !(flags & 0x01)) {
            if (++c->dupAcks == 3) { c->sndNxt = c->sndUna; if (c->finSent && !c->sndBuf.empty()) c->finSent = false; } // resend from the gap
        }
    }
    if (payLen > 0) {
        if (seq == c->guestSeq && c->fd >= 0) {
            long sent = host::net::Send(c->fd, pay, payLen);
            if (TraceNet()) std::printf("[BCM-TCP] TX %zu bytes (sent=%ld) to %u.%u.%u.%u:%u\n",
                        payLen, sent, (dstIp >> 24) & 0xFF, (dstIp >> 16) & 0xFF, (dstIp >> 8) & 0xFF, dstIp & 0xFF, dstPort);
            if (sent > 0) c->guestSeq += uint32_t(sent); // anything not taken is sent again by the console
            if (size_t(sent > 0 ? sent : 0) != payLen) flags &= uint8_t(~0x01);
        } else if (seq != c->guestSeq) flags &= uint8_t(~0x01);
        SendIpv4Tcp(dstIp, dstPort, srcPort, c->sndNxt, c->guestSeq, 0x10, nullptr, 0); // ACK
    }
    if ((flags & 0x01) && seq + uint32_t(payLen) == c->guestSeq) { // FIN
        c->guestSeq++;
        if (c->fd >= 0) { host::net::CloseSocket(c->fd); c->fd = -1; }
        if (!c->finSent) {
            c->sndBuf.erase(c->sndBuf.begin() + long(c->sndNxt - c->sndUna), c->sndBuf.end()); // unsent bytes are dropped
            SendIpv4Tcp(dstIp, dstPort, srcPort, c->sndNxt, c->guestSeq, 0x11, nullptr, 0); // FIN+ACK
            c->sndNxt++; c->finSent = true;
        } else SendIpv4Tcp(dstIp, dstPort, srcPort, c->sndNxt, c->guestSeq, 0x10, nullptr, 0);
        c->dead = true;
    }
}

void Network::SendIpv4Udp(uint32_t srcIp, uint16_t srcPort, uint16_t dstPort, const uint8_t* data, size_t dataLen) {
    size_t ipLen = 20 + 8 + dataLen;
    std::vector<uint8_t> eth(14 + ipLen, 0);
    std::memcpy(eth.data() + 0, stationMac_.data(), 6);
    std::memcpy(eth.data() + 6, kAccessPointMac, 6);
    eth[12] = 0x08; eth[13] = 0x00;
    uint8_t* ip = eth.data() + 14;
    ip[0] = 0x45; ip[2] = uint8_t(ipLen >> 8); ip[3] = uint8_t(ipLen);
    ip[8] = 64; ip[9] = 17;
    ip[12] = uint8_t(srcIp >> 24); ip[13] = uint8_t(srcIp >> 16);
    ip[14] = uint8_t(srcIp >> 8);  ip[15] = uint8_t(srcIp);
    std::memcpy(ip + 16, kStationIp, 4);
    uint32_t csum = 0;
    for (int i = 0; i < 20; i += 2) csum += uint32_t(ip[i] << 8) | ip[i + 1];
    while (csum >> 16) csum = (csum & 0xFFFF) + (csum >> 16);
    ip[10] = uint8_t((~csum) >> 8); ip[11] = uint8_t(~csum);
    uint8_t* udp = ip + 20;
    uint16_t ulen = uint16_t(8 + dataLen);
    udp[0] = uint8_t(srcPort >> 8); udp[1] = uint8_t(srcPort);
    udp[2] = uint8_t(dstPort >> 8); udp[3] = uint8_t(dstPort);
    udp[4] = uint8_t(ulen >> 8);    udp[5] = uint8_t(ulen);
    if (data && dataLen > 0) std::memcpy(udp + 8, data, dataLen);
    Emit(eth);
}

void Network::SendIpv4Tcp(uint32_t srcIp, uint16_t srcPort, uint16_t dstPort, uint32_t seq, uint32_t ack, uint8_t flags, const uint8_t* data, size_t dataLen) {
    size_t tcpLen = 20 + dataLen;
    size_t ipLen = 20 + tcpLen;
    std::vector<uint8_t> eth(14 + ipLen, 0);
    std::memcpy(eth.data() + 0, stationMac_.data(), 6);
    std::memcpy(eth.data() + 6, kAccessPointMac, 6);
    eth[12] = 0x08; eth[13] = 0x00;
    uint8_t* ip = eth.data() + 14;
    ip[0] = 0x45; ip[2] = uint8_t(ipLen >> 8); ip[3] = uint8_t(ipLen);
    ip[8] = 64; ip[9] = 6;
    ip[12] = uint8_t(srcIp >> 24); ip[13] = uint8_t(srcIp >> 16);
    ip[14] = uint8_t(srcIp >> 8);  ip[15] = uint8_t(srcIp);
    std::memcpy(ip + 16, kStationIp, 4);
    uint32_t csum = 0;
    for (int i = 0; i < 20; i += 2) csum += uint32_t(ip[i] << 8) | ip[i + 1];
    while (csum >> 16) csum = (csum & 0xFFFF) + (csum >> 16);
    ip[10] = uint8_t((~csum) >> 8); ip[11] = uint8_t(~csum);

    uint8_t* tcp = ip + 20;
    tcp[0] = uint8_t(srcPort >> 8); tcp[1] = uint8_t(srcPort);
    tcp[2] = uint8_t(dstPort >> 8); tcp[3] = uint8_t(dstPort);
    tcp[4] = uint8_t(seq >> 24); tcp[5] = uint8_t(seq >> 16); tcp[6] = uint8_t(seq >> 8); tcp[7] = uint8_t(seq);
    tcp[8] = uint8_t(ack >> 24); tcp[9] = uint8_t(ack >> 16); tcp[10] = uint8_t(ack >> 8); tcp[11] = uint8_t(ack);
    tcp[12] = 0x50; // data offset = 20 bytes
    tcp[13] = flags;
    tcp[14] = 0xFF; tcp[15] = 0xFF; // window = 65535
    if (data && dataLen > 0) std::memcpy(tcp + 20, data, dataLen);

    // TCP pseudo-header + segment checksum
    uint32_t tsum = 0;
    tsum += (srcIp >> 16) + (srcIp & 0xFFFF);
    tsum += (192u << 8 | 168u) + (42u << 8 | 2u);
    tsum += 6u + uint32_t(tcpLen);
    for (size_t i = 0; i + 1 < tcpLen; i += 2) tsum += uint32_t(tcp[i] << 8) | tcp[i + 1];
    if (tcpLen & 1) tsum += uint32_t(tcp[tcpLen - 1]) << 8;
    while (tsum >> 16) tsum = (tsum & 0xFFFF) + (tsum >> 16);
    tcp[16] = uint8_t((~tsum) >> 8); tcp[17] = uint8_t(~tsum);
    Emit(eth);
}

// Moves data from the far side to the console: takes what the host socket has, sends what the
// console's receive window allows, sends again what was not acknowledged in time, and closes with
// a FIN once everything has been delivered.
void Network::TcpPump(TcpConn& c, bool& queued) {
    const uint64_t now = NowMs();
    while (c.fd >= 0 && !c.hostEof && c.hostReadable && c.sndBuf.size() < 256u * 1024u) {
        uint8_t buf[16384];
        long n = host::net::Recv(c.fd, buf, sizeof(buf));
        if (n > 0) {
            if (TraceNet()) std::printf("[BCM-TCP] RX %ld bytes from %u.%u.%u.%u:%u\n", n,
                        (c.remoteIp >> 24) & 0xFF, (c.remoteIp >> 16) & 0xFF, (c.remoteIp >> 8) & 0xFF, c.remoteIp & 0xFF, c.remotePort);
            if (c.sndBuf.empty()) c.lastProgressMs = now;
            c.sndBuf.insert(c.sndBuf.end(), buf, buf + n);
        } else {
            if (n == 0 || !host::net::WouldBlock(host::net::LastError())) { c.hostEof = true; host::net::CloseSocket(c.fd); c.fd = -1; }
            break;
        }
    }
    const uint32_t kMss = 1400;
    uint32_t sent = c.sndNxt - c.sndUna - ((c.finSent && c.sndNxt != c.sndUna) ? 1u : 0u); // bytes in flight
    if (sent > c.sndBuf.size()) sent = uint32_t(c.sndBuf.size());
    // Nothing acknowledged for a while: go back to the oldest unacknowledged byte (this is also
    // the probe of a closed window).
    if ((c.sndNxt != c.sndUna) && now - c.lastProgressMs > 400) {
        c.lastProgressMs = now; c.dupAcks = 0;
        if (c.sndBuf.empty()) { // only the FIN is outstanding
            SendIpv4Tcp(c.remoteIp, c.remotePort, c.localPort, c.sndUna, c.guestSeq, 0x11, nullptr, 0);
            queued = true; return;
        }
        c.sndNxt = c.sndUna; c.finSent = false; sent = 0;
        uint8_t seg[kMss]; const uint32_t n = uint32_t(std::min<size_t>(kMss, c.sndBuf.size()));
        std::copy(c.sndBuf.begin(), c.sndBuf.begin() + n, seg);
        SendIpv4Tcp(c.remoteIp, c.remotePort, c.localPort, c.sndNxt, c.guestSeq, 0x18, seg, n);
        c.sndNxt += n; queued = true;
        return;
    }
    if (!c.finSent) {
        sent = c.sndNxt - c.sndUna;
        // At most a few segments in flight: the console's Wi-Fi driver drops frames ("dhd_sendup:
        // error -40") when they arrive faster than its network stack takes them.
        const uint32_t kFlight = 8 * kMss;
        while (sent < c.sndBuf.size() && sent < c.guestWnd && sent < kFlight && stationBacklog_ < 16) {
            uint8_t seg[kMss];
            uint32_t n = uint32_t(std::min<size_t>(kMss, c.sndBuf.size() - sent));
            if (n > c.guestWnd - sent) n = c.guestWnd - sent;
            std::copy(c.sndBuf.begin() + sent, c.sndBuf.begin() + sent + n, seg);
            if (sent == 0) c.lastProgressMs = now;
            SendIpv4Tcp(c.remoteIp, c.remotePort, c.localPort, c.sndNxt, c.guestSeq, 0x18, seg, n);
            c.sndNxt += n; sent += n; queued = true;
        }
        if (c.hostEof && sent == c.sndBuf.size()) {
            SendIpv4Tcp(c.remoteIp, c.remotePort, c.localPort, c.sndNxt, c.guestSeq, 0x11, nullptr, 0);
            c.sndNxt++; c.finSent = true; queued = true;
            if (sent == 0) c.lastProgressMs = now;
        }
    }
}

void Network::PollTcp(bool& queued) {
    for (auto it = tcpConns_.begin(); it != tcpConns_.end(); ) {
        if (it->dead) { if (it->fd >= 0) host::net::CloseSocket(it->fd); it = tcpConns_.erase(it); continue; }
        if (!it->connected) {
            if (Ready(it->fd)) {
                int err = 0; socklen_t elen = sizeof(err);
                getsockopt(it->fd, SOL_SOCKET, SO_ERROR, reinterpret_cast<char*>(&err), &elen);
                if (err == 0) {
                    it->connected = true;
                    if (TraceNet()) std::printf("[BCM-TCP] CONNECTED %u.%u.%u.%u:%u -> sending SYN+ACK\n",
                                (it->remoteIp >> 24) & 0xFF, (it->remoteIp >> 16) & 0xFF, (it->remoteIp >> 8) & 0xFF, it->remoteIp & 0xFF, it->remotePort);
                    SendIpv4Tcp(it->remoteIp, it->remotePort, it->localPort, it->sndNxt, it->guestSeq, 0x12, nullptr, 0);
                    it->sndUna = ++it->sndNxt;
                } else {
                    std::printf("[BCM-TCP] CONNECT ERR=%d %u.%u.%u.%u:%u\n", err,
                                (it->remoteIp >> 24) & 0xFF, (it->remoteIp >> 16) & 0xFF, (it->remoteIp >> 8) & 0xFF, it->remoteIp & 0xFF, it->remotePort);
                    SendIpv4Tcp(it->remoteIp, it->remotePort, it->localPort, 0, it->guestSeq, 0x14, nullptr, 0);
                    host::net::CloseSocket(it->fd); it->fd = -1; it->dead = true;
                }
                queued = true;
            }
        } else {
            it->hostReadable = Ready(it->fd);
            TcpPump(*it, queued);
        }
        ++it;
    }
}

void Network::PollUdp(bool& queued) {
    for (auto& u : udpSocks_) {
        if (u.fd < 0) continue;
        if (Ready(u.fd)) {
            uint8_t buf[1460];
            struct sockaddr_in from{};
            socklen_t flen = sizeof(from);
            long n = host::net::RecvFrom(u.fd, buf, sizeof(buf), reinterpret_cast<struct sockaddr*>(&from), &flen);
            if (n > 0) {
                uint32_t srcIp = ntohl(from.sin_addr.s_addr);
                if (customNetwork_ && srcIp == 0x7F000001u) srcIp = kVirtualServerIp;
                SendIpv4Udp(srcIp, ntohs(from.sin_port), u.localPort, buf, size_t(n));
                queued = true;
            }
        }
    }
}

} // namespace host
