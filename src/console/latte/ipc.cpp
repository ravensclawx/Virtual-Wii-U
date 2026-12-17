#include "console/latte/ipc.h"

namespace console {

uint32_t Ipc::Read32(uint32_t offset) const {
    uint32_t core = offset >> 4;
    uint32_t reg  = offset & 0xFu;
    if (reg == 0x0) return ppcMsg_[core];
    if (reg == 0x4) return ppcCtrl_[core];
    if (reg == 0x8) return armMsg_[core];
    if (reg == 0xC) return armCtrl_[core];
    return 0;
}

unsigned Ipc::Write32(uint32_t offset, uint32_t val) {
    uint32_t core = offset >> 4;
    uint32_t reg  = offset & 0xFu;
    unsigned raised = 0;
    if (reg == 0x0) { ppcMsg_[core] = val; return 0; }
    if (reg == 0x4) {
        // PPCCTRL: bits 1 (X2) & 2 (Y1) are W1C by PPC; bits 4 (IY1) & 5 (IY2) are PPC IRQ masks
        ppcCtrl_[core] &= ~(val & 0x06u);
        ppcCtrl_[core] = (ppcCtrl_[core] & ~0x30u) | (val & 0x30u);
        if (val & 0x01u) { // X1: PPC sent IPC request in ppcMsg_[core]!
            if (trace) trace(false, core, ppcMsg_[core]);
            ppcCtrl_[core] |= 0x01u;
            armCtrl_[core] |= 0x04u; // X1 pending for ARM
            if (armCtrl_[core] & 0x10u) raised |= kArmLine;
        }
        if (val & 0x08u) { // Y2: PPC acked ARM's reply!
            armCtrl_[core] |= 0x02u;
            if (armCtrl_[core] & 0x20u) raised |= kArmLine;
        }
        return raised;
    }
    if (reg == 0x8) { armMsg_[core] = val; return 0; }
    if (reg == 0xC) {
        // Bits 1 (Y2) & 2 (X1) are W1C by ARM; bits 4 (IX1) & 5 (IX2) are IRQ masks
        armCtrl_[core] &= ~(val & 0x06u);
        armCtrl_[core] = (armCtrl_[core] & ~0x30u) | (val & 0x30u);
        if (val & 0x08u) { // X2: ARM acked PPC's request!
            ppcCtrl_[core] &= ~0x01u;
            ppcCtrl_[core] |= 0x02u; // X2 ack for PPC
            if (ppcCtrl_[core] & 0x20u) raised |= kPpcLine;
        }
        if (val & 0x01u) { // Y1: ARM sent reply in armMsg_[core]!
            if (trace) trace(true, core, armMsg_[core]);
            ppcCtrl_[core] |= 0x04u; // Y1 pending for PPC
            if (ppcCtrl_[core] & 0x10u) raised |= kPpcLine;
        }
        return raised;
    }
    return 0;
}

} // namespace console
