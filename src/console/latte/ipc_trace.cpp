#include "debug/switches.h"
#include "console/latte/ipc_trace.h"
#include "console/memory.h"
#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>

// DEBUG ONLY: reads guest memory, changes nothing. See the header.

namespace console {

IpcTrace::IpcTrace(Bus& bus)
    : bus_(bus), usbTrace_(debug::Value("usb.trace") != nullptr || debug::Value("relaunch.trace") != nullptr) {}

bool IpcTrace::Request(uint32_t core, uint32_t m) {
    bool relaunch = false;
    uint32_t cmd = bus_.Read32(m);
    uint32_t hnd = bus_.Read32(m + 8);
    uint32_t req = bus_.Read32(m + 0x24);
    if (cmd == 1u) {
        const uint8_t* p = bus_.GetPhysPtr(req, 64u);
        char pbuf[65]{};
        if (p) { for (int k = 0; k < 64 && p[k]; k++) pbuf[k] = (p[k] >= 32 && p[k] < 127) ? char(p[k]) : '?'; }
        std::printf("[HW-IPC] PPC%u -> ARM msg=0x%08x OPEN \"%s\"\n", core, m, pbuf);
    } else {
        std::printf("[HW-IPC] PPC%u -> ARM msg=0x%08x cmd=%u h=0x%x req=0x%x\n", core, m, cmd, hnd, req);
        if (cmd == 6u && req == 0x50u && debug::Value("relaunch.trace")) relaunch = true;
    }
    return relaunch;
}

void IpcTrace::Reply(uint32_t core, uint32_t replyPhys) {
    uint32_t cmd = bus_.Read32(replyPhys);
    int32_t  res = int32_t(bus_.Read32(replyPhys + 4));
    uint32_t hnd = bus_.Read32(replyPhys + 8);
    // Track /dev/ccr_hid handle when opened by vpadbase.rpl
    if (cmd == 1u && res > 0) {
        uint32_t pathAddr = bus_.Read32(replyPhys + 0x24u);
        if (const uint8_t* p = bus_.GetPhysPtr(pathAddr, 16u)) {
            if (std::memcmp(p, "/dev/ccr_cdc", 12) == 0) ccrCdcHandle_[ccrCdcN_++ & 3u] = uint32_t(res);
            if (std::memcmp(p, "/dev/ccr_hid", 12) == 0) {
                ccrHidHandle_ = uint32_t(res);
                std::printf("[VPAD-HID] GamePad input device opened (handle 0x%x)\n", ccrHidHandle_);
            }
        }
    } else if (cmd == 7u && usbTrace_ && (hnd == ccrCdcHandle_[0] || hnd == ccrCdcHandle_[1] || hnd == ccrCdcHandle_[2] || hnd == ccrCdcHandle_[3])) {
        const uint32_t nIn = bus_.Read32(replyPhys + 0x28u), nOut = bus_.Read32(replyPhys + 0x2Cu), vec = bus_.Read32(replyPhys + 0x30u);
        std::printf("[CCR-CDC] request %#x -> result %d (%#x); in:", bus_.Read32(replyPhys + 0x24u), res, uint32_t(res));
        for (uint32_t k = 0; k < nIn + nOut && k < 8u; k++)
            std::printf("%s %u", k == nIn ? "  out:" : "", bus_.Read32(vec + k * 12u + 4u));
        if (nIn) if (const uint8_t* q = bus_.GetPhysPtr(bus_.Read32(vec), 32u)) { std::printf("  head:"); for (int k = 0; k < 24; k++) std::printf(" %02x", q[k]); }
        std::printf("\n");
    } else if ((cmd == 6u || cmd == 7u) && ccrHidHandle_ != 0 && hnd == ccrHidHandle_ && debug::Value("usb.trace")) {
        static uint32_t n = 0; // what the real driver answered (the old reply-patching shortcut is gone)
        if (n++ < 12u) std::printf("[VPAD-HID] driver reply to GamePad input request: cmd %u result %d\n", cmd, res);
    }
    std::printf("[HW-IPC] ARM -> PPC%u reply=0x%08x res=%d (0x%08x)\n",
                core, replyPhys, res, uint32_t(res));
}

void IpcTrace::SystemThreads(const Translate& armTranslate) {
    // The system is tearing itself down with the main processor still in reset (the path a
    // panic takes): list what the system-software threads were doing.
    const uint32_t cur = bus_.Read32(0x08173BA0u);
    const uint32_t base = cur - bus_.Read32(cur + 0x58u) * 0xC8u;
    std::printf("[THREADS] current tid %u pid %u\n", bus_.Read32(cur + 0x58u), bus_.Read32(cur + 0x54u));
    if (armTranslate && bus_.Read32(cur + 0x54u) == 1u) {
        // The title manager's table of drivers it suspends and resumes (0x58 bytes each).
        auto rv = [&](uint32_t va) -> uint32_t { uint32_t pa = 0; return armTranslate(va, pa) ? bus_.Read32(pa) : 0xDEADDEADu; };
        const uint32_t count = rv(0x05072f38u);
        std::printf("[PM] %u drivers; transition %08x -> %08x (%08x)\n", count, rv(0x0508775cu), rv(0x05087760u), rv(0x05087764u));
        for (uint32_t i = 0; i < count && i < 96u; i++) {
            const uint32_t e = 0x050711a8u + i * 0x58u, np = rv(e);
            char name[40] = {};
            for (int k = 0; k < 39; k++) { uint32_t pa = 0; if (!armTranslate(np + uint32_t(k), pa)) break; name[k] = char(bus_.Read8(pa)); if (!name[k]) break; }
            std::printf("[PM] %2u %-24s", i, name);
            for (uint32_t k = 4; k < 0x30u; k += 4) std::printf(" %08x", rv(e + k));
            std::printf("\n");
        }
    }
    auto dump = [&](const char* what, uint32_t t, uint32_t at, uint32_t n) {
        std::printf("[THREADS] tid %u %s @%08x:", t, what, at);
        if (at >= 0x08000000u && at < 0x30000000u) for (uint32_t k = 0; k < n; k += 4) std::printf(" %08x", bus_.Read32(at + k));
        std::printf("\n");
    };
    for (uint32_t t = 0; t < 180u; t++) {
        const uint32_t th = base + t * 0xC8u, state = bus_.Read32(th + 0x50u);
        if (state == 0u || bus_.Read32(th + 0x58u) != t) continue;
        const uint32_t pid = bus_.Read32(th + 0x54u), lr = bus_.Read32(th + 0x3Cu);
        if (pid != 1u && lr == 0x08123f6cu) continue;   // idle server threads of other processes
        std::printf("[THREADS] tid %3u pid %2u state %u prio %3u pc %08x lr %08x sp %08x r0 %08x r1 %08x r2 %08x queue %08x\n", t, pid, state,
                    bus_.Read32(th + 0x4Cu), bus_.Read32(th + 0x40u), lr, bus_.Read32(th + 0x38u), bus_.Read32(th + 0x04u),
                    bus_.Read32(th + 0x08u), bus_.Read32(th + 0x0Cu), bus_.Read32(th + 0x68u));
        if (pid == 1u && armTranslate) {
            // Likely code addresses on this thread's own stack (its call chain, innermost first).
            auto rv = [&](uint32_t va) -> uint32_t { uint32_t pa = 0; return armTranslate(va, pa) ? bus_.Read32(pa) : 0u; };
            const uint32_t ksp = bus_.Read32(th + 0x38u);
            uint32_t usp = 0;
            for (uint32_t k = 0; k < 0x40u; k += 4) { const uint32_t w = bus_.Read32(ksp + k); if (w >= 0x05070000u && w < 0x05100000u && (w & 3u) == 0u) usp = w; }
            std::printf("[CHAIN] tid %u user stack %08x:", t, usp);
            std::printf(" rec[");
            for (uint32_t k = 0; k < 0xC8u; k += 4) { const uint32_t w = rv(th + k); if ((w >= 0x05000000u && w < 0x05060000u) || (w >= 0x05100000u && w < 0x05120000u)) std::printf(" +%x:%08x", k, w); }
            std::printf(" ]");
            for (uint32_t k = 0; usp && k < 0x300u; k += 4) {
                const uint32_t w = rv(usp + k);
                if ((w >= 0x05000000u && w < 0x05060000u) || (w >= 0x05100000u && w < 0x05120000u)) std::printf(" %08x", w);
            }
            std::printf("\n");
        }
        if (pid == 1u || lr != 0x08123f6cu) {
            dump("record", t, th, 0xC8u);
            dump("stack", t, bus_.Read32(th + 0x38u), 0xC0u);
            if (lr != 0x08123f6cu) dump("waiting on", t, bus_.Read32(th + 0x04u), 0x60u);
        }
    }
}

void IpcTrace::EspressoResetAsserted(uint32_t m) {
    std::printf("[LATTE] *** ESPRESSO RESET ASSERTED — dumping PPC1 IPC msg 0x%08x & COS log @ 0x1B000000 ***\n", m);
    uint32_t reqId = bus_.Read32(m + 0x24);
    uint32_t inPtr = bus_.Read32(m + 0x28);
    uint32_t inLen = bus_.Read32(m + 0x2C);
    std::printf("  IPC[0x%08x]: cmd=%u handle=0x%08x req=0x%x inPtr=0x%08x inLen=0x%x\n",
                m, bus_.Read32(m), bus_.Read32(m+8), reqId, inPtr, inLen);
    if (inPtr >= 0x00001000u && inPtr < 0x90000000u && inLen > 0) {
        std::string s;
        for (uint32_t k = 0; k < std::min<uint32_t>(inLen, 512u); k++) {
            uint8_t c = bus_.Read8(inPtr + k);
            if (c >= 32 && c < 127) s.push_back(char(c));
            else if (c == '\n') s.push_back('\n');
            else if (c == 0) s.push_back(' ');
        }
        std::printf("  IPC inBuf @ 0x%08x: \"%s\"\n", inPtr, s.c_str());
    }
}

} // namespace console
