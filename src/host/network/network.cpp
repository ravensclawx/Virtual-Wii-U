// STAND-IN for the radio and the home network: see network.h. This file takes the station's frames
// apart and asks the host's sockets what has arrived; the answers the network gives itself are in
// services.cpp, the forwarding in nat.cpp.
#include "host/network/network.h"
#include <cstring>

namespace host {

Network::Network(const uint8_t stationMac[6]) {
    std::memcpy(stationMac_.data(), stationMac, 6);
}

void Network::Emit(const std::vector<uint8_t>& eth) {
    toStation_.push_back(eth);
    stationBacklog_++;
}

bool Network::Receive(std::vector<uint8_t>& eth) {
    if (toStation_.empty()) return false;
    eth = std::move(toStation_.front());
    toStation_.pop_front();
    return true;
}

bool Network::Send(const uint8_t* eth, size_t len) {
    if (len < 14) return false;
    uint16_t ethType = uint16_t(eth[12] << 8) | eth[13];

    // ARP Request (0x0806) -> reply with virtual gateway MAC (ignore RFC 5227 DAD probes for Wii U's own IP!)
    if (ethType == 0x0806 && len >= 42 && eth[20] == 0x00 && eth[21] == 0x01) {
        AnswerArp(eth);
        return false;
    }

    // IPv4 UDP DHCP DISCOVER/REQUEST (src port 68 -> dst port 67) -> send DHCP OFFER / ACK (192.168.42.2)
    if (ethType == 0x0800 && len >= 14 + 20 + 8 + 240 && eth[23] == 17) {
        uint16_t dstPort = uint16_t(eth[36] << 8) | eth[37];
        if (dstPort == 67) {
            AnswerDhcp(eth, len);
            return false;
        }
    }

    if (ethType != 0x0800 || len < 34) return true;
    const uint8_t* ip = eth + 14;
    uint8_t ihl = uint8_t((ip[0] & 0x0Fu) * 4u);
    if (ihl < 20 || len < size_t(14 + ihl)) return true;
    uint16_t ipTotalLen = uint16_t(ip[2] << 8) | ip[3];
    if (ipTotalLen < ihl || size_t(14 + ipTotalLen) > len) ipTotalLen = uint16_t(len - 14);
    uint8_t proto = ip[9];
    uint32_t dstIp = (uint32_t(ip[16]) << 24) | (uint32_t(ip[17]) << 16) | (uint32_t(ip[18]) << 8) | ip[19];

    // 1) ICMP Echo Request (ping) -> instant Echo Reply
    if (proto == 1 && ipTotalLen >= ihl + 8 && ip[ihl] == 8) {
        AnswerPing(eth, ip, ihl, ipTotalLen);
        return true;
    }

    // 2) UDP: DNS proxy (port 53) or host UDP NAT
    if (proto == 17 && ipTotalLen >= ihl + 8) {
        const uint8_t* udp = ip + ihl;
        uint16_t srcPort = uint16_t(udp[0] << 8) | udp[1];
        uint16_t dstPort = uint16_t(udp[2] << 8) | udp[3];
        uint16_t udpLen  = uint16_t(udp[4] << 8) | udp[5];
        if (udpLen < 8 || ihl + udpLen > ipTotalLen) return true;
        const uint8_t* pay = udp + 8;
        size_t payLen = udpLen - 8;

        if (dstPort == 53 && payLen >= 12) AskDns(pay, payLen, dstIp, srcPort);
        else ForwardUdp(dstIp, srcPort, dstPort, pay, payLen);
        return true;
    }

    // 3) TCP NAT (IOS-NET <-> host non-blocking TCP sockets)
    if (proto == 6 && ipTotalLen >= ihl + 20) TcpFromStation(ip, ihl, ipTotalLen, dstIp);
    return true;
}

bool Network::Ready(int fd) const {
    for (const auto& f : pollFds_) if (f.fd == decltype(f.fd)(fd)) return f.revents != 0;
    return true; // not asked about
}

bool Network::Poll(size_t stationBacklog) {
    stationBacklog_ = stationBacklog;
    bool queued = false;

    // One system call asks about every socket; the per-socket calls below run only for those with
    // something to report. This runs about two thousand times a second.
    pollFds_.clear();
    for (const auto& c : tcpConns_)
        if (c.fd >= 0 && !c.dead) { pollfd p{}; p.fd = decltype(p.fd)(c.fd); p.events = short(c.connected ? POLLIN : POLLOUT); pollFds_.push_back(p); }
    for (const auto& u : udpSocks_)
        if (u.fd >= 0) { pollfd p{}; p.fd = decltype(p.fd)(u.fd); p.events = POLLIN; pollFds_.push_back(p); }
    if (!pollFds_.empty() && host::net::Poll(pollFds_.data(), nfds_t(pollFds_.size()), 0) < 0)
        for (auto& f : pollFds_) f.revents = POLLIN | POLLOUT; // could not ask: try each socket as before

    PollDns(queued);
    PollTcp(queued);
    PollUdp(queued);
    return queued;
}

} // namespace host
