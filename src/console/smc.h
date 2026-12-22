#pragma once
#include <cstdint>

namespace console {

// The power controller (SMC): the small microcontroller that keeps running while the console is off. It owns the
// front buttons and lamps, counts the standby timer, and remembers why the console was switched on. IOSU talks
// to it over I2C (latte/i2c.h), one register a byte.
//
// Registers, by the names IOSU's board-support tables give them: 0x30 TimerCounter (3 bytes), 0x40
// ProgramRevision, 0x41 SystemEventFlag, 0x44 NotificationLED, 0x45 PowerFailureState, 0x60 LAPSSetting, 0x61
// SystemError (8 bytes); single-byte commands at lower numbers (lamps, reset pulses, disc drive power).
//
// STAND-IN (PHILOSOPHY.md rule 6): the chip's own program is not run. What is written is stored and read back,
// and kept while the console is off (Kept), as the chip keeps its power then. One thing is acted on, the
// stand-by timer: the system software writes TimerCounter as it shuts down (0x80 with the top bits of a number
// of seconds, then its middle and low byte: 15 after an ordinary shutdown, 3600 after a stay in its ECO mode),
// and the console comes on again that long after its power went, the boot chain telling the system software
// that the SMC's timer did it. ASSUMPTIONS: that reading of the three bytes; that the count starts when the
// power goes; that a console switched on by something else forgets the timer.
//
// Events while the console runs: the chip sets a bit in SystemEventFlag (0x40 POWER, 0x20 EJECT, 0x10 disc,
// 0x08 timer, 0x04 Bluetooth, 0x02 and 0x01 the two wake lines) and pulls its interrupt line, which reaches the
// system software as the clock chip's "RTCSysInt" pin (Latte's pin 0). MCP's handler (0x05028508) runs when
// that pin is low and reads SystemEventFlag and PowerFailureState; it writes neither.
// ASSUMPTIONS: the line is low while any event bit is set, and reading SystemEventFlag clears the bits (nothing
// else in the handler could). Only the POWER button is given to it here.
//
// The lamps. IOSU's board-support table (0xe6044364 on) names three "indicators" and gives each three command
// bytes, for the values 0, 1 and 2 it can be set to; a command is one byte written with nothing after it:
//     ONIndicator   0x12  0x10  0x13        CCIndicator   0x14  0x15  0x16        OFFIndicator  0x10  0x1e  0x1f
// and one register, 0x44 NotificationLED. What is kept here is the last such command and that register
// (Lamps). The table names no lamp for the disc slot (only ODDPower, 0x00 and 0x01, and EjectRequest, 0x02),
// so none is kept.
// ASSUMPTIONS, the table giving names and numbers but no meanings: the values are off, on and pulsing; the
// three indicators are the one POWER lamp's three colours, blue for ON, orange for CC and red for OFF (as the
// lamp of a real console is seen to be: blue running, red off, orange off with something still to do); a
// command to light one colour replaces the other (OFFIndicator's value 0 is ONIndicator's "on"); "off" for a
// colour that is not lit changes nothing. The bits of NotificationLED are not decoded.
// Seen in a run: nothing at an ordinary start; 0x15 at a start by the stand-by timer (the stay in which the
// system software looks for updates, when a real console's lamp is orange); 0x12 before every power-off.
// The chip's own doing with the lamp, its program not being run, is two more ASSUMPTIONS from how a real
// console's lamp is seen to behave: blue from the moment the chip switches the console on for a person (after a
// start by its timer it is left as it was, until the system software's command), and while the console is off,
// orange if the stand-by timer is armed (Standby Functions enabled) and red otherwise. What it shows after a
// power failure, and anything it blinks by itself, is NOT MODELLED.
struct Lamps {
    enum class Colour : uint8_t { Unset, Off, Blue, Orange, Red };   // Unset: no command yet since the emulator started
    Colour power = Colour::Unset;
    bool pulsing = false;
    uint8_t notification = 0;       // register 0x44 as last written
    bool operator==(const Lamps& o) const { return power == o.power && pulsing == o.pulsing && notification == o.notification; }
};
// The lamps as they are now, for the front end; from any thread.
Lamps TheLamps();

class Smc {
public:
    // A command: one byte written with nothing after it (the lamps; the rest is not acted on).
    void Command(uint8_t command);
    uint8_t Read(uint8_t reg);
    void Write(uint8_t reg, uint8_t value);

    // The chip reports an event (SystemEventFlag bits).
    void Event(uint8_t bits) { kept.regs[0x41] |= bits; }
    // Its interrupt line: true while it is pulled low.
    bool Line() const { return kept.regs[0x41] != 0; }

    struct Kept { uint8_t regs[256] = {}; Lamps lamps; };
    Kept kept;

    // The console's power comes on (`byTimer`: by the stand-by timer) or goes off: what the chip itself does
    // with the POWER lamp then (assumptions: see above).
    static void PowerCameOn(Kept& k, bool byTimer);
    static void PowerWentOff(Kept& k);

    // The stand-by timer: seconds until the console is to come on by itself; 0: not set.
    static uint32_t StandbyTimer(const Kept& k) { return (k.regs[0x30] & 0x80u) ? uint32_t(k.regs[0x30] & 0x7Fu) << 16 | uint32_t(k.regs[0x31]) << 8 | k.regs[0x32] : 0u; }
    static void ClearStandbyTimer(Kept& k) { k.regs[0x30] = k.regs[0x31] = k.regs[0x32] = 0; }
};

} // namespace console
