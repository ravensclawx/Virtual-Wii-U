#pragma once
// The GamePad's Wi-Fi chip, a Broadcom BCM4319: the SDIO card in the slot of the system chip's SD host
// controller (soc/sd_host.h).
//
// STAND-IN (PHILOSOPHY.md rule 6), at the chip's SDIO interface. The real chip runs its own firmware (the WIFI
// partition of the flash), which the host loads into the chip's memory. That processor is not run: once the
// host lets it out of reset, the answers of its firmware to the control messages (SDPCM/CDC) are written by
// hand, well enough for the host's driver to bring the interface up. It scans and joins through the air
// (station.h). ASSUMPTIONS: the channel and signal answers, the scan and join-failure reports, link loss
// reported as event 16 with flags 0, the report of the network's clock (event 82) every 100 ms, and how wake
// packets are sent, reported and let through (wifi.cpp).
#include "gamepad/services.h"
#include "gamepad/station.h"
#include "soc/sdio_card.h"
#include <cstdint>
#include <memory>
#include <string>

namespace gamepad {

class Wifi {
public:
    explicit Wifi(Services& soc);
    ~Wifi();

    void Tick();
    // The chip's SDIO side.
    soc::SdioCard& Card();
    // The chip's radio side: the station on the air.
    Station& Radio();
    // The network's clock (microseconds), for the chip to report to the firmware.
    void AirTime(uint64_t t);
    // The packet filter the firmware armed for the time the system chip is off: the chip's own address and the
    // address a wake packet must come from. False: none armed.
    bool WakeFilter(uint8_t own[6], uint8_t from[6]) const;
    // Persists the armed wake filter across runs (as the chip keeps power in stand-by).
    void SetWakeMemory(const std::string& path);
    bool LoadWakeMemory(const std::string& path);

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace gamepad
