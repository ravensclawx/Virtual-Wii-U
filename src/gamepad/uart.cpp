#include <chrono>
#include <thread>
// See uart.h.
#include "debug/switches.h"
#include "gamepad/uart.h"
#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include "host/posix.h"
#if !defined(_WIN32)
#include <termios.h>
#endif
#include <vector>

namespace gamepad {

struct Uart::Impl {
    Services& soc;

    uint32_t regs[3][0x40 / 4] = {};
    int pty = -1, pty_slave = -1;     /* pad.uart.pty: UART1 on a pseudo-terminal of the host */
#define RXQ (1 << 20)
    std::vector<uint8_t> rxq = std::vector<uint8_t>(RXQ); uint32_t rx_head = 0, rx_n = 0;
    uint64_t tx_count = 0, rx_count = 0;

    void ReceivePoll(void) {
        if (pty < 0 || rx_n > RXQ - 4096) return;
        uint8_t buf[4096];
        ssize_t n = read(pty, buf, sizeof buf);
        for (ssize_t i = 0; i < n; i++) { rxq[(rx_head + rx_n) % RXQ] = buf[i]; rx_n++; }
        rx_count += n > 0 ? uint64_t(n) : 0;
    }

    uint8_t txbuf[4096] = {}; int tx_n = 0;
    void SendFlush(void) {
        int o = 0;
        while (o < tx_n) {
            ssize_t w = write(pty, txbuf + o, tx_n - o);
            if (w > 0) o += (int)w; else if (errno == EAGAIN || errno == EINTR) std::this_thread::sleep_for(std::chrono::microseconds(100)); else break;
        }
        tx_n = 0;
    }
    void SendByte(int ch, uint8_t b) {
        tx_count++;
        if (ch == kIr) { ir_sent.push_back(b); ir_total++; ir_quiet = 0; if (ir_sent.size() >= (1u << 16)) IrFlush(); }
        if (ch == 1 && pty >= 0) { txbuf[tx_n++] = b; if (tx_n == (int)sizeof txbuf) SendFlush(); }
        else if (debug::Value("pad.uart")) fputc(b, stderr);
    }

    /* ---- The infrared port (uart.h). What it sends is kept until the port has been quiet for a while and then
       shown (pad.ir); nothing is in front of the port, so nothing ever arrives at it. */
    static constexpr int kIr = 2, kIrLine = 5;
    const bool ir_trace = debug::Value("pad.ir") != nullptr;
    std::vector<uint8_t> ir_sent; uint64_t ir_total = 0; int ir_quiet = 0;
    /* The remote-control set-up (mode bits 1..0 = 3): the bytes are not framed; each bit, most significant
       first, is one period of the carrier, with the light pulsing through it (1) or dark (0). Seen with the TV
       Remote: 223/31290 and +0x24 = 3, a 38.01 kHz carrier; the firmware sends pieces of 512 bytes, 107.8 ms
       each, the frame period of the common remote-control codes. */
    bool IrRemote(void) const { return (regs[kIr][0x3c / 4] & 3) == 3; }
    double IrBitSeconds(void) const {
        const uint32_t *r = regs[kIr];
        if (!r[0x28 / 4] || !r[0x2c / 4]) return 0;
        const double clock = kPortClockHz * r[0x28 / 4] / r[0x2c / 4];
        return (IrRemote() ? (r[0x24 / 4] ? r[0x24 / 4] : 1) : 16) / clock;
    }
    void IrFlush(void) {
        if (ir_trace && !ir_sent.empty()) {
            const uint32_t *r = regs[kIr];
            const double bit = IrBitSeconds();
            if (IrRemote() && bit > 0) {
                /* The light's on and off times, as a remote-control receiver would see them. */
                fprintf(stderr, "[ir] remote-control light, %zu bytes, carrier %.0f Hz; on/off times in microseconds:", ir_sent.size(), 1 / bit);
                bool lit = true; uint32_t run = 0; int shown = 0;
                for (size_t i = 0; i < ir_sent.size() * 8; i++) {
                    const bool b = (ir_sent[i / 8] >> (7 - i % 8)) & 1;
                    if (i == 0 && !b) { fprintf(stderr, " 0"); shown++; lit = false; }
                    if (b == lit) { run++; continue; }
                    if (shown++ < 140) fprintf(stderr, " %.0f", run * bit * 1e6);
                    lit = b; run = 1;
                }
                if (shown++ < 140) fprintf(stderr, " %.0f", run * bit * 1e6);
                fprintf(stderr, "%s\n", shown > 140 ? " ..." : "");
            } else {
                fprintf(stderr, "[ir] sent %zu bytes (mode %x, %.0f bit/s, line control %x):", ir_sent.size(), r[0x3c / 4], bit > 0 ? 1 / bit : 0.0, r[0x14 / 4]);
                for (size_t i = 0; i < ir_sent.size() && i < 64; i++) fprintf(stderr, " %02x", ir_sent[i]);
                fprintf(stderr, "%s\n", ir_sent.size() > 64 ? " ..." : "");
            }
        }
        ir_sent.clear();
    }
    /* The port's interrupt request, as the driver's handler (0xd390) reads it: only "transmitter empty" can be
       pending, and is whenever it is enabled (what the port is given has gone by the time the processor looks:
       a DMA transfer to it ends when its last byte has, and a byte written by hand is taken as sent at once). */
    bool IrTxPending(void) const { return regs[kIr][0x08 / 4] & 2; }
    uint32_t Receive(int ch, uint8_t *data, uint32_t length) {
        if (ch != 1) return 0;                    /* nothing is connected to ports 0 and 2 */
        if (!rx_n) ReceivePoll();
        uint32_t n = 0;
        while (n < length && rx_n) { data[n++] = rxq[rx_head]; rx_head = (rx_head + 1) % RXQ; rx_n--; }
        return n;
    }

    uint32_t Read(uint32_t off, int size) {
        int ch = off / 0x40; uint32_t r = off & 0x3f;
        if (ch > 2) return 0;
        switch (r) {
        case 0x00:
            if (ch == 1) { if (!rx_n) ReceivePoll(); if (rx_n) { uint8_t b = rxq[rx_head]; rx_head = (rx_head + 1) % RXQ; rx_n--; return b; } }
            return 0;
        case 0x0c: if (ch == kIr) return IrTxPending() ? 2 : 1;   /* the infrared driver reads it as a 16550's */
                   return 2;                                       /* TX ready, nothing pending */
        case 0x1c: if (ch == 1 && !rx_n) ReceivePoll(); return (ch == 1 && rx_n ? 1 : 0) | 0x60;
        }
        return regs[ch][r / 4];
    }
    void Write(uint32_t off, uint32_t val, int size) {
        int ch = off / 0x40; uint32_t r = off & 0x3f;
        if (ch > 2) return;
        if (r == 0x04) { SendByte(ch, (uint8_t)val); if (ch == kIr && IrTxPending()) soc.Raise(kIrLine); return; }
        if (ch == kIr && ir_trace && regs[ch][r / 4] != val && r != 0x08 && r != 0x10) { IrFlush(); fprintf(stderr, "[ir] +%02x <- %x\n", r, val); }
        const bool was = ch == kIr && IrTxPending();
        regs[ch][r / 4] = val;
        if (ch == kIr && r == 0x08 && !was && IrTxPending()) soc.Raise(kIrLine);
        if (debug::Value("pad.uart.regs")) fprintf(stderr, "[uart%d] +%02x <- %08x pc=%08x\n", ch, r, val, soc.Pc());
    }

    /* How many processor cycles (108 MHz) the port takes to send n bytes.
       ASSUMPTION: the port counts a 16 MHz clock times (+0x28) / (+0x2C), sixteen counts to a bit and ten bits to
       a byte; in the infrared port's remote-control set-up (+0x24) counts to a bit and eight bits to a byte. It
       rests on two things in the firmware: the infrared driver's table of sixteen settings (0xafdcc), which
       this way gives the serial rates 115200, 96000, 72000, 57600 ... 3000 bit/s exactly, and the remote
       control's setting, which gives 38.01 kHz and makes its 512-byte pieces 107.8 ms long. 0 if not set. */
    static constexpr double kPortClockHz = 16000000.0;
    uint64_t SendCycles(int ch, uint32_t n) {
        if (ch > 2) return 0;
        uint32_t mul = regs[ch][0x28 / 4], div = regs[ch][0x2c / 4];
        if (!mul || !div) return 0;
        const bool remote = ch == kIr && IrRemote();
        const double bit = (remote ? (regs[ch][0x24 / 4] ? regs[ch][0x24 / 4] : 1) : 16) / (kPortClockHz * mul / div);
        return (uint64_t)(n * (remote ? 8 : 10) * bit * kClockHz);
    }
    int ticks = 0;
    void Tick(void) {
        if (++ticks >= 64) { ticks = 0; ReceivePoll(); if (tx_n) SendFlush(); }
        if (!ir_sent.empty() && ++ir_quiet >= 4096) IrFlush();
    }

    explicit Impl(Services& soc) : soc(soc) {
        soc.Map(0xf0004c00, 0xc0, "uart", [this](uint32_t off, int size) { return Read(off, size); }, [this](uint32_t off, uint32_t val, int size) { Write(off, val, size); });
        if (!debug::Value("pad.uart.pty")) return;
#if defined(_WIN32)
        fprintf(stderr, "[uart] pad.uart.pty: Windows has no pseudo-terminals; UART1 is not connected (use pad.uart to see what it sends)\n");
#else
        pty = posix_openpt(O_RDWR | O_NOCTTY);
        if (pty < 0 || grantpt(pty) || unlockpt(pty)) { perror("[uart] pty"); pty = -1; return; }
        const char *name = ptsname(pty);
        pty_slave = open(name, O_RDWR | O_NOCTTY);              /* keep one end open; raw mode */
        struct termios t; if (pty_slave >= 0 && !tcgetattr(pty_slave, &t)) { cfmakeraw(&t); tcsetattr(pty_slave, TCSANOW, &t); }
        fcntl(pty, F_SETFL, O_NONBLOCK);
        fprintf(stderr, "[uart] UART1 is on %s\n", name);
        FILE *f = debug::Value("pad.uart.pty.file") ? fopen(debug::Value("pad.uart.pty.file"), "w") : NULL;
        if (f) { fprintf(f, "%s\n", name); fclose(f); }
#endif
    }
    ~Impl() { if (pty >= 0) close(pty); if (pty_slave >= 0) close(pty_slave); }
};

Uart::Uart(Services& soc) : impl_(new Impl(soc)) {}
Uart::~Uart() = default;
void Uart::Tick() { impl_->Tick(); }
void Uart::SendByte(int port, uint8_t byte) { impl_->SendByte(port, byte); }
uint32_t Uart::Receive(int port, uint8_t* data, uint32_t length) { return impl_->Receive(port, data, length); }
uint64_t Uart::InfraredSent() const { return impl_->ir_total; }
uint64_t Uart::SendCycles(int port, uint32_t bytes) const { return impl_->SendCycles(port, bytes); }

} // namespace gamepad
