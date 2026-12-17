// STAND-IN: recognises the idle loop of one version of Cafe OS by
// address and moves time to the next event instead of running it. To be replaced by detection that does not know
// the guest's code.
#include "console/idle.h"
#include "console/latte/latte.h"
#include "console/latte/starbuck.h"
#include "cpu/powerpc/cpu.h"

namespace console::idle {

namespace {

// A core is idle while it loops through the Cafe OS idle thread: its last exception was the
// idle kernel call (sc r0=0x2C00), and it is either still inside the kernel handling that call
// or executing the short user-mode turnaround back to the next idle call.
bool CoreSpinsIdle(espresso::EspressoCore* core) {
    if (!core->idleSyscall) return false;
    if (!(core->msr & espresso::MSR_PR)) return true;
    if (core->steps - core->idleReturnSteps < 512u) return true;
    core->idleSyscall = false; // ran past the idle turnaround -> real work
    return false;
}

inline bool InUserIdle(espresso::EspressoCore* core, uint32_t pc) {
    if (CoreSpinsIdle(core)) return true;
    if (core->idleSyscallReturn == 0x0103a7d8u) {
        return (pc >= 0x01039f10u && pc <= 0x01039f64u) ||
               (pc >= 0x0103e330u && pc <= 0x0103e370u) ||
               (pc >= 0xfff01f00u && pc <= 0xfff02100u && core->srr0 == 0x0103a7d8u);
    }
    return false;
}

}

bool StarbuckWaits(const Starbuck& cpu) {
    return cpu.AtIdleLoop();
}

Round Survey(espresso::EspressoCore* const* ppcCores, Latte& hw, bool armIdle) {
    bool allPpcUserIdle = armIdle;
    bool allPpcAnyIdle = armIdle;
    bool allPpcWaitingForArm = !armIdle;
    uint32_t minDec = hw.TimeSlavedActive() ? 4096u : 65536u;
    uint32_t busyCores = 0;
    for (uint32_t c = 0; c < 3; c++) {
        auto* core = ppcCores[c];
        if (core->halted) continue;
        uint32_t pc = core->pc;
        bool inUserIdle = InUserIdle(core, pc);
        const bool is55x = (core->idleSyscallReturn == 0x0103a7d8u);
        bool inKernelIpcWait = is55x && (pc >= 0xfff09800u && pc <= 0xfff09e00u);
        bool inKernelTimeWait = is55x && ((pc >= 0xfff1ce00u && pc <= 0xfff1d040u) ||
                                          (pc >= 0xffe80280u && pc <= 0xffe80400u) ||
                                          (pc >= 0xfff099d0u && pc <= 0xfff099f8u) ||
                                          (pc >= 0x01039980u && pc <= 0x010399c0u));
        if (!inUserIdle && !inKernelIpcWait && !inKernelTimeWait) allPpcWaitingForArm = false;
        bool anyPending = core->decPending || core->iciPending || hw.HasPpcPendingIRQ(c);
        bool irqCanWake = (core->msr & espresso::MSR_EE) != 0 && anyPending;
        if (irqCanWake) allPpcWaitingForArm = false;
        // Never skip-continue if any IRQ/DEC is pending (core needs to reach rfi!)
        if (!inUserIdle || anyPending) { allPpcUserIdle = false; busyCores++; }
        // Even with external interrupts masked, the kernel must run
        // to re-enable them before we skip to another timer deadline.
        if ((!inUserIdle && !inKernelTimeWait) || anyPending) allPpcAnyIdle = false;
        // IPC waiters also constrain the time credited during ARM bursts.
        if ((core->dec & 0x80000000u) == 0 && core->dec < minDec) {
            minDec = core->dec + 1u;
        }
    }
    return { allPpcUserIdle, allPpcAnyIdle, allPpcWaitingForArm, minDec, busyCores };
}

bool CoreWaits(espresso::EspressoCore* core, Latte& hw, uint32_t c) {
    return InUserIdle(core, core->pc) && !core->decPending && !core->iciPending && !hw.HasPpcPendingIRQ(c);
}

void AdvanceWaitingCores(espresso::EspressoCore* const* ppcCores, uint32_t jump) {
    for (uint32_t c = 0; c < 3; c++) {
        auto* core = ppcCores[c];
        if (core->halted) continue;
        core->tb += jump;
        uint32_t prevDec = core->dec;
        core->dec -= jump;
        if ((prevDec & 0x80000000u) == 0 && (core->dec & 0x80000000u) != 0) core->decPending = true;
    }
}

}
