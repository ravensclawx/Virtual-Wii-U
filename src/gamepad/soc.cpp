// See soc.h.
#include "debug/switches.h"
#include "gamepad/soc.h"
#include "cpu/arm926/arm926.h"
#include "cpu/arm926/jit.h"
#include "gamepad/i2c.h"
#include "gamepad/lcd.h"
#include "gamepad/nfc.h"
#include "soc/sound_in.h"
#include "console/drh/video.h"
#include "gamepad/sound.h"
#include "gamepad/uart.h"
#include "gamepad/video_decoder.h"
#include "gamepad/wifi.h"
#include "soc/dma.h"
#include "soc/interrupt_controller.h"
#include "soc/sd_host.h"
#include "soc/spi.h"
#include "soc/timer.h"
#include <algorithm>
#include <cstdlib>
#include <cstring>
#include <vector>

namespace gamepad {

// ------------------------------------------------------------ registers that are only kept
// Debug only: remembers which accesses were already reported.
static bool SeenFirst(uint32_t key) {
    static const bool quiet = debug::Value("pad.debug") == nullptr;
    if (quiet) return false;
    static std::vector<uint32_t> tab(1 << 16);
    uint32_t h = (key * 2654435761u) >> 16;
    for (;;) {
        if (tab[h] == key) return false;
        if (tab[h] == 0) { tab[h] = key; return true; }
        h = (h + 1) & 0xffff;
    }
}

uint32_t RegisterFile::Read(uint32_t off, int size) {
    uint32_t v = regs[off >> 2];
    if (size == 1) v = (v >> ((off & 3) * 8)) & 0xff;
    else if (size == 2) v = (v >> ((off & 2) * 8)) & 0xffff;
    if (SeenFirst((base_ + off) | 1)) std::fprintf(stderr, "[%s] read%d +%03x -> %08x pc=%08x\n", name_, size * 8, off, v, soc_.Pc());
    return v;
}

void RegisterFile::Write(uint32_t off, uint32_t val, int size) {
    uint32_t* r = &regs[off >> 2];
    if (size == 4) *r = val;
    else if (size == 2) { const int sh = (off & 2) * 8; *r = (*r & ~(0xffffu << sh)) | (val << sh); }
    else { const int sh = (off & 3) * 8; *r = (*r & ~(0xffu << sh)) | (val << sh); }
    if (SeenFirst((base_ + off) | 2)) std::fprintf(stderr, "[%s] write%d +%03x <- %08x pc=%08x\n", name_, size * 8, off, val, soc_.Pc());
}

// ------------------------------------------------------------ the chip
struct Soc::Impl final : Services, cpu::Arm926Bus, soc::SpiDevice, soc::Memory {
    // ---- memory and the address space
    std::vector<uint8_t> ram = std::vector<uint8_t>(kRamSize);
    uint8_t rom[kRomSize];
    bool romMapped = true;           // the boot ROM covers the first page for reads
    struct Region { uint32_t base, size; const char* name; ReadFn read; WriteFn write; };
    std::vector<Region> regions;
    uint32_t traceLo = 1, traceHi = 0;   // debug only (pad.mmio=lo-hi): the register accesses in that range

    uint8_t* ReadPointer(uint32_t pa) { return pa < kRamSize ? ((romMapped && pa < kRomSize) ? rom + pa : ram.data() + pa) : nullptr; }
    uint8_t* WritePointer(uint32_t pa) { return pa < kRamSize ? ram.data() + pa : nullptr; }

    Region* Find(uint32_t pa) {
        for (size_t i = regions.size(); i-- > 0;)
            if (pa - regions[i].base < regions[i].size) return &regions[i];
        return nullptr;
    }
    bool Traced(uint32_t pa) const { return pa >= traceLo && pa <= traceHi; }

    // Debug only: remembers which unknown addresses were already reported.
    bool FirstTime(uint32_t key) {
        static std::vector<uint32_t> seen(4096);
        const uint32_t h = (key * 2654435761u) % 4096;
        for (uint32_t i = 0; i < 4096; i++) {
            const uint32_t j = (h + i) % 4096;
            if (seen[j] == key) return false;
            if (seen[j] == 0) { seen[j] = key; return true; }
        }
        return false;
    }

    uint32_t RegisterRead(uint32_t pa, int size) {
        Region* g = Find(pa);
        if (g && g->read) {
            const uint32_t v = g->read(pa - g->base, size);
            if (__builtin_expect(Traced(pa), 0)) std::fprintf(stderr, "[trace] R%d %08x -> %08x pc=%08x lr=%08x\n", size * 8, pa, v, Pc(), Lr());
            return v;
        }
        if (debug::Value("pad.debug") && FirstTime(pa | 1)) std::fprintf(stderr, "[bus] unhandled read%d  %08x pc=%08x\n", size * 8, pa, Pc());
        return 0;
    }
    void RegisterWrite(uint32_t pa, uint32_t val, int size) {
        Region* g = Find(pa);
        if (__builtin_expect(Traced(pa), 0)) std::fprintf(stderr, "[trace] W%d %08x <- %08x pc=%08x lr=%08x t=%.3f\n", size * 8, pa, val, Pc(), Lr(), now / 108e6);
        if (g && g->write) { g->write(pa - g->base, val, size); return; }
        if (debug::Value("pad.debug") && FirstTime(pa | 2)) std::fprintf(stderr, "[bus] unhandled write%d %08x <- %08x pc=%08x\n", size * 8, pa, val, Pc());
    }

    // ---- what the processor core asks (cpu::Arm926Bus)
    uint8_t* GetPhysPtr(uint32_t addr, uint32_t len) override {
        if (addr >= kRamSize || len > kRamSize - addr) return nullptr;
        uint8_t* p = ReadPointer(addr);
        return p == WritePointer(addr) ? p : nullptr;      // (the boot ROM's page reads one thing and writes another)
    }
    uint8_t Read8(uint32_t pa) override {
        if (const uint8_t* p = ReadPointer(pa)) return *p;
        return uint8_t(RegisterRead(pa, 1));
    }
    uint16_t Read16(uint32_t pa) override {
        if (const uint8_t* p = ReadPointer(pa & ~1u)) { uint16_t v; std::memcpy(&v, p, 2); return v; }
        return uint16_t(RegisterRead(pa & ~1u, 2));
    }
    uint32_t Read32(uint32_t pa) override {
        if (const uint8_t* p = ReadPointer(pa & ~3u)) { uint32_t v; std::memcpy(&v, p, 4); return v; }
        return RegisterRead(pa & ~3u, 4);
    }
    void Write8(uint32_t pa, uint8_t v) override {
        if (uint8_t* p = WritePointer(pa)) { *p = v; return; }
        RegisterWrite(pa, v, 1);
    }
    void Write16(uint32_t pa, uint16_t v) override {
        if (uint8_t* p = WritePointer(pa & ~1u)) { std::memcpy(p, &v, 2); return; }
        RegisterWrite(pa & ~1u, v, 2);
    }
    void Write32(uint32_t pa, uint32_t v) override {
        if (uint8_t* p = WritePointer(pa & ~3u)) { std::memcpy(p, &v, 4); return; }
        RegisterWrite(pa & ~3u, v, 4);
    }
    bool IrqLine() override { return irqLine; }
    void InstructionCacheInvalidated() override { if (jit) jit->FlushAll("GamePad I-cache invalidate"); }
    std::unique_ptr<cpu::ArmJit> jit = cpu::ArmJit::Create(false, 16u << 20, "GamePad");

    // ---- what the blocks and chips are given (Services)
    void Map(uint32_t base, uint32_t size, const char* name, ReadFn read, WriteFn write) override { regions.push_back({ base, size, name, std::move(read), std::move(write) }); }
    uint64_t Now() const override { return now; }
    uint32_t Microseconds() const override { return timer.FreeCount(); }
    uint8_t* Memory(uint32_t address) override { return WritePointer(address); }
    void ReadMemory(uint32_t pa, uint8_t* dst, uint32_t len) override {
        for (uint32_t i = 0; i < len; i++) { const uint8_t* p = ReadPointer(pa + i); dst[i] = p ? *p : uint8_t(RegisterRead(pa + i, 1)); }
    }
    void WriteMemory(uint32_t pa, const uint8_t* src, uint32_t len) override {
        for (uint32_t i = 0; i < len; i++) { if (uint8_t* p = WritePointer(pa + i)) *p = src[i]; else RegisterWrite(pa + i, src[i], 1); }
    }
    uint32_t Pc() const override { return cpu.curPc; }
    uint32_t Lr() const override { return cpu.r[14]; }
    uint32_t Sp() const override { return cpu.r[13]; }
    uint32_t Peek32(uint32_t va) override {
        uint32_t pa;
        if (!cpu.Probe(va, pa)) return 0xdeadbeef;
        const uint8_t* p = ReadPointer(pa & ~3u);
        if (!p) return 0xdeadbeef;
        uint32_t v; std::memcpy(&v, p, 4); return v;
    }

    // ---- the processor
    // The size of the caches (cache type register) is this chip's.
    cpu::Arm926 cpu{ *this, { .bigEndian = false, .resetSctlr = 0x00050078, .cacheType = 0x1D152152, .checkAccess = true, .name = " GamePad" } };
    uint64_t now = 0;                // clock periods since power-on
    uint64_t targetNow = 0;          // exact cumulative 108 MHz target (0 ppm drift across JIT slices)
    bool irqLine = false;
    bool resetRequest = false;

    // ---- the blocks
    RegisterFile misc{ *this, "mmio", 0xf0000000, 0x100000 };    // everything with no model of its own: kept
    VideoDecoder decoder{ *this };
    Lcd lcd{ *this, decoder };
    I2c i2c{ *this };
    Wifi wifi{ *this };
    Sound sound{ *this, i2c };
    Uart uart{ *this };
    RegisterFile sys{ *this, "sys", 0xf0000000, 0x400 };

    explicit Impl(const uint8_t* bootRom) {
        if (bootRom) std::memcpy(rom, bootRom, kRomSize);
        else std::memset(rom, 0, kRomSize);
        if (const char* e = debug::Value("pad.ramfill")) std::memset(ram.data(), int(std::strtol(e, nullptr, 0)), kRamSize);   // debug only: find unused RAM
        if (const char* e = debug::Value("pad.mmio")) std::sscanf(e, "%x-%x", &traceLo, &traceHi);
        // (the blocks with a file of their own have mapped themselves above, after `misc`)
        Map(0xf0000000, 0x100000, "mmio", [this](uint32_t off, int size) { return misc.Read(off, size); }, [this](uint32_t off, uint32_t val, int size) { misc.Write(off, val, size); });
        std::rotate(regions.begin(), regions.end() - 1, regions.end());     // the catch-all lies under every other block
        Map(0xf0000000, 0x400, "sys", [this](uint32_t off, int size) { return SysRead(off, size); }, [this](uint32_t off, uint32_t val, int size) { SysWrite(off, val, size); });
        Map(0xf0001200, soc::InterruptController::kSize, "intc", [this](uint32_t off, int size) { return BlockRead(intc, off, size); }, [this](uint32_t off, uint32_t val, int size) { BlockWrite(intc, off, val, size); });
        Map(0xf0000400, soc::Timer::kSize, "timer", [this](uint32_t off, int size) { return BlockRead(timer, off, size); }, [this](uint32_t off, uint32_t val, int size) { BlockWrite(timer, off, val, size); });
        Map(0xf0004000, soc::Dma::kSize, "dma", [this](uint32_t off, int size) { return BlockRead(dma, off, size); }, [this](uint32_t off, uint32_t val, int size) { BlockWrite(dma, off, val, size); });
        Map(0xf0004400, soc::Spi::kSize, "spi", [this](uint32_t off, int size) { return BlockRead(spi, off, size); }, [this](uint32_t off, uint32_t val, int size) { BlockWrite(spi, off, val, size); });
        Map(0xe0010000, soc::SdHost::kSize, "sdhost", [this](uint32_t off, int size) { const uint32_t v = sdHost.Read(off, size); SdLine(); return v; },
            [this](uint32_t off, uint32_t val, int size) { sdHost.Write(off, val, size); SdLine(); });
        Map(0xf0005440, soc::SoundIn::kSize, "mic", [this](uint32_t off, int size) { return BlockRead(mic, off, size); }, [this](uint32_t off, uint32_t val, int size) {
            if (off == 4 && size == 4 && ((val ^ mic.Read(4)) & 1u)) std::printf("[gamepad] the microphone input %s (control %08x, period %x units, outCtl %08x, oneCh %d)\n", (val & 1u) ? "runs" : "stops", val, mic.Read(8), sound.OutControl(), int(sound.OutControl() & 0x20u ? 1 : 0));
            BlockWrite(mic, off, val, size); });
        camera.mem = [this](uint32_t a, uint32_t n) { return Pointer(a, n); };
        camera.clock = &now;
        camera.usClock = [this] { return timer.FreeCount(); };
        Map(0xf0009000, 0x100, "vin", [this](uint32_t off, int size) { return CameraRead<0xF0009000u>(off, size); }, [this](uint32_t off, uint32_t val, int size) { CameraWrite<0xF0009000u>(off, val, size); });
        Map(0xf0008440, 0x40, "venc", [this](uint32_t off, int size) { return CameraRead<0xF0008440u>(off, size); }, [this](uint32_t off, uint32_t val, int size) { CameraWrite<0xF0008440u>(off, val, size); });
        Map(0xf0008800, 0x100, "vtab", [this](uint32_t off, int size) { return CameraRead<0xF0008800u>(off, size); }, [this](uint32_t off, uint32_t val, int size) { CameraWrite<0xF0008800u>(off, val, size); });
        decoder.OnEngineWrite([this](uint32_t off, uint32_t word) { if (off == 0x00 || off == 0x74) { camera.Write(0xF0008C00u + off, word); CameraLines(); } });
        dma.Attach(2, spi);
        for (int i = 0; i < 3; i++) { ports[i].uart = &uart; ports[i].port = i; dma.Attach(4 + i, ports[i]); }
        cpu.Reset(0);
        if (const char* p = debug::Value("pad.cpu.hash")) hashFile = std::fopen(p, "w");
        if (const char* p = debug::Value("pad.pc.trace")) for (int k = 0; k < 4 && *p; k++) { char* e; tracePc[k] = uint32_t(std::strtoul(p, &e, 16)); p = *e ? e + 1 : e; }
        if (const char* p = debug::Value("pad.pc.sample")) { sampling = true; if (std::strchr(p, '-')) std::sscanf(p, "%lf-%lf", &sampleFrom, &sampleTo); }
    }
    ~Impl() { if (hashFile) std::fclose(hashFile); }

    // ------------------------------------------------------------ system control
    // Boot straps (0xF0000000 bits 16-19), as the boot ROM reads them: bit 18 set = boot from the SPI flash
    // (ROM loader 0x224), bit 18 clear = UART loader (0x3c4, UART1: a 4-byte little-endian length, then that
    // many bytes to RAM 0, then a soft reset into it). Grounding the GamePad's "UART boot" pad clears bit 18.
    // Here the pad is left alone: SPI flash.
    uint32_t SysRead(uint32_t off, int size) {
        if (off == 0x00) return (sys.Read(off, size) & ~0x000f0000u) | 0x00040000u;
        return sys.Read(off, size);
    }
    void SysWrite(uint32_t off, uint32_t val, int size) {
        sys.Write(off, val, size);
        if (off == 0x04 && (val & 1)) {
            if (debug::Value("pad.debug")) std::fprintf(stderr, "[sys] soft reset -> RAM boot\n");
            romMapped = false;
            cpu.InvalidateTLB();
            if (jit) jit->FlushAll("GamePad soft reset");
            resetRequest = true;
            cpu.resetRequest = true;
        }
    }

    // ------------------------------------------------------------ interrupt controller (soc/interrupt_controller.h)
    soc::InterruptController intc;

    void Raise(int n) override {
        {   // debug only (pad.irq): each line's first raising
            static const bool lg = debug::Value("pad.irq") != nullptr; static uint64_t seen;
            if (lg && n < 64 && !(seen & (1ull << n))) { seen |= 1ull << n; std::fprintf(stderr, "[ic] line %d raised for the first time\n", n); }
        }
        intc.Raise(n); irqLine = intc.Asserted();
    }
    // An access to one of the chip family's shared blocks (src/soc). They take whole words: a narrower write is
    // merged into the word the block keeps there, or, where it keeps none, given as it came.
    template <class B> uint32_t BlockRead(B& block, uint32_t off, int size) {
        const uint32_t w = block.Read(off & ~3u);
        irqLine = intc.Asserted();
        return size == 4 ? w : size == 2 ? (w >> ((off & 2) * 8)) & 0xffff : (w >> ((off & 3) * 8)) & 0xff;
    }
    template <class B> void BlockWrite(B& block, uint32_t off, uint32_t val, int size) {
        uint32_t w = val, kept;
        if (size != 4 && block.Kept(off & ~3u, kept)) {
            const int sh = int(off & (size == 2 ? 2u : 3u)) * 8; const uint32_t mask = (size == 2 ? 0xffffu : 0xffu) << sh;
            w = (kept & ~mask) | ((val << sh) & mask);
        }
        block.Write(off & ~3u, w);
        irqLine = intc.Asserted();
    }

    // ------------------------------------------------------------ timers (soc/timer.h)
    // ASSUMPTION: the free-running "1 MHz" counter (+0x08) really ticks at 9973/10000 MHz. The firmware's clock
    // sync (LVC 0x1cd4e, called for every report of the network's clock) adds elapsed*27/9973 to it each time
    // before comparing it with the console's clock. At exactly 1 MHz the GamePad's clock runs 0.27% fast and
    // saw-tooths up to 8 ms (the hard-resync threshold) ahead of the console.
    soc::Timer timer{ now, intc, 9973, 10000 };
    // The sound input, where the codec's microphone side comes in: the block the DRH has at the same place
    // (soc/sound_in.h), by the firmware's driver (drvacapt, 0x1f3c-0x2a12): control 0xF0005444, period
    // 0xF0005448, ring 0xF00054A0-AC, events 0xF00054C0-C8, the period interrupt on line 24. Line 30, which
    // the same driver also takes, is something else (gamepad/sound.h).
    soc::SoundIn mic{ now, *this, intc, 24 };

    // ------------------------------------------------------------ the camera
    // The video input (0xF0009000, line 20) and the H.264 encoder (0xF0008440, line 17; tables 0xF0008800;
    // engine 0xF0008C00, shared with the decoder) are the block the DRH has, driven by the same driver
    // (drvvcapt, 0x13778-0x17376): console/drh/video.h. Here the input is the camera sensor: 640 x 480.
    // ASSUMPTIONS: the input's frame event comes with each picture of the sensor, so only while the sensor is
    // awake (its register 0x0E bit 3 clear: the firmware writes E0 to wake it, E8 for sleep); the sensor's
    // rate is 60 a second over (register 0x11 + 1) (the firmware writes 01 and 03 for its two rates).
    // STAND-IN: the sensor gives the picture it is handed from outside (the host's camera), or black.
    console::DrhVideo camera{ 640, 480, "gamepad" };
    std::vector<uint8_t> cameraPicture;       // 640 x 480 R G B x, when one has been given
    uint64_t cameraNext = 0;
    bool SensorAwake() const { return cameraWoken; }
    bool cameraWoken = false;
    void CameraLines() {
        if (camera.edge) { camera.edge = false; intc.Rearm(20); intc.Rearm(17); }
        intc.Level(20, camera.Line20()); intc.Level(17, camera.Line17());
        irqLine = intc.Asserted();
    }
    template <uint32_t Base> uint32_t CameraRead(uint32_t off, int size) {
        const uint32_t w = camera.Read(Base + (off & ~3u));
        CameraLines();
        return size == 4 ? w : size == 2 ? (w >> ((off & 2) * 8)) & 0xffff : (w >> ((off & 3) * 8)) & 0xff;
    }
    template <uint32_t Base> void CameraWrite(uint32_t off, uint32_t val, int size) {
        uint32_t w = val;
        if (size != 4) {
            const int sh = int(off & (size == 2 ? 2u : 3u)) * 8; const uint32_t mask = (size == 2 ? 0xffffu : 0xffu) << sh;
            w = (camera.Read(Base + (off & ~3u)) & ~mask) | ((val << sh) & mask);
        }
        camera.Write(Base + (off & ~3u), w);
        CameraLines();
    }
    void CameraTick() {
        // (the sensor counts as woken once the firmware has written its wake value; before its set-up the
        // register reads 0, which is not "awake")
        if (i2c.CameraRegister(0x0E) == 0xE0) cameraWoken = true; else if (i2c.CameraRegister(0x0E) & 0x08) cameraWoken = false;
        if (now >= camera.due) { camera.Publish(); CameraLines(); }
        if (!SensorAwake()) { cameraNext = 0; return; }
        if (now < cameraNext) return;
        const uint32_t div = uint32_t(i2c.CameraRegister(0x11) & 0x3F) + 1u;
        cameraNext = (cameraNext ? cameraNext : now) + uint64_t(1801800u) * div;       // 108 MHz over 59.94, times the divider
        camera.Frame(cameraPicture.empty() ? nullptr : cameraPicture.data(), 640 * 4);
        CameraLines();
    }

    // ------------------------------------------------------------ SPI (soc/spi.h) and what is on its bus
    // Three chips share the bus; the firmware takes one by pulling its select pin (a GPIO) low.
    soc::Spi spi{ *this, intc, 6 };
    soc::SpiDevice* flash = nullptr;
    soc::SpiDevice* uic = nullptr;
    Nfc* nfc = nullptr;

    bool PinLow(uint32_t addr) {
        const uint32_t v = misc[addr - 0xf0000000];
        return (v & 0x200) && !(v & 0x100);
    }
    soc::SpiDevice* Selected() {
        if (PinLow(0xf00050fc)) return uic;
        if (PinLow(0xf0005108)) return flash;
        if (PinLow(0xf0005104)) return nfc;
        uint32_t n = 0; spi.Kept(0x24, n);           // no pin low: the controller's own choice of chip
        return (n & 0xff) == 1 ? flash : (n & 0xff) == 2 ? uic : (n & 0xff) == 3 ? static_cast<soc::SpiDevice*>(nfc) : nullptr;
    }
    void Select(bool active) override { if (soc::SpiDevice* d = Selected()) d->Select(active); }
    void Send(uint8_t b) override {
        if (soc::SpiDevice* d = Selected()) d->Send(b);
        else std::fprintf(stderr, "[spi] %02x sent with no chip selected\n", b);
    }
    uint8_t Receive() override { soc::SpiDevice* d = Selected(); return d ? d->Receive() : 0xff; }

    // ------------------------------------------------------------ DMA (soc/dma.h)
    // A serial port as the DMA block's device: the bytes leave at the port's bit rate, and the channel reports
    // the end when the last one has gone. A channel that receives gets what has arrived at the port and waits
    // for the rest. (The infrared port, port 2, is used this way: uart.h.)
    struct PortDevice final : soc::DmaDevice {
        Uart* uart = nullptr; int port = 0;
        void FromMemory(const uint8_t* data, uint32_t length) override { for (uint32_t i = 0; i < length; i++) uart->SendByte(port, data[i]); }
        uint32_t ToMemory(uint8_t* data, uint32_t length) override { return uart->Receive(port, data, length); }
        uint64_t Takes(uint32_t length) const override { return uart->SendCycles(port, length); }
    };
    PortDevice ports[3];
    soc::Dma dma{ now, *this, intc, "gamepad" };
    uint8_t* Pointer(uint32_t address, uint32_t length) override {
        return (address < kRamSize && length <= kRamSize - address) ? ram.data() + address : nullptr;
    }

    // ------------------------------------------------------------ SD host (soc/sd_host.h)
    // ASSUMPTION: the capability word (50 MHz clock, 1 KiB blocks, high speed, 3.3 V).
    soc::SdHost sdHost{ wifi.Card(), *this, 0x01a132b2u, "gamepad" };
    void SdLine() { intc.Level(2, sdHost.InterruptLine()); irqLine = intc.Asserted(); }

    // ------------------------------------------------------------ running
    void Tick(int cycles) {
        now += uint64_t(cycles);
        timer.Advance(); irqLine = intc.Asserted();
        dma.Advance();
        mic.oneChannel = sound.OutControl() & 0x20u;
        mic.Advance(); irqLine = intc.Asserted();
        CameraTick();
        wifi.Tick(); SdLine();
        sound.Tick(cycles);
        lcd.Tick(cycles);
        decoder.Tick(cycles);
        uart.Tick();
        {   // the NFC chip's interrupt line: an input pin, low while the chip has something to be read
            uint32_t& p = misc[0x510c];
            if (!(p & 0x200)) p = nfc->InterruptLow() ? p & ~0x100u : p | 0x100u;
        }
    }

    // Runs up to `n` instructions; returns the clock periods that went by.
    int RunProcessor(int n) {
        const bool debugActive = hashFile != nullptr || sampling || printTrace ||
                                 tracePc[0] != 0xFFFFFFFFu || cpu.watchWrite != 0;
        if (jit && !debugActive) {
            int done = 0;
            while (done < n) {
                if (__builtin_expect(resetRequest || cpu.resetRequest, 0)) {
                    resetRequest = false;
                    cpu.Reset(0);
                    jit->FlushAll("GamePad reset");
                }
                cpu.TakeInterrupt();
                if (cpu.waiting) {
                    if (irqLine) cpu.waiting = false;
                    else return n;                               // asleep: the time goes by
                }
                const int rem = n - done;
                if (rem >= 64) {
                    const uint32_t ran = jit->Run(cpu, uint32_t(rem - 63));
                    done += int(ran ? ran : 1u);
                } else {
                    cpu.Execute();
                    done++;
                }
            }
            return done;
        }
        int done = 0;
        while (done < n) {
            if (__builtin_expect(resetRequest, 0)) { resetRequest = false; cpu.Reset(0); }
            cpu.TakeInterrupt();
            if (cpu.waiting) {
                if (irqLine) cpu.waiting = false;
                else return n;                                   // asleep: the time goes by
            }
            const uint32_t pc = cpu.r[15];
            if (__builtin_expect(hashFile != nullptr, 0)) HashStep(pc);
            if (__builtin_expect(sampling, 0) && !(++sampleN & 1023)) Sample(pc);
            if (__builtin_expect(pc == tracePc[0] || pc == tracePc[1] || pc == tracePc[2] || pc == tracePc[3], 0)) TracePc(pc);
            // Debug only (pad.print): the firmware's own printf, by its address in this firmware version.
            if (pc == 0x000533d8u) { if (printTrace) FirmwarePrint(0, "fw"); }
            else if (pc == 0x0004a3a8u) { if (printTrace) FirmwarePrint(1, "fw2"); }
            cpu.Execute();
            done++;
        }
        return done;
    }

    // ------------------------------------------------------------ debug aids
    // pad.cpu.hash=file: a running hash of every instruction's address and registers, written each 2^20
    // instructions for the first 2^28: two processor models given the same program and devices must print the same.
    FILE* hashFile = nullptr; uint64_t hashN = 0, hashV = 1469598103934665603ull;
    void HashStep(uint32_t pc) {
        uint64_t h = hashV;
        h = (h ^ pc) * 1099511628211ull; h = (h ^ cpu.cpsr) * 1099511628211ull;
        for (int i = 0; i < 15; i++) h = (h ^ cpu.r[i]) * 1099511628211ull;
        hashV = h;
        if (!(++hashN & 0xFFFFF)) {
            std::fprintf(hashFile, "%llu %016llx pc %08x\n", (unsigned long long)hashN, (unsigned long long)h, pc); std::fflush(hashFile);
            if (hashN >> 28) { std::fclose(hashFile); hashFile = nullptr; }
        }
    }

    // pad.pc.sample=1: the 25 hottest 64-byte spots of the whole run on stderr; pad.pc.sample=FROM-TO (emulated ms):
    // only that window, and with pad.pc.sample.file=f every spot ("pc count" lines) into f, for a profile by function.
    static constexpr int kSpots = 4096;
    uint32_t spotPc[kSpots] = {}, spotCount[kSpots] = {}; unsigned sampleN = 0; bool sampling = false; double sampleFrom = -1, sampleTo = 1e18;
    void Sample(uint32_t pc) {
        const double ms = now / 108000.0;
        if (ms < sampleFrom || ms >= sampleTo) return;
        uint32_t k = pc & ~0x3Fu, h = (k >> 6) % kSpots;
        for (int i = 0; i < kSpots; i++, h = (h + 1) % kSpots) {
            if (spotPc[h] == k) { spotCount[h]++; return; }
            if (!spotCount[h]) { spotPc[h] = k; spotCount[h] = 1; return; }
        }
    }
    void PrintSamples() {
        if (!sampling) return;
        if (const char* fn = debug::Value("pad.pc.sample.file")) {
            if (FILE* f = std::fopen(fn, "w")) { for (int i = 0; i < kSpots; i++) if (spotCount[i]) std::fprintf(f, "%08x %u\n", spotPc[i], spotCount[i]); std::fclose(f); }
            return;
        }
        for (int t = 0; t < 25; t++) {
            int best = -1;
            for (int i = 0; i < kSpots; i++) if (spotCount[i] && (best < 0 || spotCount[i] > spotCount[best])) best = i;
            if (best < 0) break;
            std::fprintf(stderr, "[pcs] %08x %u\n", spotPc[best], spotCount[best]); spotCount[best] = 0;
        }
    }

    // pad.pc.trace=<hex address>: the registers and the return addresses on the stack at each arrival there.
    uint32_t tracePc[4] = { 0xFFFFFFFFu, 0xFFFFFFFFu, 0xFFFFFFFFu, 0xFFFFFFFFu };   // up to four, separated by commas
    void TracePc(uint32_t pc) {
        std::fprintf(stderr, "[tracepc] %08x r0=%08x r1=%08x r2=%08x r3=%08x r4=%08x r5=%08x lr=%08x\n", pc, cpu.r[0], cpu.r[1], cpu.r[2], cpu.r[3], cpu.r[4], cpu.r[5], cpu.r[14]);
        std::fprintf(stderr, "[tracepc] stack:");
        for (int k = 0; k < 96; k++) { const uint32_t w = Peek32(cpu.r[13] + 4 * k); if ((w & 1) && w > 0x1000 && w < 0xc0000) std::fprintf(stderr, " %x", w); }
        std::fprintf(stderr, "\n");
    }

    // pad.print: the text of the firmware's own printf (compiled to nothing in the shipped firmware
    // but still called), with the format in register `formatReg` and the arguments after it.
    const bool printTrace = debug::Value("pad.print") != nullptr;
    void ReadString(uint32_t va, char* out, int max) {
        int i = 0;
        for (; i < max - 1; i++) {
            const uint32_t w = Peek32((va + i) & ~3u);
            const char ch = char(w >> (((va + i) & 3) * 8));
            if (!ch) break;
            out[i] = ch;
        }
        out[i] = 0;
    }
    void FirmwarePrint(int formatReg, const char* tag) {
        char fmt[512], out[1024]; int o = 0;
        ReadString(cpu.r[formatReg], fmt, sizeof fmt);
        int argi = formatReg + 1;
        const uint32_t sp = cpu.r[13];
        auto next = [&]() -> uint32_t { const uint32_t v = argi <= 3 ? cpu.r[argi] : Peek32(sp + 4 * (argi - 4)); argi++; return v; };
        for (char* p = fmt; *p && o < 900; p++) {
            if (*p != '%') { out[o++] = *p; continue; }
            char spec[16]; int n = 0; spec[n++] = '%'; p++;
            while (*p && std::strchr("-+ #0123456789.l", *p) && n < 12) { if (*p != 'l') spec[n++] = *p; p++; }
            if (!*p) break;
            const char cv = *p;
            if (cv == '%') { out[o++] = '%'; continue; }
            spec[n++] = (cv == 'p') ? 'x' : cv; spec[n] = 0;
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wformat-nonliteral"
            if (cv == 's') { char s[256]; ReadString(next(), s, sizeof s); o += std::snprintf(out + o, 1024 - o, spec, s); }
            else if (cv == 'd' || cv == 'i') o += std::snprintf(out + o, 1024 - o, spec, int(next()));
            else o += std::snprintf(out + o, 1024 - o, spec, next());
#pragma clang diagnostic pop
            if (o > 1000) o = 1000;
        }
        out[o] = 0;
        while (o && (out[o - 1] == '\n' || out[o - 1] == '\r')) out[--o] = 0;
        std::fprintf(stderr, "[%s] %s\n", tag, out);
    }
};

Soc::Soc(const uint8_t* bootRom) : impl_(new Impl(bootRom)) {}
Soc::~Soc() = default;

bool Soc::BootFromFlash(const uint8_t* flash, size_t size) {
    if (!flash || size < 0x100040u) return false;
    auto le32 = [](const uint8_t* p) -> uint32_t {
        return uint32_t(p[0]) | (uint32_t(p[1]) << 8) | (uint32_t(p[2]) << 16) | (uint32_t(p[3]) << 24);
    };
    const uint8_t sel = flash[0x00F000u];
    const uint32_t candidates[3] = {
        (sel == 1u) ? 0x1C00000u : 0x0100000u,
        0x0100000u,
        0x0500000u
    };
    for (uint32_t vol : candidates) {
        if (size_t(vol) + 0x40u > size) continue;
        if (std::memcmp(flash + vol + 8u, "INDX", 4) != 0) continue;
        const uint32_t tblSz = le32(flash + vol + 4u);
        for (uint32_t i = 0; i < tblSz / 16u && size_t(vol) + i * 16u + 16u <= size; i++) {
            const uint8_t* e = flash + vol + i * 16u;
            if (std::memcmp(e + 8, "LVC_", 4) == 0) {
                const uint32_t off = le32(e);
                const uint32_t len = le32(e + 4);
                if (size_t(vol) + off + len <= size && len <= kRamSize) {
                    std::memset(impl_->ram.data(), 0, kRamSize);
                    std::memcpy(impl_->ram.data(), flash + vol + off, len);
                    // Boot handoff record at 0x003FFFC0..0x003FFFFF left by the GamePad SPL before
                    // soft-resetting into LVC_: +0x3C (0x003FFFFC) carries the UIC boot state (0x2F).
                    const uint32_t uicState = 0x2Fu;
                    std::memcpy(impl_->ram.data() + 0x003FFFFCu, &uicState, 4);
                    // Hardware register state left by the GamePad boot ROM + SPL before soft-resetting
                    // into LVC_: system clocks, timer prescalers/enable, SPI chip-select GPIO defaults.
                    impl_->Write32(0xF0000000u, 0x00001000u);
                    impl_->Write32(0xF0000008u, 0x00000009u);
                    impl_->Write32(0xF000000Cu, 0x0000000Du);
                    impl_->Write32(0xF0000010u, 0x005E8000u);
                    impl_->Write32(0xF0000014u, 0x00000005u);
                    impl_->Write32(0xF0000018u, 0x000001FEu);
                    impl_->Write32(0xF000001Cu, 0x0000006Cu);
                    impl_->Write32(0xF0000020u, 0x000001FEu);
                    impl_->Write32(0xF0000024u, 0x000000BCu);
                    impl_->Write32(0xF0000028u, 0x00000024u);
                    impl_->Write32(0xF000002Cu, 0x000003A1u);
                    impl_->Write32(0xF0000030u, 0x00000003u);
                    impl_->Write8 (0xF0000400u, 0x5Fu);
                    impl_->Write32(0xF0000410u, 0x00000003u);
                    impl_->Write32(0xF0000418u, 0x00000031u);
                    impl_->Write32(0xF0000420u, 0x00000023u);
                    impl_->Write32(0xF0000428u, 0x0000007Cu);
                    impl_->Write32(0xF0000800u, 0x00001001u);
                    impl_->Write32(0xF0000814u, 0x0000005Cu);
                    impl_->Write32(0xF0004404u, 0x00000307u);
                    impl_->Write32(0xF0004418u, 0x00000300u);
                    impl_->Write32(0xF0004424u, 0x00000001u);
                    impl_->Write32(0xF00050C4u, 0x00000200u);
                    impl_->Write32(0xF00050C8u, 0x00000200u);
                    impl_->Write32(0xF00050CCu, 0x00000200u);
                    impl_->Write32(0xF00050D0u, 0x00000200u);
                    impl_->Write32(0xF00050ECu, 0x00008001u);
                    impl_->Write32(0xF00050F0u, 0x00000001u);
                    impl_->Write32(0xF00050F4u, 0x00008001u);
                    impl_->Write32(0xF00050F8u, 0x00008001u);
                    impl_->Write32(0xF00050FCu, 0x00008001u);
                    impl_->Write32(0xF0005108u, 0x00000300u);
                    impl_->romMapped = false;
                    impl_->cpu.Reset(0);
                    if (impl_->jit) impl_->jit->FlushAll("GamePad LVC load");
                    return true;
                }
            }
        }
    }
    return false;
}
Services& Soc::Bus() { return *impl_; }
void Soc::Connect(soc::SpiDevice& flash, soc::SpiDevice& uic, Nfc& nfc) { impl_->flash = &flash; impl_->uic = &uic; impl_->nfc = &nfc; }
Lcd& Soc::Screen() { return impl_->lcd; }
int Soc::ScreenLight() const { return impl_->i2c.ScreenLight(); }
bool Soc::ScreenSaving() const { return impl_->i2c.ScreenSaving(); }
// The rumble motor: pin 4 of the firmware's pin table (0xF0005114), an output driven high. The firmware sets it
// when a sound packet from the console carries the rumble flag and lets it fall a little after the last such
// packet (0x22136, 0x22108). That this pin is the motor is taken from that use alone.
bool Soc::Rumbling() const { const uint32_t v = impl_->misc[0x5114]; return (v & 0x200) && (v & 0x100); }
// The Sensor Bar lights (the infrared lights beside the camera that a Wii Remote aims by): pin 5 of the
// firmware's pin table (0xF0005118), an output. The console's command for them (the firmware's 0x22690) drives
// it high for "on" and low for "off" (0xa16c sets or clears the pin's level bit, 8).
// ASSUMPTION: that the lights are lit while the pin is high; the board between pin and lights is not known.
bool Soc::SensorBarOn() const { const uint32_t v = impl_->misc[0x5118]; return (v & 0x200) && (v & 0x100); }
Sound& Soc::Speaker() { return impl_->sound; }
// The sensor is a chip of its own: it gives pictures while it is awake, whether the video input takes them or
// not (the firmware switches the input off and on again for every key frame it is asked for).
bool Soc::CameraOn() const { return impl_->SensorAwake(); }
void Soc::Camera(const uint8_t* rgbx) {
    if (!rgbx) { impl_->cameraPicture.clear(); return; }
    impl_->cameraPicture.assign(rgbx, rgbx + 640 * 480 * 4);
}
bool Soc::MicrophoneOn() const { return impl_->mic.Running(); }
void Soc::Microphone(const int16_t* samples, int count) {
    // The codec's side of it: nothing comes while its converter is off or muted (page 0, 0x51 bit 7 on, 0x52
    // bit 7 mute: the firmware's mute routine, 0x1342). STAND-IN: its gain settings are not applied.
    const bool live = (impl_->i2c.CodecRegister(0, 0x51) & 0x80) && !(impl_->i2c.CodecRegister(0, 0x52) & 0x80);
    if (live) { impl_->mic.PushOne(samples, count); return; }
    int16_t zero[256] = {};
    for (; count > 0; count -= 256) impl_->mic.PushOne(zero, count < 256 ? count : 256);
}
Wifi& Soc::Radio() { return impl_->wifi; }
void Soc::PrintSamples() { impl_->PrintSamples(); }

void Soc::Run(int cycles) {
    // The blocks are moved on after at most 1000 instructions.
    impl_->targetNow += uint64_t(cycles);
    while (impl_->now < impl_->targetNow) {
        const uint64_t rem = impl_->targetNow - impl_->now;
        const int k = impl_->RunProcessor(rem < 1000 ? int(rem) : 1000);
        impl_->Tick(k);
    }
}

void Soc::PrintState(FILE* to, double seconds) {
    Impl& p = *impl_;
    std::fprintf(to, "[gp] %.0f s pc %08x lr %08x cpsr %08x waiting %d irq line %d pending %016llx stack:", seconds, p.cpu.curPc, p.cpu.r[14], p.cpu.cpsr, int(p.cpu.waiting), int(p.irqLine), (unsigned long long)p.intc.Pending());
    for (int i = 0, k = 0; i < 80 && k < 10; i++) { const uint32_t v = p.Peek32(p.cpu.r[13] + i * 4); if ((v & 1) && v > 0x8000 && v < 0xc0000) { std::fprintf(to, " %x", v); k++; } }
    std::fprintf(to, "\n");
}

} // namespace gamepad
