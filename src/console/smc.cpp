#include "console/smc.h"
#include "debug/switches.h"
#include <atomic>
#include <cstdio>

namespace console {

namespace {
std::atomic<uint32_t> g_lamps{0};   // power colour, pulsing, notification: a byte each
void Show(const Lamps& l) { g_lamps.store(uint32_t(l.power) | uint32_t(l.pulsing) << 8 | uint32_t(l.notification) << 16); }
}

Lamps TheLamps() {
    const uint32_t v = g_lamps.load(std::memory_order_relaxed);
    Lamps l; l.power = Lamps::Colour(v & 0xFFu); l.pulsing = (v >> 8 & 1u) != 0; l.notification = uint8_t(v >> 16);
    return l;
}

void Smc::PowerCameOn(Kept& k, bool byTimer) {
    if (!byTimer) { k.lamps.power = Lamps::Colour::Blue; k.lamps.pulsing = false; }
    Show(k.lamps);
}
void Smc::PowerWentOff(Kept& k) {
    k.lamps.power = StandbyTimer(k) ? Lamps::Colour::Orange : Lamps::Colour::Red;
    k.lamps.pulsing = false;
    Show(k.lamps);
}

// (smc.h says where the numbers are from and what is assumed about them.)
void Smc::Command(uint8_t command) {
    static const bool trace = debug::Value("smc.trace") != nullptr;
    if (trace) std::printf("[SMC] command %02x\n", command);
    Lamps& l = kept.lamps;
    using C = Lamps::Colour;
    switch (command) {
    case 0x10: l.power = C::Blue; l.pulsing = false; break;
    case 0x13: l.power = C::Blue; l.pulsing = true; break;
    case 0x12: if (l.power == C::Blue || l.power == C::Unset) { l.power = C::Off; l.pulsing = false; } break;
    case 0x15: l.power = C::Orange; l.pulsing = false; break;
    case 0x16: l.power = C::Orange; l.pulsing = true; break;
    case 0x14: if (l.power == C::Orange || l.power == C::Unset) { l.power = C::Off; l.pulsing = false; } break;
    case 0x1E: l.power = C::Red; l.pulsing = false; break;
    case 0x1F: l.power = C::Red; l.pulsing = true; break;
    default: return;
    }
    Show(l);
}

uint8_t Smc::Read(uint8_t reg) {
    static const bool trace = debug::Value("smc.trace") != nullptr;
    const uint8_t value = kept.regs[reg];
    if (reg == 0x41) kept.regs[reg] = 0;        // (read clears: smc.h)
    if (trace) std::printf("[SMC] %02x -> %02x\n", reg, value);
    return value;
}

void Smc::Write(uint8_t reg, uint8_t value) {
    static const bool trace = debug::Value("smc.trace") != nullptr;
    if (trace) std::printf("[SMC] %02x <- %02x\n", reg, value);
    kept.regs[reg] = value;
    if (reg == 0x44) { kept.lamps.notification = value; Show(kept.lamps); }
}

} // namespace console
