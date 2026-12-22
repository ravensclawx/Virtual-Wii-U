// See debug.h.
#include "debug/switches.h"
#include <cstdlib>
#include <cstring>
#include <string>

namespace debug {

namespace {

struct Switch { const char* name; const char* help; };

// Sorted by name.
const Switch kSwitches[] = {
    { "arm.syscalls", "=N,N..: IOSU's system calls, by class number" },
    { "arm.syscalls.late", "with arm.syscalls, only after the system has started" },
    { "arm.syslog", "print IOSU's own log text" },
    { "arm.watch", "=HEX,HEX..: print the registers when Starbuck reaches an address" },
    { "arm.wwatch", "=HEX: print Starbuck's writes to that word" },
    { "audio.format", "changes of the sound output's format: the audio interface, the DSP's output registers" },
    { "audio.stats", "once a second, how the sound path keeps up" },
    { "audio.trace", "the sound DSP's interface" },
    { "audio.tv.wav", "=FILE: write what the console's TV output plays there (six channels; two-channel sound in the first two)" },
    { "boot.pm", "=HEX: the power-on flags the boot chain hands to IOSU (experiments)" },
    { "bt.off", "no Bluetooth module on the bus" },
    { "bt.passthrough", "pass through a host USB Bluetooth adapter on OHCI" },
    { "bt.port", "=C:P: the USB controller and port the Bluetooth module is on (experiments)" },
    { "bt.trace", "the Bluetooth module: commands, events and data" },
    { "drh.ain", "the DRH's sound input" },
    { "drh.air", "the DRH's Wi-Fi chip and the air" },
    { "drh.pc.dump", "=HEX: with drh.pc.trace, print the memory at that address too" },
    { "drh.pc.sample", "where the DRH's processor is, sampled" },
    { "drh.pc.trace", "=HEX,HEX..: print the registers when the DRH's firmware reaches an address" },
    { "drh.pc.trace.r2", "=HEX: with drh.pc.trace, only calls whose third argument is at least that" },
    { "drh.print", "the DRH firmware's own debug text" },
    { "drh.trace", "the DRH's flash and Wi-Fi chip, and the registers its model only stores" },
    { "drh.usb", "the DRH's USB side" },
    { "drh.vcapt", "the DRH's video input and encoder registers (=start: from power-on)" },
    { "drh.video", "the DRH's video encoder" },
    { "drh.video.dump", "=FILE: write the H.264 stream the DRH sends there" },
    { "drh.wwatch", "=HEX: print the DRH's writes to that word" },
    { "dsp.profile", "where the sound DSP's program spends its time" },
    { "dump.dir", "=FOLDER: where debug dumps go (default: Virtual-Wii-U in the temporary folder)" },
    { "gpio.trace", "changes of Latte's output pins" },
    { "gpu.build.locked", "keep the guest processors off the graphics registers while the host builds a shader" },
    { "gpu.display.trace", "writes to the display controller's registers" },
    { "gpu.dump", "=N: write N draws (shaders, state, vertices) to the debug folder" },
    { "gpu.dump.cb", "=HEX: with gpu.dump, start at the first draw into the target at that address" },
    { "gpu.dump.from", "=N: with gpu.dump, start at draw N" },
    { "gpu.dump.targets.at", "=N: write the render targets to the debug folder at draw N" },
    { "gpu.dump.vs", "=HEX: with gpu.dump, start at the first draw with that vertex shader" },
    { "gpu.dump.vtx", "=N: with gpu.dump, how many vertices of a draw are written (default 8)" },
    { "gpu.flip.times", "the time of every picture shown" },
    { "gpu.nocull", "draw without culling (experiments)" },
    { "gpu.nodepth", "draw without the depth test (experiments)" },
    { "gpu.noloadreg", "ignore register restores in the command stream (experiments)" },
    { "gpu.nomeshcache", "convert vertex data anew for every draw" },
    { "gpu.profile", "time spent in the parts of the renderer" },
    { "gpu.ranges", "report the vertex ranges of some draws" },
    { "gpu.screenspace", "take draws with no viewport transform as given in window coordinates (experiment)" },
    { "gpu.shader.blits", "send clears and copies through the shader path (broken)" },
    { "gpu.shader.errsrc", "with a shader that does not compile, also print its source" },
    { "gpu.shader.salt", "=TEXT: change the key of the shader cache, so that everything is built anew" },
    { "gpu.stats", "counts of draws, pipelines and uploads" },
    { "gpu.sync", "run the graphics chip's command stream on the processor's thread" },
    { "gpu.sync.flush", "wait for the host GPU after every flush" },
    { "gpu.tex.log", "texture uploads (=HEX: only the texture at that address)" },
    { "hitch", "once a second, where host time went (tools/frame_stats.py reads it)" },
    { "i2c.trace", "the console's I2C buses" },
    { "jit.ahead", "=0: do not translate the blocks a block jumps to ahead of time" },
    { "jit.arm.off", "run Starbuck in the interpreter" },
    { "jit.async", "=1: translate PowerPC blocks on another thread" },
    { "jit.counts", "count how often each translated PowerPC block runs" },
    { "jit.disasm", "=FILE: write the PowerPC code of translated blocks there" },
    { "jit.disasm.from", "=N: with jit.disasm, start after N blocks (default 200000)" },
    { "jit.dsp.off", "run the sound DSP in the interpreter" },
    { "jit.dsp.verify", "run the sound DSP in both and compare" },
    { "jit.dump.at", "=HEX: with jit.dump.pc, the address whose surroundings are printed" },
    { "jit.dump.pc", "with jit.stats, =HEX: print registers and code when the PowerPC block at that address is hot" },
    { "jit.nocache", "keep the PowerPC guest registers in memory in translated blocks (testing)" },
    { "jit.nofma", "PowerPC multiply-adds in the interpreter even when the host has FMA3 (testing)" },
    { "jit.off", "run all processors in their interpreters" },
    { "jit.perfmap", "Linux: name the translated blocks for perf (/tmp/perf-PID.map)" },
    { "jit.stackpage", "=0: no short path for stack accesses in translated PowerPC code" },
    { "jit.stats", "counts from the translators, at the end and once a second" },
    { "jit.stress", "=N: every N PowerPC blocks, act as if the code cache were full (testing)" },
    { "jit.stress.nospaces", "with jit.stress, never act as if the address-space table were full" },
    { "jit.thumb.off", "leave Starbuck's Thumb code to the interpreter" },
    { "jit.warm", "=N: runs of a PowerPC block in the interpreter before it is translated" },
    { "lamps", "the status line (lamps and rumble motors) each time it changes" },
    { "net.trace", "the made-up network behind the console's Wi-Fi chip" },
    { "odd.trace", "every command to the disc drive, with its data" },
    { "pad.air", "the frames from the console" },
    { "pad.air.stat", "once a second, datagrams from the console by UDP port" },
    { "pad.audio.state", "the sound output: register changes and, once a second, what is played" },
    { "pad.audio.wav", "=FILE: write what the GamePad's loudspeaker plays there" },
    { "pad.camera", "the camera's video input and encoder: starts, stops, frames" },
    { "pad.camera.test", "a moving pattern at the GamePad's camera while it is switched on" },
    { "pad.cpu.hash", "=FILE: a running hash of the processor's state, to compare two builds" },
    { "pad.debug", "the first access to every register with no model, and more" },
    { "pad.flash", "every read of the flash, and who asked" },
    { "pad.flash.stack", "with pad.flash, the return addresses on the stack" },
    { "pad.i2c", "every I2C transfer" },
    { "pad.i2c.pc", "with pad.i2c, who is talking" },
    { "pad.ir", "the infrared port (what it is set to and what it sends) and the Sensor Bar lights" },
    { "pad.irq", "interrupt lines as they are first raised" },
    { "pad.lcd", "the screen controller's layer switches" },
    { "pad.lcd.frames", "=FROM-TO (ms): the pictures shown in that time" },
    { "pad.mic.tone", "a 440 Hz tone at the GamePad's microphone while it is switched on" },
    { "pad.mmio", "=HEX-HEX: every register access in that address range" },
    { "pad.mode", "=N: the start mode the button controller gives the firmware (experiments)" },
    { "pad.nfc", "the messages to and from the NFC chip" },
    { "pad.pace", "once a second, how the GamePad's time keeps to the network's clock" },
    { "pad.panel", "=panasonic: the other screen panel the firmware knows" },
    { "pad.pc.sample", "the firmware's hottest spots (=FROM-TO: only between those ms)" },
    { "pad.pc.sample.file", "=FILE: with pad.pc.sample, every spot goes there" },
    { "pad.pc.trace", "=HEX[,HEX...]: registers and return addresses each time the firmware reaches one of up to four addresses" },
    { "pad.print", "the firmware's own debug text" },
    { "pad.ramfill", "=BYTE: fill the RAM with it at power-on, to find memory never written" },
    { "pad.rumble", "the rumble motor going on and off" },
    { "pad.state", "once a second, what the processor is doing" },
    { "pad.uart", "the bytes the serial ports send" },
    { "pad.uart.pty", "put serial port 1 on a pseudo-terminal of the host" },
    { "pad.uart.pty.file", "=FILE: with pad.uart.pty, write the terminal's name there" },
    { "pad.uart.regs", "writes to the serial ports' registers" },
    { "pad.uic", "the commands to the button controller, but for the input report" },
    { "pad.uic.all", "every command to the button controller" },
    { "pad.uic.battery", "=1..6: the battery level the button controller reports, whatever the settings say" },
    { "pad.uic.poke", "=BYTE:MASK@FROM-TO (hex, ms): force bits in the input report" },
    { "pad.uic.stack", "with pad.uic, the return addresses on the stack" },
    { "pad.uic.subparam", "=N: the second start parameter the button controller hands the firmware" },
    { "pad.vdec", "the video decoder (=2: more)" },
    { "pad.wifi", "the Wi-Fi chip's commands, events and joins" },
    { "pad.wifi.debug", "every access to the Wi-Fi chip" },
    { "pad.wifi.tx.hdr", "the header bytes of the first data frames the firmware sends" },
    { "pad.wifi.tx.stack", "who sent the first data frames" },
    { "ppc.fault.dump", "=FOLDER: on the first user-mode null access, save the code around the caller and the stack" },
    { "ppc.timebase.div", "=N: the Espresso's clocks per tick of its time base (hardware: 20)" },
    { "prof", "=FILE: sample where the host threads are and write a profile there" },
    { "relaunch.trace", "what happens around a title switch" },
    { "rtc.trace", "the console's clock chip: every register read and written" },
    { "sd.trace", "the SD card slot: every command and the card's answer" },
    { "smc.trace", "the console's power controller: every register read and written" },
    { "test.drh.frames", "tests/drh_boot: feed pictures to the video input" },
    { "test.drh.host", "tests/drh_boot: play the console at the USB side" },
    { "test.drh.unknown", "tests/drh_boot: list the registers the model only stores" },
    { "tv.surround", "the television takes six-channel sound, whatever the setting says" },
    { "usb.drive.port", "=C:P: the USB 2.0 controller (0..2) and port (0..3) the USB drive is plugged into (experiments)" },
    { "usb.drive.trace", "the USB drive: every SCSI command" },
    { "usb.trace", "the USB host controllers and the USB requests IOSU is asked for" },
    { "uvd.trace", "the graphics chip's video decoder" },
    { "vwii.trace", "Wii mode register writes, request and interrupt state" },
};
constexpr int kCount = int(sizeof kSwitches / sizeof kSwitches[0]);

struct State {
    bool set[kCount] = {};
    std::string value[kCount];
    bool ok = true;
};

int Find(const char* name, size_t length) {
    int lo = 0, hi = kCount - 1;
    while (lo <= hi) {
        const int mid = (lo + hi) / 2;
        int c = std::strncmp(name, kSwitches[mid].name, length);
        if (!c && kSwitches[mid].name[length]) c = -1;
        if (!c) return mid;
        if (c < 0) hi = mid - 1; else lo = mid + 1;
    }
    return -1;
}

void Parse(State& s, const char* text) {
    for (const char* p = text; p && *p;) {
        while (*p == ' ' || *p == '\t' || *p == '\n') p++;
        if (!*p) break;
        const char* end = p; while (*end && *end != ' ' && *end != '\t' && *end != '\n') end++;
        const char* eq = static_cast<const char*>(std::memchr(p, '=', size_t(end - p)));
        const size_t n = size_t((eq ? eq : end) - p);
        const int i = Find(p, n);
        if (i < 0) { std::fprintf(stderr, "No debug switch is called '%.*s' (--debug-list prints them).\n", int(n), p); s.ok = false; }
        else { s.set[i] = true; s.value[i] = eq ? std::string(eq + 1, end) : std::string(); }
        p = end;
    }
}

State& TheState() {
    static State s = [] { State t; Parse(t, std::getenv("VIRTUAL_WII_U_DEBUG")); if (!t.ok) std::exit(2); return t; }();
    return s;
}

} // namespace

const char* Value(const char* name) {
    const int i = Find(name, std::strlen(name));
    if (i < 0) { std::fprintf(stderr, "debug::Value(\"%s\"): not in the table in debug.cpp\n", name); std::abort(); }
    const State& s = TheState();
    return s.set[i] ? s.value[i].c_str() : nullptr;
}

bool Set(const char* text) {
    State& s = TheState();
    s.ok = true;
    Parse(s, text);
    return s.ok;
}

void List(FILE* to) {
    for (const Switch& w : kSwitches) std::fprintf(to, "  %-22s %s\n", w.name, w.help);
}

} // namespace debug
