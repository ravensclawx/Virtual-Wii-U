#pragma once
#include <cstdint>
#include <functional>

namespace console {

// Latte's mailboxes between the Espresso cores and Starbuck (0x0D800400..0x0D80042F, seen by the Espresso at
// 0x0D000400): one set of four registers per Espresso core. Offsets, with core = offset >> 4:
//   0x0 message from the Espresso        0x4 the Espresso's control
//   0x8 message from Starbuck            0xC Starbuck's control
// Control bits, Espresso side: 0 X1 (message sent), 1 X2 (Starbuck took it; write one to clear), 2 Y1 (Starbuck
// sent one; write one to clear), 3 Y2 (taken), 4 and 5 interrupt enables for Y1 and X2. Starbuck's side mirrors
// it: 0 Y1, 1 Y2, 2 X1, 3 X2, 4 and 5 enables for X1 and Y2.
// The registers carry addresses; what is at those addresses is the software's business, not this block's.
class Ipc {
public:
    uint32_t Read32(uint32_t offset) const;
    enum : unsigned {
        kArmLine = 1,   // the core's line to Starbuck: LT_INTSR_ALLX_ARM_1 bit 31 - 2 * core
        kPpcLine = 2,   // the core's line to the Espresso: its LT_INTSR bit 30 - 2 * core
    };
    // Returns the k... flags above, for the core the offset belongs to.
    unsigned Write32(uint32_t offset, uint32_t val);

    // The lines are levels: up while a message or an acknowledgement is flagged and enabled.
    bool ArmLine(uint32_t core) const {
        return ((armCtrl_[core] & 0x04u) && (armCtrl_[core] & 0x10u)) || ((armCtrl_[core] & 0x02u) && (armCtrl_[core] & 0x20u));
    }
    bool PpcLine(uint32_t core) const {
        return ((ppcCtrl_[core] & 0x04u) && (ppcCtrl_[core] & 0x10u)) || ((ppcCtrl_[core] & 0x02u) && (ppcCtrl_[core] & 0x20u));
    }
    uint32_t PpcMessage(uint32_t core) const { return ppcMsg_[core]; }

    // Debug only (latte/ipc_trace.h): called when a message is sent, before the flags change. `fromArm` tells
    // the direction, `msg` is the mailbox register's value.
    std::function<void(bool fromArm, uint32_t core, uint32_t msg)> trace;

private:
    uint32_t ppcMsg_[3] = {};
    uint32_t ppcCtrl_[3] = {};
    uint32_t armMsg_[3] = {};
    uint32_t armCtrl_[3] = {};
};

} // namespace console
