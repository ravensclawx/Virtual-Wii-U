#include "debug/switches.h"
#include "console/latte/starbuck.h"
#include "console/memory.h"
#include "console/latte/latte.h"
#include "cpu/arm926/jit.h"
#include <cstdio>
#include <cstdlib>
#include <vector>

namespace console {

namespace starbuck_detail {
uint8_t* BusPort::GetPhysPtr(uint32_t addr, uint32_t len) { return board_.GetPhysPtr(addr, len); }
uint8_t BusPort::Read8(uint32_t addr) { return board_.Read8(addr); }
uint16_t BusPort::Read16(uint32_t addr) { return board_.Read16(addr); }
uint32_t BusPort::Read32(uint32_t addr) { return board_.Read32(addr); }
void BusPort::Write8(uint32_t addr, uint8_t value) { board_.Write8(addr, value); }
void BusPort::Write16(uint32_t addr, uint16_t value) { board_.Write16(addr, value); }
void BusPort::Write32(uint32_t addr, uint32_t value) { board_.Write32(addr, value); }
bool BusPort::IrqLine() { return board_.HW().HasPendingIRQ(); }
// Wait for interrupt: time moves to the Latte timer's next alarm and the core goes on.
bool BusPort::WaitForInterrupt() { board_.HW().FastForwardToAlarm(); return true; }
void BusPort::InstructionCacheInvalidated() { armjit::FlushAll("guest invalidated its instruction cache"); }
} // namespace starbuck_detail

namespace {

// Debug only, and tied to one IOSU version (the kernel's current-thread pointer at 0x08173BA0, a thread's
// process id at +0x54 and thread id at +0x58).
// arm.syscalls=<pid,pid,...> prints the system calls of those IOSU processes; arm.syscalls.late holds that back
// until a title relaunch is armed. arm.syslog=1 prints the text every IOSU process writes to its log device
// (system call 0x36 with a printable buffer).
struct SyscallTrace {
    uint32_t mask = 0; bool late = false, syslog = false;
    Bus* bus = nullptr;
};
SyscallTrace g_trace;

void OnUndefined(void*, cpu::Arm926& c, uint32_t ins) {
    if ((ins & 0xFFF000FFu) != 0xE7F000F0u || (c.cpsr & cpu::CPSR_T)) return;
    Bus& bus = *g_trace.bus;
    const uint32_t* r = c.r.data();
    if (g_trace.syslog && ((ins >> 8) & 0xFFu) == 0x36u && r[2] > 0 && r[2] < 512u) {
        char text[513];
        uint32_t n = 0;
        bool printable = true;
        for (; n < r[2]; n++) {
            uint32_t pa = 0;
            if (!c.Probe(r[1] + n, pa)) { printable = false; break; }
            const uint8_t ch = bus.Read8(pa);
            if (ch == 0) break;
            if ((ch < 0x20 && ch != '\n' && ch != '\r' && ch != '\t') || ch > 0x7E) { printable = false; break; }
            text[n] = char(ch);
        }
        while (n && (text[n - 1] == '\n' || text[n - 1] == '\r')) n--;
        text[n] = 0;
        if (printable && n > 3) {
            const uint32_t cur = bus.Read32(0x08173BA0u);
            std::printf("[SYSLOG pid %u] %s\n", bus.Read32(cur + 0x54u), text);
        }
    }
    if (g_trace.mask && (!g_trace.late || bus.HW().relaunchArmed)) {
        const uint32_t cur = bus.Read32(0x08173BA0u);
        const uint32_t pid = bus.Read32(cur + 0x54u), tid = bus.Read32(cur + 0x58u);
        const uint32_t scn = (ins >> 8) & 0xFFu;
        if (pid < 32 && (g_trace.mask & (1u << pid)) && scn != 0x58u && scn != 0x59u)
            std::printf("[SC] tid=%u pid=%u sc=0x%02x pc=%08x lr=%08x r0=%08x r1=%08x r2=%08x r3=%08x\n",
                        tid, pid, scn, r[15] - 4, r[14], r[0], r[1], r[2], r[3]);
    }
}

// Debug only: arm.watch=hex,hex,... prints each arrival at those addresses.
const std::vector<uint32_t>& WatchedPcs() {
    static const std::vector<uint32_t> s_watch = [] {
        std::vector<uint32_t> v; const char* e = debug::Value("arm.watch");
        while (e && *e) { char* end; v.push_back(uint32_t(std::strtoul(e, &end, 16))); e = (*end == ',') ? end + 1 : end; if (end == e && *e != ',') break; }
        return v; }();
    return s_watch;
}

} // namespace

Starbuck::Starbuck(Bus& bus)
    : starbuck_detail::BusPort(bus),
      cpu::Arm926(static_cast<starbuck_detail::BusPort&>(*this), {.bigEndian = true, .resetSctlr = 0x00052078, .name = ""}) {
    if (const char* e = debug::Value("arm.wwatch")) watchWrite = uint32_t(std::strtoul(e, nullptr, 16));
    const char* e = debug::Value("arm.syscalls");
    for (const char* q = e; q && *q;) {
        g_trace.mask |= 1u << (std::strtoul(q, const_cast<char**>(&q), 10) & 31u);
        while (*q == ',') q++;
    }
    g_trace.late = debug::Value("arm.syscalls.late") != nullptr;
    g_trace.syslog = debug::Value("arm.syslog") != nullptr;
    if (g_trace.mask || g_trace.syslog) { g_trace.bus = &bus; onUndefined = OnUndefined; }
}

void Starbuck::InstructionCacheInvalidated() {
    idlePc_.store(0, std::memory_order_relaxed);
    idleScanned_.store(false, std::memory_order_relaxed);
    starbuck_detail::BusPort::InstructionCacheInvalidated();
}

uint32_t Starbuck::IdlePc() const {
    if (!idleScanned_.load(std::memory_order_relaxed)) {
        if (!(Sctlr() & 1u)) return 0; // wait until IOSU kernel has mapped memory and enabled MMU
        // Match the IOSU kernel idle body present across OSv9/OSv10/etc.:
        //   str lr, [sp, #-4]!; bl disable_irqs; ldr r2, [pc, #0x10];
        //   ldr r3, [r2]; add r3, r3, #1; str r3, [r2]; ldr lr, [sp], #4; b restore_irqs
        uint32_t found = 0;
        for (uint32_t a = 0x08120000u; a + 0x20u <= 0x08140000u; a += 4u) {
            if (board_.Read32(a) == 0xE52DE004u &&
                board_.Read32(a + 8u) == 0xE59F2010u &&
                board_.Read32(a + 12u) == 0xE5923000u &&
                board_.Read32(a + 16u) == 0xE2833001u &&
                board_.Read32(a + 20u) == 0xE5823000u &&
                board_.Read32(a + 24u) == 0xE49DE004u) {
                found = a;
                break;
            }
        }
        idlePc_.store(found, std::memory_order_relaxed);
        idleScanned_.store(true, std::memory_order_relaxed);
    }
    return idlePc_.load(std::memory_order_relaxed);
}

bool Starbuck::AtIdleLoop() const {
    if (cpsr & cpu::CPSR_T) return false;
    const uint32_t pc = IdlePc();
    return pc != 0 && r[15] == pc && board_.Read32(pc) == 0xE52DE004u;
}

void Starbuck::Step() {
    if (halted) return;
    if (CheckAndTakeIrq()) return;
    const uint32_t pc = r[15];
    const auto& watch = WatchedPcs();
    if (__builtin_expect(!watch.empty(), 0)) {
        for (uint32_t w : watch) if (w == pc) {
            const uint32_t cur = board_.Read32(0x08173BA0u);
            std::printf("[WATCH] pc=%08x tid=%u t=%llu r0=%08x r1=%08x r2=%08x r3=%08x lr=%08x\n", pc,
                        board_.Read32(cur + 0x58u), (unsigned long long)instrCount, r[0], r[1], r[2], r[3], r[14]);
            break;
        }
    }
    if (AtIdleLoop()) board_.HW().FastForwardToAlarm();
    const uint64_t before = instrCount;
    Execute();
    // The Latte timer counts at the core's 243 MHz / 128 = 1.8984375 MHz.
    if (instrCount != before && (instrCount & 0x7Fu) == 0 && !board_.HW().TimeSlavedActive()) board_.HW().Tick(1);
}

void Starbuck::JitAfterIo() {
    if (jitCycles < 0) return;
    auto& hw = board_.HW();
    if ((!(cpsr & cpu::CPSR_I) && hw.HasPendingIRQ()) || hw.HasPpcPendingIRQ(0) || hw.HasPpcPendingIRQ(1) || hw.HasPpcPendingIRQ(2)) {
        jitCycleAdj += jitCycles + 1;
        jitCycles = -1;
    }
}

uint32_t Starbuck::RunQuantum(uint32_t budget) {
    if (__builtin_expect(halted, 0)) return 0;
    static const bool useJit = armjit::Enabled() && !debug::Value("arm.watch") &&
                              !debug::Value("arm.wwatch") && !debug::Value("arm.syscalls") && !debug::Value("arm.syslog");
    static const bool thumbJit = !debug::Value("jit.thumb.off");

    uint32_t total = 0;
    auto& hw = board_.HW();
    while (total < budget && !halted) {
        if (CheckAndTakeIrq()) { total++; continue; }
        if (total >= 128u && (hw.HasPpcPendingIRQ(0) || hw.HasPpcPendingIRQ(1) || hw.HasPpcPendingIRQ(2))) break;

        // A Thumb RAM poll (ldr / cmp #0 / beq -8) whose next full turn
        // leaves every register unchanged. Credit only complete turns in
        // this slice, rechecking IRQs and the SRAM word on the next slice.
        if (board_.CompatWindow() && hw.TimeSlavedActive() && budget - total >= 3 &&
            (cpsr & (cpu::CPSR_T | cpu::CPSR_I | 0xF0000000)) == (cpu::CPSR_T | cpu::CPSR_Z | cpu::CPSR_C) &&
            r[15] >= 0xFFFF0000u && (r[15] & 4095) <= 4090) {
            const uint32_t pc = r[15];
            const uint16_t load = board_.Read16(pc);
            const unsigned dst = load & 7, base = (load >> 3) & 7;
            const uint32_t data = r[base] + ((load >> 6) & 31) * 4;
            uint32_t phys;
            if ((load & 0xF800) == 0x6800 && dst != base && !r[dst] &&
                board_.Read16(pc+2) == (0x2800 | dst << 8) && board_.Read16(pc+4) == 0xD0FC &&
                data >= 0xFFFF0000u && !(data & 3) && Probe(pc, phys) && phys == pc &&
                Probe(data, phys) && phys == data && !board_.Read32(data)) {
                const unsigned skip = (budget - total) / 3 * 3;
                instrCount += skip;
                idleSkipped += skip;
                total += skip;
                break;
            }
        }
        // IOSU kernel idle loop: skip straight to the next alarm instead of spinning.
        if (AtIdleLoop()) {
            uint32_t rem = budget - total;
            hw.FastForwardToAlarm();
            if (!hw.HasPendingIRQ() && !hw.TimeSlavedActive()) hw.Tick(16u);
            instrCount += rem;
            idleSkipped += rem;
            total += rem;
            break;
        }
        if (useJit && (thumbJit || !(cpsr & cpu::CPSR_T))) { total += armjit::Run(*this, budget - total); continue; }
        Step();
        total++;
    }
    return total;
}

} // namespace console
