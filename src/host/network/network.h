#pragma once
#include <array>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <future>
#include <string>
#include "host/net.h"
#include <vector>

namespace host {

// STAND-IN for the radio and the home network behind the console's Wi-Fi chip. There is no 802.11:
// one made-up network ("Virtual Wii U", one access point that is also the router) takes and returns
// whole Ethernet frames. It answers ARP, DHCP, DNS and ping itself (services.cpp) and carries UDP
// and TCP to the internet over the host's sockets (nat.cpp). The one station is given 192.168.42.2;
// the router is 192.168.42.1.
class Network {
public:
    // What a scan finds: the network's name and its access point's address.
    static constexpr char kName[] = "Virtual Wii U";
    static constexpr uint8_t kAccessPointMac[6] = { 0x02, 0x00, 0x5E, 0x42, 0x00, 0x01 };

    explicit Network(const uint8_t stationMac[6]);
    void SetCustomNetwork(bool enabled) { customNetwork_ = enabled; }

    // A frame from the station (at least the 14-byte Ethernet header). Answers are collected with
    // Receive. Returns false when the frame was taken by the address service (an ARP request or a
    // DHCP message), true otherwise.
    bool Send(const uint8_t* eth, size_t len);
    // The next frame for the station, if there is one.
    bool Receive(std::vector<uint8_t>& eth);

    // Nothing outstanding: no name being looked up, no socket open.
    bool Idle() const { return pendingDns_.empty() && tcpConns_.empty() && udpSocks_.empty(); }
    // Looks at the host's sockets and the name lookups. stationBacklog is the number of frames the
    // station is still holding undelivered; TCP data is held back while it is long. Returns true
    // if frames for the station were produced.
    bool Poll(size_t stationBacklog);

private:
    static constexpr uint8_t kGatewayIp[4] = { 192, 168, 42, 1 };
    static constexpr uint8_t kStationIp[4] = { 192, 168, 42, 2 };
    static constexpr uint32_t kVirtualServerIp = 0xC0A82A0Au; // 192.168.42.10 -> host 127.0.0.1 (Virtual Nintendo Network)
    static constexpr uint16_t kVirtualHttpPort = 8080;
    static constexpr uint16_t kVirtualHttpsPort = 8443;

    // One TCP connection of the virtual router: the console's side is real TCP (sequence numbers,
    // the console's receive window, retransmission), the far side is a host socket.
    struct TcpConn {
        int fd = -1;
        bool hostReadable = true; // false: the last poll found nothing to read on fd
        uint32_t remoteIp = 0;  // host byte order
        uint16_t remotePort = 0;
        uint16_t localPort = 0;
        uint32_t guestSeq = 0;  // next sequence number expected from the console
        uint32_t sndUna = 0;    // oldest byte the console has not acknowledged (= sndBuf front)
        uint32_t sndNxt = 0;    // next sequence number to send to the console
        uint32_t guestWnd = 65535;
        std::deque<uint8_t> sndBuf; // bytes from the far side not yet acknowledged by the console
        bool connected = false;
        bool hostEof = false;   // far side closed; FIN follows the last byte
        bool finSent = false;
        bool dead = false;
        uint32_t dupAcks = 0;
        uint64_t lastProgressMs = 0;
    };
    struct UdpSock {
        int fd = -1;
        uint16_t localPort = 0;
    };
    struct DnsQuery {
        std::string name;
        uint32_t server;
        uint16_t port;
        std::vector<uint8_t> question;
        std::future<uint32_t> result;
    };

    void Emit(const std::vector<uint8_t>& eth);
    bool Ready(int fd) const;

    // services.cpp: what the network answers itself
    void AnswerArp(const uint8_t* eth);
    void AnswerDhcp(const uint8_t* eth, size_t len);
    void AnswerPing(const uint8_t* eth, const uint8_t* ip, uint8_t ihl, uint16_t ipTotalLen);
    void AskDns(const uint8_t* pay, size_t payLen, uint32_t dstIp, uint16_t srcPort);
    void ReplyDns(DnsQuery& query, uint32_t resolvedIp);
    void PollDns(bool& queued);

    // nat.cpp: UDP and TCP carried by the host's sockets
    void ForwardUdp(uint32_t dstIp, uint16_t srcPort, uint16_t dstPort, const uint8_t* pay, size_t payLen);
    void TcpFromStation(const uint8_t* ip, uint8_t ihl, uint16_t ipTotalLen, uint32_t dstIp);
    void TcpPump(TcpConn& c, bool& queued);
    void PollTcp(bool& queued);
    void PollUdp(bool& queued);
    void SendIpv4Tcp(uint32_t srcIp, uint16_t srcPort, uint16_t dstPort, uint32_t seq, uint32_t ack, uint8_t flags, const uint8_t* data, size_t dataLen);
    void SendIpv4Udp(uint32_t srcIp, uint16_t srcPort, uint16_t dstPort, const uint8_t* data, size_t dataLen);

    std::array<uint8_t, 6> stationMac_{};
    std::deque<std::vector<uint8_t>> toStation_;
    size_t stationBacklog_ = 0;

    // Host TCP/IP NAT state (virtual 192.168.42.2 <-> host sockets)
    std::vector<TcpConn> tcpConns_;
    std::vector<UdpSock> udpSocks_;
    uint32_t nextHostIsn_ = 0x10000000u;
    std::vector<DnsQuery> pendingDns_;
    std::vector<struct pollfd> pollFds_;
    bool customNetwork_ = false;
};

} // namespace host
