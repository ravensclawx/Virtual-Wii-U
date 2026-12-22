// STAND-IN for the home network's own services: the router's ARP answers, its address service
// (DHCP: the one station is always given 192.168.42.2), ping answered for every address, and DNS
// answered through the host's resolver. See network.h.
#include "host/network/network.h"
#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstring>
#include "host/net.h"

namespace host {

void Network::AnswerArp(const uint8_t* eth) {
    if (std::memcmp(eth + 38, kStationIp, 4) == 0) return;
    std::vector<uint8_t> rep(42, 0);
    std::memcpy(rep.data() + 0, eth + 6, 6);    // dst = sender MAC
    std::memcpy(rep.data() + 6, kAccessPointMac, 6);     // src = GW MAC
    rep[12] = 0x08; rep[13] = 0x06;             // ARP
    rep[14] = 0x00; rep[15] = 0x01;             // Ethernet
    rep[16] = 0x08; rep[17] = 0x00;             // IPv4
    rep[18] = 6; rep[19] = 4;                   // hlen/plen
    rep[20] = 0x00; rep[21] = 0x02;             // ARP REPLY
    std::memcpy(rep.data() + 22, kAccessPointMac, 6);    // sender MAC
    std::memcpy(rep.data() + 28, eth + 38, 4);  // sender IP = requested target IP
    std::memcpy(rep.data() + 32, eth + 22, 6);  // target MAC
    std::memcpy(rep.data() + 38, eth + 28, 4);  // target IP
    Emit(rep);
}

void Network::AnswerDhcp(const uint8_t* eth, size_t len) {
    const uint8_t* bootp = eth + 42;
    uint8_t msgType = 1; // default DISCOVER -> OFFER(2)
    for (size_t i = 240; i + 2 < len - 42; ) {
        uint8_t opt = bootp[i];
        if (opt == 0xFF) break;
        if (opt == 0) { i++; continue; }
        uint8_t olen = bootp[i + 1];
        if (opt == 53 && olen >= 1) msgType = bootp[i + 2];
        i += 2 + olen;
    }
    uint8_t replyType = (msgType == 1) ? 2 : 5; // OFFER(2) or ACK(5)
    std::vector<uint8_t> rep(14 + 20 + 8 + 300, 0);
    std::memcpy(rep.data() + 0, eth + 6, 6);
    std::memcpy(rep.data() + 6, kAccessPointMac, 6);
    rep[12] = 0x08; rep[13] = 0x00; // IPv4
    uint8_t* ip = rep.data() + 14;
    uint16_t ipLen = uint16_t(rep.size() - 14);
    ip[0] = 0x45; ip[2] = uint8_t(ipLen >> 8); ip[3] = uint8_t(ipLen);
    ip[8] = 64; ip[9] = 17; // UDP
    std::memcpy(ip + 12, kGatewayIp, 4);
    std::memcpy(ip + 16, kStationIp, 4);
    uint32_t csum = 0;
    for (int i = 0; i < 20; i += 2) csum += uint32_t(ip[i] << 8) | ip[i + 1];
    while (csum >> 16) csum = (csum & 0xFFFF) + (csum >> 16);
    ip[10] = uint8_t((~csum) >> 8); ip[11] = uint8_t(~csum);
    uint8_t* udp = rep.data() + 34;
    uint16_t udpLen = uint16_t(rep.size() - 34);
    udp[0] = 0; udp[1] = 67; udp[2] = 0; udp[3] = 68;
    udp[4] = uint8_t(udpLen >> 8); udp[5] = uint8_t(udpLen);
    uint8_t* dh = rep.data() + 42;
    dh[0] = 2; dh[1] = 1; dh[2] = 6; // BOOTREPLY
    std::memcpy(dh + 4, bootp + 4, 4);   // xid
    std::memcpy(dh + 16, kStationIp, 4);     // yiaddr = 192.168.42.2
    std::memcpy(dh + 20, kGatewayIp, 4);      // siaddr = 192.168.42.1
    std::memcpy(dh + 28, bootp + 28, 16);// chaddr
    dh[236] = 99; dh[237] = 130; dh[238] = 83; dh[239] = 99; // magic cookie
    size_t o = 240;
    dh[o++] = 53; dh[o++] = 1; dh[o++] = replyType;
    dh[o++] = 54; dh[o++] = 4; std::memcpy(dh + o, kGatewayIp, 4); o += 4;
    dh[o++] = 51; dh[o++] = 4; dh[o++] = 0; dh[o++] = 0; dh[o++] = 0x0E; dh[o++] = 0x10; // 3600s lease
    dh[o++] = 1;  dh[o++] = 4; dh[o++] = 255; dh[o++] = 255; dh[o++] = 255; dh[o++] = 0;
    dh[o++] = 3;  dh[o++] = 4; std::memcpy(dh + o, kGatewayIp, 4); o += 4;
    dh[o++] = 6;  dh[o++] = 4; std::memcpy(dh + o, kGatewayIp, 4); o += 4;
    dh[o++] = 0xFF;
    std::printf("[BCM-WIFI] Virtual DHCP %s -> 192.168.42.2\n", replyType == 2 ? "OFFER" : "ACK");
    Emit(rep);
}

void Network::AnswerPing(const uint8_t* eth, const uint8_t* ip, uint8_t ihl, uint16_t ipTotalLen) {
    std::vector<uint8_t> rep(14 + ipTotalLen, 0);
    std::memcpy(rep.data() + 0, eth + 6, 6);
    std::memcpy(rep.data() + 6, kAccessPointMac, 6);
    rep[12] = 0x08; rep[13] = 0x00;
    std::memcpy(rep.data() + 14, ip, ipTotalLen);
    uint8_t* rip = rep.data() + 14;
    std::memcpy(rip + 12, ip + 16, 4);
    std::memcpy(rip + 16, ip + 12, 4);
    rip[10] = rip[11] = 0;
    uint32_t csum = 0;
    for (int i = 0; i < ihl; i += 2) csum += uint32_t(rip[i] << 8) | rip[i + 1];
    while (csum >> 16) csum = (csum & 0xFFFF) + (csum >> 16);
    rip[10] = uint8_t((~csum) >> 8); rip[11] = uint8_t(~csum);
    uint8_t* icmp = rip + ihl;
    icmp[0] = 0; // Echo Reply
    icmp[2] = icmp[3] = 0;
    uint32_t icsum = 0;
    size_t icmpLen = ipTotalLen - ihl;
    for (size_t i = 0; i + 1 < icmpLen; i += 2) icsum += uint32_t(icmp[i] << 8) | icmp[i + 1];
    if (icmpLen & 1) icsum += uint32_t(icmp[icmpLen - 1]) << 8;
    while (icsum >> 16) icsum = (icsum & 0xFFFF) + (icsum >> 16);
    icmp[2] = uint8_t((~icsum) >> 8); icmp[3] = uint8_t(~icsum);
    Emit(rep);
}

static bool IsVirtualNintendoNetworkHost(const std::string& raw) {
    std::string h = raw;
    std::transform(h.begin(), h.end(), h.begin(), [](unsigned char c) { return char(std::tolower(c)); });
    auto endsWith = [&](const char* suf) {
        const size_t n = std::strlen(suf);
        return h.size() >= n && h.compare(h.size() - n, n, suf) == 0;
    };
    if (h == "account.nintendo.net" || h == "conntest.nintendowifi.net" ||
        h == "ctest.cdn.nintendo.net" || h == "mii-images.cdn.nintendo.net" ||
        h == "idbe-wup.cdn.nintendo.net" || h == "pushmore.wup.shop.nintendo.net" ||
        h == "tagaya.wup.shop.nintendo.net" || h == "ecs.wup.shop.nintendo.net" ||
        h == "ias.wup.shop.nintendo.net" || h == "cas.wup.shop.nintendo.net" ||
        h == "samurai.wup.shop.nintendo.net" || h == "ninja.wup.shop.nintendo.net") {
        return true;
    }
    return endsWith(".olv.nintendo.net") || endsWith(".app.nintendo.net");
}

void Network::AskDns(const uint8_t* pay, size_t payLen, uint32_t dstIp, uint16_t srcPort) {
    // Parse DNS QNAME
    std::string qname;
    size_t p = 12;
    while (p < payLen && pay[p] != 0) {
        uint8_t l = pay[p++];
        if (p + l > payLen) break;
        if (!qname.empty()) qname.push_back('.');
        qname.append(reinterpret_cast<const char*>(pay + p), l);
        p += l;
    }
    if (p < payLen) p++; // null
    size_t qend = std::min(payLen, p + 4);

    DnsQuery query{qname, dstIp, srcPort, {pay, pay + qend}, {}};
    if (qname.empty()) {
        ReplyDns(query, 0);
    } else if (customNetwork_ && IsVirtualNintendoNetworkHost(qname)) {
        ReplyDns(query, kVirtualServerIp);
    } else if (pendingDns_.size() < 8) {
        // The host resolver can block for seconds. Bound outstanding
        // UDP requests and keep all SDIO state on the emulation thread.
        query.result = std::async(std::launch::async, [qname]() -> uint32_t {
            host::net::Init();
            struct addrinfo hints{}, *res = nullptr;
            hints.ai_family = AF_INET;
            if (getaddrinfo(qname.c_str(), nullptr, &hints, &res) != 0 || !res) return 0;
            const auto ip = ntohl(reinterpret_cast<sockaddr_in*>(res->ai_addr)->sin_addr.s_addr);
            freeaddrinfo(res);
            return ip;
        });
        pendingDns_.push_back(std::move(query));
    }
}

void Network::ReplyDns(DnsQuery& query, uint32_t resolvedIp) {
    std::printf("[BCM-DNS] %s -> %u.%u.%u.%u\n", query.name.c_str(),
                (resolvedIp >> 24) & 0xFF, (resolvedIp >> 16) & 0xFF,
                (resolvedIp >> 8) & 0xFF, resolvedIp & 0xFF);

    auto& dns = query.question;
    dns[2] = 0x81; dns[3] = (resolvedIp != 0) ? 0x80 : 0x83; // QR=1, RA=1, NOERROR or NXDOMAIN
    dns[6] = 0; dns[7] = (resolvedIp != 0) ? 1 : 0;          // ANCOUNT
    dns[8] = dns[9] = dns[10] = dns[11] = 0;
    if (resolvedIp != 0) {
        // Answer: pointer 0xC00C, type A(1), class IN(1), TTL 300, rdlen 4, IPv4
        const uint8_t ans[16] = {
            0xC0, 0x0C, 0x00, 0x01, 0x00, 0x01,
            0x00, 0x00, 0x01, 0x2C, 0x00, 0x04,
            uint8_t(resolvedIp >> 24), uint8_t(resolvedIp >> 16),
            uint8_t(resolvedIp >> 8),  uint8_t(resolvedIp)
        };
        dns.insert(dns.end(), ans, ans + 16);
    }
    SendIpv4Udp(query.server, 53, query.port, dns.data(), dns.size());
}

void Network::PollDns(bool& queued) {
    for (auto it = pendingDns_.begin(); it != pendingDns_.end(); ) {
        if (it->result.wait_for(std::chrono::seconds(0)) != std::future_status::ready) {
            ++it;
            continue;
        }
        ReplyDns(*it, it->result.get());
        it = pendingDns_.erase(it);
        queued = true;
    }
}

} // namespace host
