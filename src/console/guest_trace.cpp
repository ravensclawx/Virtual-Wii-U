// debug only: prints when the guest reaches known addresses of one system version; changes nothing
#include "console/guest_trace.h"
#include "cpu/powerpc/cpu.h"
#include <algorithm>
#include <cstdio>
#include <string>

namespace console {

void GuestTrace(espresso::EspressoCore* core, uint32_t c) {
    struct ProbeGuard {
        espresso::EspressoCore* c; bool prev;
        explicit ProbeGuard(espresso::EspressoCore* core) : c(core), prev(core->probeOnly) { c->probeOnly = true; }
        ~ProbeGuard() { c->probeOnly = prev; }
    } guard(core);
    const uint32_t ppcPc = core->pc;
    if (ppcPc == 0x01030e68u) {
        std::printf("[OSPANIC] LR=0x%08x r28=0x%08x r29=0x%08x r30=0x%08x r31=0x%08x\n",
                    core->lr, core->gpr[28], core->gpr[29], core->gpr[30], core->gpr[31]);
        std::fflush(stdout);
    } else if (ppcPc == 0xfff0b0e0u) {
        uint32_t len = std::min<uint32_t>(core->gpr[4], 512u);
        std::string msg;
        msg.reserve(len);
        for (uint32_t k = 0; k < len; k++) {
            uint8_t ch = 0;
            if (!core->Read8(core->gpr[3] + k, ch) || ch == 0) break;
            msg.push_back(char(ch));
        }
        if (!msg.empty()) {
            std::printf("[COS%u] %s", c, msg.c_str());
            if (msg.back() != '\n') std::putchar('\n');
            std::fflush(stdout);
        }
    } else if (ppcPc == 0xfff0f160u) {
        std::string pmsg;
        for (uint32_t k = 0; k < 256; k++) {
            uint8_t ch = 0;
            if (!core->Read8(core->gpr[4] + k, ch) || ch == 0) break;
            pmsg.push_back((ch >= 32 && ch < 127) ? char(ch) : ' ');
        }
        std::printf("[PPC%u-KIPANIC] code=0x%08x msg=\"%s\" SRR0=0x%08x SRR1=0x%08x\n",
                    c, core->gpr[3], pmsg.c_str(), core->srr0, core->srr1);
        std::fflush(stdout);
    } else if (ppcPc == 0x0100d47cu) {
        std::string name;
        for (uint32_t k = 0; k < 64; k++) {
            uint8_t ch = 0;
            if (!core->Read8(core->gpr[3] + k, ch) || ch == 0) break;
            name.push_back((ch >= 32 && ch < 127) ? char(ch) : '?');
        }
        std::printf("[LOADER] BounceLoad(\"%s\")\n", name.c_str());
        std::fflush(stdout);
    } else {
        std::printf("[OSDRIVER] Core %u %s -> fn=0x%08x handle=0x%08x\n",
                    c, (ppcPc == 0x01025938u) ? "OnInit" : "OnAcquireFG",
                    core->ctr, core->gpr[3]);
        std::fflush(stdout);
    }
}

}
