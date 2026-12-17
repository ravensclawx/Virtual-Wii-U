#pragma once
#include <cstdint>
#include <functional>

namespace console {

class Bus;

// DEBUG ONLY: reads guest memory, changes nothing.
//
// Everything here knows the layout of Nintendo's software (IOSU's message records, its thread table, the title
// manager's driver table) and exists only to print what the software is doing. No chip model depends on it: the
// mailbox block (latte/ipc.h) calls it through its one trace hook, and Latte calls it when the Espresso's
// reset line changes. Removing this file changes the log and nothing else.
class IpcTrace {
public:
    explicit IpcTrace(Bus& bus);

    // An Espresso core sent the message record at `msg` to Starbuck. Returns true if it is the request that
    // begins a title switch and relaunch.trace is set (the caller then turns its late traces on).
    bool Request(uint32_t core, uint32_t msg);
    // Starbuck sent the reply record at `msg` to an Espresso core.
    void Reply(uint32_t core, uint32_t msg);

    using Translate = std::function<bool(uint32_t, uint32_t&)>; // virtual -> physical in the ARM's address space
    // The system is tearing itself down with the main processor still in reset: what its threads were doing.
    void SystemThreads(const Translate& armTranslate);
    // The Espresso's reset was asserted: the last message core 1 sent.
    void EspressoResetAsserted(uint32_t msg);

private:
    Bus& bus_;
    uint32_t ccrHidHandle_ = 0;
    uint32_t ccrCdcHandle_[4] = {}, ccrCdcN_ = 0;
    bool usbTrace_ = false;
};

} // namespace console
