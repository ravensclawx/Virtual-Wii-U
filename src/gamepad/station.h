#pragma once
// The GamePad's Wi-Fi chip as a station on the air: the radio link to the console's GamePad host chip, in place
// of a radio (../air/air.h says what crosses and what is left out). The other end is the Wi-Fi chip model inside
// the host chip (src/console/drh).
#include <cstdint>
#include <memory>

namespace gamepad {

class Station {
public:
    // The network found by a scan.
    struct Network { uint8_t bssid[6]; char ssid[33]; int ssid_len; uint32_t wsec, wpa; uint8_t ie[512]; int ie_len; };
    // The Wi-Fi chip behind the station.
    struct Chip {
        virtual ~Chip() = default;
        virtual void FrameIn(const uint8_t* eth, int len) = 0;     // an Ethernet frame from the network
        virtual void LinkLost() = 0;                               // the network is gone
        virtual int Room() const = 0;                              // frames the chip can still take
    };

    explicit Station(Chip& chip);
    ~Station();

    bool Scan(Network& net);
    int Join(const uint8_t mac[6], const char* ssid, int ssidLen, const uint8_t* key, int keyLen);   // 0, or why not
    void Send(const uint8_t* eth, int len);
    void Leave();                                // the chip leaves the network it joined
    // A wake packet for the chip with address `to`, which listens while its device is off.
    void Wake(const uint8_t from[6], const uint8_t to[6], const uint8_t* contents, int len);
    void Poll();
    void Horizon(uint64_t t);                    // Poll reads no further than the first clock message after t
    bool Time(uint64_t& t, double& hostUs) const;   // the network's clock as last heard, and the host time then

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace gamepad
