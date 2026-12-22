// STAND-IN (PHILOSOPHY.md rule 6, 'Waiting without running'): recognises Cafe OS's idle kernel call
// (sc r0=0x2C00) and IOSU's idle loop instruction sequence across OS versions, and moves time to the
// next event instead of spinning. To be replaced by detection that does not know the guest's code.
//
// (Starbuck's idle loop is discovered dynamically by signature in Starbuck::IdlePc(). The Espresso side
// rests on espresso::kIdleSyscallNum and EspressoCore::idleSyscall in cpu/powerpc.)
//
// What a replacement has to deal with, as measured on 2026-12-13:
// - Neither system tells the hardware that it waits. IOSU never uses the ARM core's wait-for-interrupt; Cafe OS
//   never sets the Espresso's power-saving bit (MSR[POW]) and leaves the doze and nap bits of HID0 clear.
// - IOSU's idle thread is not a small loop. Each turn it masks interrupts, adds one to a count in memory
//   (0x08173AF0 in this version), unmasks them, and goes through the kernel's scheduler by a system call: some
//   hundreds of instructions and one exception a turn.
// - Tried and not kept: taking the processor to wait when a turn of at most 96 instructions brings it back to the
//   same address with every register and its status unchanged, no exception taken and no device touched. It
//   found IOSU's loop a handful of times in a minute (the count is left in a scratch register, and the turn is
//   longer and takes an exception), so Starbuck ran its idle thread for real and the console fell to 70-90% speed.
// A detector that works would have to follow what the loop's own writes can reach (a count that is only stored
// again cannot lead out of the loop) and do so across the kernel's scheduler; that is not built.
#pragma once
#include <cstdint>

namespace espresso { class EspressoCore; }

namespace console {

class Starbuck;
class Latte;

namespace idle {

// Starbuck stands at the wait in its system software's idle loop.
bool StarbuckWaits(const Starbuck& cpu);

// What the three Espresso cores are doing at the start of a scheduling round.
struct Round {
    bool allUserIdle;             // Starbuck and every core idle in the idle thread, nothing pending
    bool allAnyIdle;              // the same, counting the kernel's timed waits: time may skip to the next event
    bool allWaitingForStarbuck;   // Starbuck has work and every core is idle or waiting in the kernel
    uint32_t minDec;              // timebase ticks to the nearest decrementer, capped
    uint32_t busyCores;
};
Round Survey(espresso::EspressoCore* const* cores, Latte& hw, bool starbuckIdle);

// The core sits in the idle thread with nothing pending: it gets a short slice and the time of a full one.
bool CoreWaits(espresso::EspressoCore* core, Latte& hw, uint32_t c);

// Moves the timebase and decrementer of every running core `jump` ticks on.
void AdvanceWaitingCores(espresso::EspressoCore* const* cores, uint32_t jump);

}
}
