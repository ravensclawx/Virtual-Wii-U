#pragma once
// ---------------------------------------------------------------------------------------------------------
// STAND-IN: the DRH's Wi-Fi chip, seen from its SDIO interface. No radio, and the program the firmware uploads
// into it is stored but not run; this code answers the control messages that program would answer.
//
// What the firmware's own data says about the chip: card id 0xA8E5 (43237), device id 0x4355, two antenna
// chains (settings text in the update file). What is NOT known and is made up here, chosen only so that the
// firmware's bus driver accepts it: the chip word, the order and revisions of the cores, the amount of RAM,
// the card information tuples.
// ---------------------------------------------------------------------------------------------------------
#include "soc/sdio_card.h"
#include <cstddef>
#include <cstdint>
#include <deque>
#include <map>
#include <string>
#include <unordered_map>
#include <vector>

namespace console {

struct DrhWifi : soc::SdioCard {
    std::unordered_map<uint32_t, uint8_t> f0, f1;   // function 0 / function 1 byte registers
    std::unordered_map<uint32_t, uint32_t> bp;      // backplane words written by the host
    std::vector<uint8_t> ram = std::vector<uint8_t>(0xC0000, 0);  // 768 KiB (made up; the upload fits)
    std::deque<std::vector<uint8_t>> rx;            // frames waiting for the host on function 2
    // An answer becomes visible this long after the request (108 MHz periods). The firmware arms the card
    // interrupt before its handler is ready to use it, so an instant answer leaves the interrupt asserted with
    // nobody to take it. The real chip's latency is not known; 1 ms is made up.
    static constexpr uint64_t kAnswerDelay = 108000;
    const uint64_t* clock = nullptr;
    uint64_t rxReadyAt = 0;
    size_t rxPos = 0;
    uint8_t txSeq = 0;
    uint64_t messages = 0;
    bool trace = false;
    // What the firmware has configured. A station model (the GamePad's side) will read these.
    std::map<std::string, std::vector<uint8_t>> vars;
    std::string ssid, key;
    std::vector<std::vector<uint8_t>> elements;   // "vndr_ie"
    bool apMode = false, up = false;
    uint32_t wsec = 0, wpaAuth = 0;
    const uint8_t mac[6] = { 0x00, 0x90, 0x4C, 0x51, 0xA8, 0xE5 };   // "macaddr" in the settings text inside the firmware

    // ---- The air (STAND-IN for the radio) ----
    // There is no radio. This chip is the access point's end of the air (air/air.h); the GamePad's Wi-Fi chip model
    // is the station's end. What crosses is what would cross the air, one level up: who is there, joining with
    // the network's name and key, and whole Ethernet frames. Encryption and the 802.11 exchange are left out;
    // the key is compared, as the chip's own authenticator would end up doing.
    struct Station { uint8_t mac[6]; };
    std::vector<Station> stations;
    uint64_t airFrames = 0, airFromStations = 0;
    uint64_t tsfNext = 0; uint32_t tsfCount = 0;
    uint64_t wakeDoneAt = 0; uint8_t wakeTo[6] = {};     // the report that a wake packet has gone out
    uint64_t hostFrames = 0, airSound = 0;
    uint8_t lastHostSeq = 0, windowEnd = 64;     // the host's last sequence number, and the window's end last told to it

    DrhWifi();

    // ---- The card, as the SD host controller uses it (soc/sdio_card.h) ----
    uint8_t Direct(bool write, uint32_t fn, uint32_t addr, uint8_t data) override;
    void Read(uint32_t fn, uint32_t addr, bool incr, uint8_t* out, uint32_t n) override;
    void Write(uint32_t fn, uint32_t addr, bool incr, const uint8_t* in, uint32_t n) override;
    bool Interrupt() const override { return IrqToHost(); }

    // ---- Time (the chip's clock, `clock`) ----
    bool IrqToHost() const { return !rx.empty() && *clock >= rxReadyAt; }
    uint64_t NextEvent() const { return (!rx.empty() && *clock < rxReadyAt) ? rxReadyAt : ~0ull; }
    void TimeTick();         // the network's clock: call as the chip's clock advances
    void AirPoll();          // takes what the stations have sent
    // The chip loses power or is reset: its radio stops, and the stations on its network lose it.
    void PowerOff();

    void ToHost(uint8_t channel, const std::vector<uint8_t>& body);
    void Event(uint32_t number, const uint8_t* sta, const uint8_t* data = nullptr, size_t dataLen = 0);
    void Leave(const uint8_t* sta);
    void ToAir(const uint8_t* e, size_t n);
    uint32_t BpFixed(uint32_t a, bool& known) const;
    uint32_t BpRead(uint32_t a);
    void BpWrite(uint32_t a, uint32_t v);
    uint32_t Window() const;
    void HostFrame(const uint8_t* d, uint32_t n);
};

// What the module keeps without the console's power (wifi.cpp).
struct DrhWifiMemory {
    std::vector<uint8_t> wakeKey;      // the "wsec_key" setting as the firmware gave it; empty: none
    std::string path;
    void Load(const std::string& file);
    void Save() const;
};
DrhWifiMemory& ModuleMemory();
// The module while the console is off (wifi.cpp). True: a wake packet for it came in.
bool DrhWifiStandbyPoll();

} // namespace console
