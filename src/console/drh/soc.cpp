// See soc.h. Built with ARM926_DRH defined (the second build of the ARM core).
//
// This file is the chip itself: its memory map, the registers it only stores, its processor, how its firmware
// gets into it, and how it is advanced. The blocks it shares with the GamePad's chip are in src/soc; the chips
// attached to it are the flash (flash.h) and the Wi-Fi chip (wifi.h).
#include "debug/switches.h"
#include "console/drh/soc.h"
#include "console/drh/flash.h"
#include "console/drh/wifi.h"
#include "console/drh/usb_function.h"
#include "console/drh/video.h"
#include "console/drh/bus.h"
#include "cpu/arm926/arm926.h"
#include "cpu/arm926/jit.h"
#include "soc/dma.h"
#include "soc/interrupt_controller.h"
#include "soc/memory.h"
#include "soc/sd_host.h"
#include "soc/sound_in.h"
#include "soc/spi.h"
#include "soc/timer.h"
#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <map>
#include <unordered_map>
#include <vector>

namespace console {

namespace {

uint32_t Le32(const uint8_t* p) { uint32_t v; std::memcpy(&v, p, 4); return v; }

// Where the chip family's blocks (src/soc) sit in this chip, and the interrupt lines they are wired to.
constexpr uint32_t kTimer = 0xF0000400u, kIntc = 0xF0001200u, kDma = 0xF0004000u, kSpi = 0xF0004400u,
                   kSoundIn = 0xF0005440u, kSdHost = 0xE0010000u, kUsb = 0xE0000000u;
constexpr int kLineSdHost = 2, kLineSpi = 6,
              kLineVideoEngine = 16, kLineVideoEncoder = 17, kLineVideoInput = 20, kLineSoundIn = 24,
              kLineUsb26 = 26, kLineUsb27 = 27;

} // namespace

// ---------------------------------------------------------------------------------------------------------
struct DrhSoc::Impl : DrhBus::Io, soc::Memory {
    DrhBus bus;
    cpu::Arm926 cpu{ bus, {.bigEndian = false, .resetSctlr = 0x00050078, .checkAccess = true, .name = " DRH"} };
    std::unique_ptr<cpu::ArmJit> jit = cpu::ArmJit::Create(false, 16u << 20, "DRH");
    bool loaded = false;
    uint64_t now = 0;              // 108 MHz clock periods since reset
    uint64_t targetNow = 0;        // exact cumulative 108 MHz clock target (0 ppm drift across JIT slices)
    bool trace = false;

    // Registers the model only stores (reads return the last value written), with access counts for DumpUnknown.
    // The blocks below keep such registers of their own; accesses to those are counted here all the same.
    std::unordered_map<uint32_t, uint32_t> regs;
    struct Seen { uint64_t reads = 0, writes = 0; uint32_t firstPc = 0, last = 0; };
    std::map<uint32_t, Seen> seen;

    // ---- The chip family's blocks, and the chips attached to them ----
    soc::InterruptController intc;                              // 0xF0001200
    soc::Timer timer{ now, intc };                              // 0xF0000400
    DrhFlash flash;                                             // the serial flash, on the SPI controller
    soc::Spi spi{ flash.chip, intc, kLineSpi };                 // 0xF0004400
    soc::Dma dma{ now, *this, intc, "DRH" };                    // 0xF0004000
    DrhWifi wifi;                                               // the Wi-Fi chip: the card in the SD host's slot
    soc::SdHost sdHost{ wifi, *this, 0x01E032B2u, "DRH" };                       // 0xE0010000
    soc::SoundIn soundIn{ now, *this, intc, kLineSoundIn };     // 0xF0005440
    // ---- Blocks of this chip alone ----
    DrhUsbf usb;                                                // 0xE0000000
    DrhVideo video;                                             // 0xF0008400
    uint64_t airNext = 0;
    uint64_t flashSaveAt = 0;

    Impl() {
        bus.io = this;
        dma.Attach(2, spi);
        trace = debug::Value("drh.trace") != nullptr;
        flash.chip.trace = wifi.trace = trace;
        wifi.clock = &now;
        usb.trace = debug::Value("drh.usb") != nullptr;
        soundIn.log = ainLog;
        // drh.print: the firmware's debug text. Its print routine (0x358c8) is empty in this build, but
        // the callers still pass the text; this reads it there. Debug only, changes nothing.
        // Debug only: drh.wwatch=<hex address> prints the writes to that word; drh.pc.trace.r2=<hex> limits
        // drh.pc.trace to calls whose third argument is at least that.
        if (const char* e = debug::Value("drh.wwatch")) cpu.watchWrite = uint32_t(std::strtoul(e, nullptr, 16));
        if (const char* e = debug::Value("drh.pc.trace.r2")) cpu.watchMinR2 = uint32_t(std::strtoul(e, nullptr, 16));
        if (debug::Value("drh.print")) { cpu.tapPc = 0x358c8u; cpu.tapCtx = this; cpu.tap = [](void* c, cpu::Arm926& k) { static_cast<Impl*>(c)->PrintTap(k); }; }
        // drh.pc.trace=addr,addr,...: debug only, prints the registers when the firmware reaches an address.
        if (const char* w = debug::Value("drh.pc.trace")) {
            cpu.tapCtx = this; cpu.tap = [](void* c, cpu::Arm926& k) { static_cast<Impl*>(c)->PrintTap(k); };
            while (*w && cpu.watchPcs < 16) { char* e; cpu.watchPc[cpu.watchPcs++] = uint32_t(std::strtoul(w, &e, 16)); w = *e ? e + 1 : e; }
        }
        vcaptTrace = debug::Value("drh.vcapt") != nullptr;
        vcaptFromStart = vcaptTrace && !std::strcmp(debug::Value("drh.vcapt"), "start");
        usb.mem = [this](uint32_t a, uint32_t n) { return bus.GetPhysPtr(a, n); };
        video.mem = [this](uint32_t a, uint32_t n) { return bus.GetPhysPtr(a, n); };
        video.clock = &now;
        video.usClock = [this] { return timer.FreeCount(); };
    }

    // The chip's memory, for the blocks that move data themselves.
    uint8_t* Pointer(uint32_t address, uint32_t length) override { return bus.GetPhysPtr(address, length); }

    // ---------------- interrupts ----------------
    // The blocks that hold a level on their line; the controller latches the edges (soc/interrupt_controller.h).
    // The blocks that raise theirs at a moment (timer, DMA, sound input) do so themselves.
    void LevelSources() {
        intc.Level(kLineSdHost, sdHost.InterruptLine());
        if (usb.edge) { usb.edge = false; intc.Rearm(kLineUsb27); intc.Rearm(kLineUsb26); }
        intc.Level(kLineUsb27, usb.Line27());
        intc.Level(kLineUsb26, usb.Line26());
        if (video.edge) { video.edge = false; intc.Rearm(kLineVideoInput); intc.Rearm(kLineVideoEncoder); intc.Rearm(kLineVideoEngine); }
        intc.Level(kLineVideoInput, video.Line20());
        intc.Level(kLineVideoEncoder, video.Line17());
        intc.Level(kLineVideoEngine, video.Line16());
    }
    void UpdateIrq() { LevelSources(); bus.irq = intc.Asserted(); }

    // ---------------- debug taps ----------------
    // drh.ain: the sound input's own log (soc/sound_in.h), and here every register write for 20 ms after
    // the input is stopped and every change in the sound blocks' registers.
    bool ainLog = debug::Value("drh.ain") != nullptr; uint64_t ainTraceUntil = 0;
    std::string GuestText(uint32_t a, size_t most = 200) {
        std::string t;
        for (size_t i = 0; i < most; i++) { const uint8_t* b = bus.GetPhysPtr(a + uint32_t(i), 1); if (!b || !*b) break; t.push_back(char(*b)); }
        return t;
    }
    void PrintTap(cpu::Arm926& k) {
        if (k.r[15] != 0x358c8u) {                              // a drh.pc.trace address: what r0 and r4 point at
            std::printf("  [at %.3f ms]\n", double(now) / 108000.0);
            static const uint32_t extra = [](){ const char* e = debug::Value("drh.pc.dump"); return e ? uint32_t(std::strtoul(e, nullptr, 16)) : 0u; }();
            if (extra) if (const uint8_t* b = bus.GetPhysPtr(extra, 0x60)) {   // drh.pc.dump=<address>: that memory too
                std::printf("  [%x]", extra);
                for (int i = 0; i < 0x60; i += 4) std::printf(" %08x", Le32(b + i));
                std::printf("\n");
            }
            for (int reg : { 0, 4 }) {
                const uint8_t* b = bus.GetPhysPtr(k.r[reg], 0x60);
                if (!b) continue;
                std::printf("  [r%d]", reg);
                for (int i = 0; i < 0x60; i += 4) std::printf(" %08x", Le32(b + i));
                std::printf("\n");
            }
            return;
        }
        const std::string f = GuestText(k.r[0]);
        if (f.empty()) return;
        std::string out; unsigned arg = 1;
        auto next = [&]() -> uint32_t {
            const unsigned i = arg++;
            if (i < 4) return k.r[i];
            const uint8_t* b = bus.GetPhysPtr(k.r[13] + 4u * (i - 4), 4);
            return b ? Le32(b) : 0u;
        };
        for (size_t i = 0; i < f.size(); i++) {
            if (f[i] != '%') { out.push_back(f[i]); continue; }
            std::string spec = "%"; i++;
            while (i < f.size() && std::strchr("-+ #0123456789.l", f[i])) { if (f[i] != 'l') spec.push_back(f[i]); i++; }
            if (i >= f.size()) break;
            char buf[64];
            switch (f[i]) {
            case 'd': case 'i': spec.push_back('d'); std::snprintf(buf, sizeof buf, spec.c_str(), int(next())); out += buf; break;
            case 'u': case 'x': case 'X': spec.push_back(f[i]); std::snprintf(buf, sizeof buf, spec.c_str(), next()); out += buf; break;
            case 'p': std::snprintf(buf, sizeof buf, "%08x", next()); out += buf; break;
            case 'c': out.push_back(char(next())); break;
            case 's': out += GuestText(next(), 80); break;
            case '%': out.push_back('%'); break;
            default: out.push_back('%'); out.push_back(f[i]); break;
            }
        }
        while (!out.empty() && (out.back() == '\n' || out.back() == '\r')) out.pop_back();
        std::printf("[DRH fw] %s\n", out.c_str());
    }
    bool pcSample = debug::Value("drh.pc.sample") != nullptr; uint64_t pcSampleNext = 0;
    bool vcaptTrace = false;      // drh.vcapt: every access to the video capture and encoder registers
    unsigned vcaptLines = 0;
    bool vcaptFromStart = false, vcaptArmed = false;   // drh.vcapt=start: only from the encoder's first enable
    void VcaptTrace(uint32_t addr, bool write, uint32_t v) {
        if (!vcaptTrace || addr - 0xF0008400u >= 0xD00u || vcaptLines > 20000) return;
        if (vcaptFromStart && !vcaptArmed) { if (write && (addr & ~3u) == 0xF0008C00u && (v & 1u)) vcaptArmed = true; else return; }
        vcaptLines++;
        std::printf("[DRH] vcapt %8.3f ms  %s %08x %s %x  pc %x\n", double(now) / 108000.0, write ? "write" : "read ", addr, write ? "<-" : "->", v, cpu.r[15]);
    }

    // ---------------- generic store ----------------
    static uint32_t Field(uint32_t word, uint32_t addr, int size) { return size == 4 ? word : (word >> ((addr & 3u) * 8u)) & (size == 2 ? 0xFFFFu : 0xFFu); }
    static uint32_t Merge(uint32_t word, uint32_t addr, int size, uint32_t val) {
        if (size == 4) return val;
        const uint32_t sh = (addr & 3u) * 8u, m = (size == 2 ? 0xFFFFu : 0xFFu) << sh;
        return (word & ~m) | ((val << sh) & m);
    }
    void Note(uint32_t addr, bool write, uint32_t v) {
        auto& s = seen[addr];
        if (!s.reads && !s.writes) { s.firstPc = cpu.r[15]; if (trace) std::printf("[DRH] first %s %08x %s %x  pc %x\n", write ? "write" : "read", addr, write ? "<-" : "->", v, cpu.r[15]); }
        (write ? s.writes : s.reads)++;
        s.last = v;
    }
    // The word kept at a register that is only stored, here or in a block; 0 for a register that keeps none.
    // (For the debug taps; the blocks themselves are read with their Read.)
    template <class B> static uint32_t KeptIn(const B& b, uint32_t offset) { uint32_t w; return b.Kept(offset, w) ? w : 0u; }
    uint32_t Stored(uint32_t a) const {
        a &= ~3u;
        if (a - kIntc < soc::InterruptController::kSize) return KeptIn(intc, a - kIntc);
        if (a - kTimer < soc::Timer::kSize) return KeptIn(timer, a - kTimer);
        if (a - kSpi < soc::Spi::kSize) return KeptIn(spi, a - kSpi);
        if (soc::Dma::Owns(a - kDma)) return KeptIn(dma, a - kDma);
        if (a - kSoundIn < soc::SoundIn::kSize) return KeptIn(soundIn, a - kSoundIn);
        auto it = regs.find(a); return it == regs.end() ? 0u : it->second;
    }

    // ---------------- bus ----------------
    // An access to one of the chip family's blocks. The block takes whole words: a narrower write is merged into
    // the word the block keeps at that register, and where it keeps none (a register it acts on as it is
    // written) it is given the value as it came, whatever the width. An access the block does no more than
    // store is counted with the registers the model only stores. WriteBlock is true when the block acted.
    template <class B> uint32_t ReadBlock(B& b, uint32_t base, uint32_t addr, int size) {
        const uint32_t off = (addr & ~3u) - base, w = b.Read(off);
        if (B::Plain(off, false, w)) Note(addr, false, Field(w, addr, size));
        return w;
    }
    template <class B> bool WriteBlock(B& b, uint32_t base, uint32_t addr, int size, uint32_t val) {
        const uint32_t off = (addr & ~3u) - base;
        uint32_t w = val, kept;
        if (b.Kept(off, kept)) w = Merge(kept, addr, size, val);
        b.Write(off, w);
        if (!B::Plain(off, true, w)) return true;
        Note(addr, true, val);
        return false;
    }

    uint32_t IoRead(uint32_t addr, int size) override {
        uint32_t w;
        const uint32_t a = addr & ~3u;
        if (a - kSdHost < soc::SdHost::kSize) { w = sdHost.Read(addr - kSdHost, size); UpdateIrq(); return w; }
        if (a - kUsb < 0x2000u) { usb.pc = cpu.r[15]; w = usb.Read(a - kUsb); UpdateIrq(); return Field(w, addr, size); }
        if (DrhVideo::Owns(a)) { w = video.Read(a); VcaptTrace(addr, false, Field(w, addr, size)); UpdateIrq(); return Field(w, addr, size); }
        if (a - kIntc < soc::InterruptController::kSize) {
            // Serving a line (0x1F0): the level sources are sampled first, and the request to the processor follows.
            const bool serve = a == kIntc + 0x1F0u;
            if (serve) LevelSources();
            w = ReadBlock(intc, kIntc, addr, size);
            if (serve) UpdateIrq();
        }
        else if (a - kTimer < soc::Timer::kSize) w = ReadBlock(timer, kTimer, addr, size);
        else if (a - kSpi < soc::Spi::kSize) w = ReadBlock(spi, kSpi, addr, size);
        else if (soc::Dma::Owns(a - kDma)) w = ReadBlock(dma, kDma, addr, size);
        else if (a - kSoundIn < soc::SoundIn::kSize) w = ReadBlock(soundIn, kSoundIn, addr, size);
        else { w = Stored(a); Note(addr, false, Field(w, addr, size)); VcaptTrace(addr, false, Field(w, addr, size)); }
        return Field(w, addr, size);
    }
    void IoWrite(uint32_t addr, int size, uint32_t val) override {
        const uint32_t a = addr & ~3u;
        if (ainLog && a == kSoundIn + 0x04u && soundIn.Running() && !(Merge(Stored(a), addr, size, val) & 1u)) ainTraceUntil = now + 108000000ull / 50u;
        if (ainLog && now < ainTraceUntil && a - 0xE0000000u >= 0x20000u && a != 0xF00054C8u && a - 0xF0001200u >= 0x200u)
            std::printf("[DRH] write %08x <- %08x (size %d, was %08x) pc=%x\n", addr, val, size, Stored(a), cpu.r[15]);
        if (ainLog && a - 0xF0005400u < 0x100u && a != 0xF00054C8u && a != 0xF00054A8u && a != 0xF0005444u && Stored(a) != Merge(Stored(a), addr, size, val))
            std::printf("[DRH] audio block: %08x <- %08x (was %08x) pc=%x at %.3f s\n", a, Merge(Stored(a), addr, size, val), Stored(a), cpu.r[15], now / 108e6);
        if (a - kSdHost < soc::SdHost::kSize) { sdHost.Write(addr - kSdHost, val, size); UpdateIrq(); return; }
        if (a - kUsb < 0x2000u) { usb.pc = cpu.r[15]; usb.Write(a - kUsb, size == 4 ? val : Merge(usb.Read(a - kUsb), addr, size, val)); UpdateIrq(); return; }
        if (DrhVideo::Owns(a)) { VcaptTrace(addr, true, val); video.Write(a, size == 4 ? val : Merge(video.Read(a), addr, size, val)); UpdateIrq(); return; }
        if (a - kIntc < soc::InterruptController::kSize) { if (WriteBlock(intc, kIntc, addr, size, val)) UpdateIrq(); return; }
        if (a - kTimer < soc::Timer::kSize) { WriteBlock(timer, kTimer, addr, size, val); return; }
        if (a - kSpi < soc::Spi::kSize) { WriteBlock(spi, kSpi, addr, size, val); return; }
        if (soc::Dma::Owns(a - kDma)) { if (WriteBlock(dma, kDma, addr, size, val)) UpdateIrq(); return; }   // (a transfer is done at once: its interrupt is up)
        if (a - kSoundIn < soc::SoundIn::kSize) { WriteBlock(soundIn, kSoundIn, addr, size, val); return; }
        regs[a] = Merge(Stored(a), addr, size, val);
        Note(addr, true, val);
        VcaptTrace(addr, true, val);
    }

    void OnIcacheInvalidate() override { if (jit) jit->FlushAll("DRH I-cache invalidate"); }

    void Reset() {
        std::memset(bus.ram.get(), 0, DrhBus::kRamSize);
        cpu.Reset(0);
        if (jit) jit->FlushAll("DRH reset");
        now = 0;
        targetNow = 0;
        regs.clear();
        // The chip's revision: the low byte of the first system register (the firmware's 0x23cf2 reads it for
        // the version report it gives the console, which IOSU prints as "DRH chip revision"). IOSU uses the
        // chip's wake-on-wireless only from revision 0x40 on (0x11f50f14).
        // ASSUMPTION: 0x40, the lowest revision IOSU treats as able to wake the GamePad; the real value was
        // never read from a console.
        regs[0xF0000000u] = 0x40u;
        intc.Reset(); timer.Reset(); spi.Reset(); dma.Reset(); sdHost.Reset(); soundIn.Reset();
        const bool t = usb.trace; usb.Reset(); usb.trace = t;
        video.Reset();
    }
};

DrhSoc::DrhSoc() : p_(new Impl) {}
DrhSoc::~DrhSoc() {
    if (!p_) return;
    p_->flash.Save();
    p_->wifi.PowerOff();
}
bool DrhSoc::Loaded() const { return p_->loaded; }

bool DrhSoc::LoadFirmware(const std::string& path, const std::string& flashPath, std::string* err) {
    auto fail = [&](const char* m) { if (err) *err = m; return false; };
    std::ifstream f(path, std::ios::binary);
    if (!f) return fail("cannot open the file");
    std::vector<uint8_t> file((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
    // Layout of the update file as found: 16-byte header, then an image whose volume table sits 0x5000 in.
    // The table lists blobs as {offset, length, name[4], version}, all relative to the table.
    const size_t vol = 0x5010;
    if (file.size() < vol + 0x40 || std::memcmp(&file[vol + 8], "INDX", 4) != 0) return fail("no volume table where the update file should have one");
    const uint8_t* lvc = nullptr; uint32_t lvcLen = 0;
    for (uint32_t i = 0; i < Le32(&file[vol + 4]) / 16; i++) {
        const uint8_t* e = &file[vol + i * 16];
        if (!std::memcmp(e + 8, "LVC_", 4)) { lvc = &file[vol + Le32(e)]; lvcLen = Le32(e + 4); }
    }
    if (!lvc || vol + size_t(lvc - &file[vol]) + lvcLen > file.size() || lvcLen > DrhBus::kRamSize) return fail("no usable program blob in the volume table");
    Impl& p = *p_;
    p.Reset();
    // STAND-IN flash contents: the firmware reads a selector byte at 0x00F000 (0 = first volume) and its volume at
    // 0x100000. A real DRH's flash also holds a boot loader and settings; those are blank here.
    p.flash.Blank();
    if (!flashPath.empty()) p.flash.Open(flashPath);
    const bool blank = p.flash.data[0xF000] == 0xFF;
    std::memcpy(&p.flash.data[0x100000], &file[vol], std::min(file.size() - vol, p.flash.data.size() - 0x100000));
    if (blank) p.flash.data[0xF000] = 0;
    // STAND-IN for the boot loader: the program blob is placed at address 0, where its own vectors and stacks
    // expect it, and the processor starts at its reset vector.
    std::memcpy(p.bus.ram.get(), lvc, lvcLen);
    p.loaded = true;
    return true;
}

void DrhSoc::Run(uint64_t cycles) {
    Impl& p = *p_;
    if (!p.loaded) return;
    p.targetNow += cycles;
    const uint64_t target = p.targetNow;
    while (p.now < target) {
        p.timer.Advance();
        if (p.now >= p.video.due) p.video.Publish();
        if (p.now >= p.airNext) { p.airNext = p.now + 54000; p.wifi.AirPoll(); }
        p.wifi.TimeTick();
        p.soundIn.Advance();
        if (p.flash.dirty && p.now >= p.flashSaveAt) { p.flashSaveAt = p.now + 216000000ull; p.flash.Save(); }   // (at most every 2 s)
        if (p.pcSample && p.now >= p.pcSampleNext) {            // drh.pc.sample: debug only, where the firmware is, 8 times a second
            p.pcSampleNext = p.now + 13500000;
            if (!p.cpu.waiting) std::printf("[DRH] at %.2f s: pc %x lr %x\n", double(p.now) / 108e6, p.cpu.r[15], p.cpu.r[14]);
        }
        p.UpdateIrq();
        const uint64_t limit = std::min(std::min(std::min(target, p.video.due), std::min(p.timer.NextEvent(), p.wifi.NextEvent())), p.soundIn.NextEvent());
        if (p.cpu.waiting && !p.bus.irq) { p.now = limit > p.now ? limit : target; continue; }   // asleep until the next event
        // ASSUMPTION: one instruction per clock period. The processor's real speed is not known.
        const uint32_t budget = uint32_t(std::min<uint64_t>(limit > p.now ? limit - p.now : 1, 4096));
        uint32_t ran = 0;
        // Reserve 63 cycles of headroom for the ARM JIT's max 64-instruction block so p.now never
        // overshoots event deadlines or drifts relative to the console's 59.94 Hz video clock.
        if (p.jit && budget >= 64u && p.cpu.tapPc == 0 && p.cpu.watchPcs == 0 && p.cpu.watchWrite == 0 && !p.cpu.resetRequest) {
            if (p.cpu.waiting) {
                if (p.bus.irq) p.cpu.waiting = false;
            }
            if (!p.cpu.waiting && !p.cpu.halted) {
                p.cpu.TakeInterrupt();
                ran = p.jit->Run(p.cpu, budget - 63u);
            }
        } else {
            ran = p.cpu.Run(budget);
        }
        p.now += ran ? ran : 1;
    }
}

DrhSoc::Stats DrhSoc::GetStats() const {
    const Impl& p = *p_;
    Stats s;
    s.cycles = p.now; s.instructions = p.cpu.instrCount; s.interrupts = p.intc.served; s.wifiMessages = p.wifi.messages; s.flashReads = p.flash.chip.reads;
    s.pc = p.cpu.r[15]; s.waiting = p.cpu.waiting;
    return s;
}

DrhUsbf& DrhSoc::Usb() { return p_->usb; }
DrhVideo& DrhSoc::Video() { return p_->video; }
void DrhSoc::VideoFrame(const uint8_t* rgbx, int stride) { p_->video.Frame(rgbx, stride); p_->UpdateIrq(); }
void DrhSoc::AudioIn(const uint8_t* be16, int frames) { p_->soundIn.Push(be16, frames); }
uint8_t* DrhSoc::Ram(uint32_t addr, uint32_t len) { return p_->bus.GetPhysPtr(addr, len); }

void DrhSoc::DumpUnknown() const {
    std::printf("[DRH] registers the model only stores (address, reads, writes, last value, first pc):\n");
    for (const auto& [a, s] : p_->seen) std::printf("  %08x  r %-8llu w %-6llu last %-9x pc %x\n", a, (unsigned long long)s.reads, (unsigned long long)s.writes, s.last, s.firstPc);
}

} // namespace console
