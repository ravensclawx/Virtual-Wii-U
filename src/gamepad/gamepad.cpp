// See gamepad.h. The GamePad inside the emulator's process: its thread, its power, and the hand-over of screen,
// sound and input.
#include "debug/switches.h"
#include "host/platform.h"
#include "gamepad/gamepad.h"
#include "air/air.h"
#include "air/world_clock.h"
#include "chips/serial_flash.h"
#include "gamepad/flash.h"
#include "gamepad/lcd.h"
#include "gamepad/nfc.h"
#include "gamepad/soc.h"
#include "gamepad/sound.h"
#include "gamepad/uic.h"
#include "gamepad/wifi.h"
#include <algorithm>
#include <cmath>
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <memory>
#include <mutex>
#include <pthread.h>
#include <thread>
#include <unistd.h>
#include <vector>

namespace gamepad {
namespace {

constexpr long long kClock = 108000000;
constexpr int kSlice = 100000;          // under a millisecond at a time, so the two ends of the air stay close

// ---- what outlives a restart of the system chip
FlashImage g_flash;                     // the flash chip's contents
std::string g_dir;                      // the folder of the GamePad's system files
std::shared_ptr<TagImage> g_tag;        // held across chip restarts
bool g_paced = true;
double g_onAfter = 0;
int g_startMode = 0;
bool g_startOff = false;

std::thread g_thread; bool g_started = false;
std::atomic<bool> g_stop{ false }, g_tagChanged{ false };
std::atomic<int> g_special{ -1 };
std::atomic<unsigned long long> g_cycles{ 0 };
std::mutex g_lock;                      // guards: g_want, g_screen, g_tag
UicInput g_want;
std::atomic<uint64_t> g_screenGeneration{0};
bool g_screenPowered = false; // Published with g_screen under g_lock.
uint8_t g_screen[kScreenWidth * kScreenHeight * 4];

// the loudspeaker: one writer (the GamePad's thread), one reader (the host's audio callback)
constexpr unsigned kSpeakerFrames = 16384;
int16_t g_speaker[kSpeakerFrames * 2];
std::atomic<unsigned> g_speakerW{ 0 }, g_speakerR{ 0 };

// ---- the device with its power on: every chip, built when the power comes and gone when it goes. Taking the
// power away and giving it back starts them from nothing, as on the real device (the UIC restarts the system
// chip this way when SYNC, TV or POWER is pressed, or when the console wakes the GamePad). The UIC itself keeps
// its power on the real device: what it holds across a restart is in g_uicKeep. What a person holds (buttons,
// the tag) and the flash's contents stay as well.
UicKeep g_uicKeep;
struct Powered {
    Soc soc{ nullptr };
    chips::SerialFlash flash{ g_flash.data, g_flash.dirty, 0xc2, 0x20, 0x19, "gamepad" };
    Uic uic;
    Nfc nfc{ soc.Bus() };

    explicit Powered(int mode) : uic(soc.Bus(), g_dir, g_flash.data.data(), mode, g_uicKeep) {
        soc.Connect(flash, uic, nfc);
        soc.Radio().SetWakeMemory(g_dir + "/gamepad_wifi_memory.bin");
        if (!soc.BootFromFlash(g_flash.data.data(), g_flash.data.size()))
            std::fprintf(stderr, "[gamepad] failed to locate LVC_ firmware in flash.bin\n");
        if (debug::Value("pad.flash")) flash.onRead = [this](uint32_t address, uint32_t count) {     // debug only: every read, and who asked
            Services& s = soc.Bus();
            std::fprintf(stderr, "[flash] read %08x +%x (pc %08x lr %08x", address, count, s.Pc(), s.Lr());
            if (debug::Value("pad.flash.stack")) {
                std::fprintf(stderr, "; stack");
                for (int i = 0; i < 40; i++) { const uint32_t v = s.Peek32(s.Sp() + i * 4); if ((v & 1) && v > 0x10000 && v < 0xc0000) std::fprintf(stderr, " %08x", v); }
            }
            std::fprintf(stderr, ")\n");
        };
        std::lock_guard<std::mutex> hold(g_lock);
        nfc.Tag(g_tag);
    }
    ~Powered() { air_clear(AIR_STATION); }
};
std::unique_ptr<Powered> g_on;

struct Pace { double wallOff = 0, airOff = 0, worldOff = 0, reported = 0; bool wallHave = false, airHave = false, worldHave = false; };
Pace g_pace;
bool g_powerReleased = false;

// A sleep of about this long (std::this_thread::sleep_for: on Windows usleep below a millisecond does not sleep).
void NapMicroseconds(double us) { std::this_thread::sleep_for(std::chrono::microseconds(static_cast<long long>(us))); }
double HostMicroseconds() { timespec ts; clock_gettime(CLOCK_MONOTONIC, &ts); return ts.tv_sec * 1e6 + ts.tv_nsec / 1e3; }

void PowerOff() { g_on.reset(); }
void PowerOn(int mode) {
    g_pace = Pace{};
    g_powerReleased = false;
    g_on = std::make_unique<Powered>(mode);
}

// Keeps the GamePad's time (cycles run so far) in step: with the network's clock when it has joined the
// console's network, else with the emulated world's clock (the console's time, however fast the host runs it),
// else, with no console running, with the host's clock. Sleeps when ahead; returns at once when behind.
void KeepPace(long long cycles) {
    Pace& pc = g_pace;
    Station& sta = g_on->soc.Radio().Radio();
    double host = HostMicroseconds(), emu = double(cycles) / (kClock / 1e6);
    uint64_t at; double atHost;
    sta.Poll();
    if (sta.Time(at, atHost) && host - atHost < 500000) {
        // The GamePad's place on the network's clock is its own time less a fixed amount. It never passes the
        // last clock message read: there it waits for the console (20 ms at most, then goes on a slice at a
        // time, so a stopped console slows it to a crawl and does not freeze it).
        bool fresh = !pc.airHave;
        if (!pc.airHave) { pc.airHave = true; pc.airOff = emu - double(at); }
        const double net = emu - pc.airOff;
        sta.Horizon(uint64_t(net)); sta.Poll(); sta.Time(at, atHost);
        // Waited time is read from the host's clock: a sleep can be far longer or shorter than asked
        // (Windows rounds short sleeps to nothing or to its timer tick).
        double waited = 0; const double w0 = HostMicroseconds();
        while (double(at) <= net && waited < 20000 && !g_stop.load()) { NapMicroseconds(200); waited = HostMicroseconds() - w0; sta.Poll(); sta.Time(at, atHost); }
        const double behind = double(at) - net;
        const uint64_t latest = air_latest_time();
        const double trueBehind = latest ? double(latest) - net : behind;
        static const bool log = debug::Value("pad.pace") != nullptr;
        if (log) {                                 // pad.pace: once a second, how far behind the network's clock (us)
            static double lo = 1e18, hi = -1e18, next, trueHi = -1e18; static int lost, waits;
            if (behind < lo) lo = behind;
            if (behind > hi) hi = behind;
            if (trueBehind > trueHi) trueHi = trueBehind;
            if (trueBehind > 200000) lost++;
            if (waited >= 20000) waits++;
            host = HostMicroseconds();
            if (host >= next) {
                std::fprintf(stderr, "[pace] head %.0f..%.0f us | TRUE behind %.1f ms | airQ sta=%u ap=%u | lost=%d waits=%d\n",
                             lo, hi, trueHi / 1000.0, air_depth(AIR_STATION), air_depth(AIR_ACCESS_POINT), lost, waits);
                lo = 1e18; hi = -1e18; trueHi = -1e18; next = host + 1e6;
            }
        }
        if (trueBehind > 200000) {
            // Fell far behind the console's live clock (e.g. host stall or camera open): snap clock forward
            // and let station.Poll() drain the backlog immediately instead of lagging permanently behind.
            const uint64_t snap = latest ? latest : at;
            pc.airOff = emu - double(snap);
            sta.Horizon(snap);
            sta.Poll();
            fresh = true;
        } else if (behind > 200000) {
            pc.airOff = emu - double(at);
            fresh = true;
        }
        // The Wi-Fi chip's report of the network's clock to the firmware, every 100 ms (ASSUMPTION: the period):
        // the GamePad's time less a fixed amount, so the firmware's clock and the network's never drift apart.
        if (fresh || emu - pc.reported >= 100000) { g_on->soc.Radio().AirTime(uint64_t(emu - pc.airOff)); pc.reported = emu; }
        pc.wallHave = pc.worldHave = false;
        return;
    }
    pc.airHave = false;
    if (world_clock_us()) {
        if (!pc.worldHave) { pc.worldHave = true; pc.worldOff = emu - double(world_clock_us()); }
        double waited = 0; const double w0 = HostMicroseconds();
        while (emu - pc.worldOff > double(world_clock_us()) && waited < 20000 && !g_stop.load()) { NapMicroseconds(200); waited = HostMicroseconds() - w0; }
        if (double(world_clock_us()) - (emu - pc.worldOff) > 200000) pc.worldOff = emu - double(world_clock_us());
        pc.wallHave = false;
        return;
    }
    pc.worldHave = false;
    if (!g_paced) return;
    if (!pc.wallHave) { pc.wallHave = true; pc.wallOff = emu - host; }
    double ahead = emu - pc.wallOff - host;
    if (ahead < -200000) { pc.wallOff = emu - host; ahead = 0; }
    if (ahead > 500) NapMicroseconds(ahead);
}

std::mutex g_cameraLock;
std::vector<uint8_t> g_cameraPicture;       // under g_cameraLock
bool g_cameraNew = false, g_cameraDark = true;
std::atomic<bool> g_cameraOn{ false };
std::atomic<bool> g_rumble{ false }, g_sensorBar{ false };

void GiveCamera() {
    const bool on = g_on->soc.CameraOn();
    if (on != g_cameraOn.load()) { g_cameraOn.store(on); std::printf("[gamepad] the camera is switched %s\n", on ? "on" : "off"); }
    // Debug (pad.camera.test): a moving pattern in place of a camera (=noise adds real-webcam-like sensor texture/motion).
    static const char* const testVal = debug::Value("pad.camera.test");
    static const bool test = testVal != nullptr;
    static const bool noisy = test && std::strcmp(testVal, "noise") == 0;
    if (test && on) {
        static std::vector<uint8_t> pic(size_t(kCameraWidth) * kCameraHeight * 4); static uint64_t last;
        const uint64_t n = Cycles() / 3600000u;                      // 30 a second
        if (n != last) {
            last = n;
            uint32_t rng = uint32_t(n * 2654435761u + 1u);
            for (int y = 0; y < kCameraHeight; y++) for (int x = 0; x < kCameraWidth; x++) {
                uint8_t* q = &pic[(size_t(y) * kCameraWidth + x) * 4];
                const bool box = unsigned(x - int(n * 4 % 560)) < 80u && unsigned(y - 200) < 80u;
                int r = box ? 255 : (x * 255 / kCameraWidth);
                int g = box ? 255 : (y * 255 / kCameraHeight);
                int b = box ? 0 : 128;
                if (noisy) {
                    rng = rng * 1664525u + 1013904223u;
                    const int d = int((rng >> 24) & 31) - 16;
                    const int wave = ((x ^ y ^ int(n * 3)) & 31) - 16;
                    r = std::clamp(r + d + wave, 0, 255);
                    g = std::clamp(g + d - wave, 0, 255);
                    b = std::clamp(b + d, 0, 255);
                }
                q[0] = uint8_t(r); q[1] = uint8_t(g); q[2] = uint8_t(b); q[3] = 255;
            }
            g_on->soc.Camera(pic.data());
        }
        return;
    }
    std::lock_guard<std::mutex> lk(g_cameraLock);
    if (!g_cameraNew) return;
    g_cameraNew = false;
    g_on->soc.Camera(g_cameraDark ? nullptr : g_cameraPicture.data());
}

constexpr unsigned kMicSamples = 16384;
int16_t g_mic[kMicSamples];
std::atomic<unsigned> g_micW{ 0 }, g_micR{ 0 };
std::atomic<bool> g_micOn{ false };

void GiveMicrophone() {
    const bool on = g_on->soc.MicrophoneOn();
    g_micOn.store(on);
    unsigned r = g_micR.load(); const unsigned w = g_micW.load();
    int16_t b[256];
    while (r != w) {
        int k = 0;
        for (; k < 256 && r != w; r = (r + 1) % kMicSamples) b[k++] = g_mic[r];
        if (on) g_on->soc.Microphone(b, k);
    }
    g_micR.store(r);
    // Debug (pad.mic.tone): a 440 Hz tone in place of a microphone, in step with the GamePad's own clock.
    static const bool tone = debug::Value("pad.mic.tone") != nullptr;
    static uint64_t given; static bool was;
    if (tone && on) {
        const uint64_t due = Cycles() / 2250u;                      // 48000 a second of 108 MHz
        if (!was || due < given || due - given > 4800u) given = due;
        while (given < due) { int k = 0; for (; k < 256 && given < due; given++) b[k++] = int16_t(8000.0 * std::sin(double(given % 48000u) * 440.0 * 6.283185307179586 / 48000.0)); g_on->soc.Microphone(b, k); }
    }
    was = on;
}

void TakeSound() {
    Sound& sound = g_on->soc.Speaker();
    int16_t b[256 * 2];
    for (int n = sound.Backlog(); n > 0;) {
        const int k = n < 256 ? n : 256;
        sound.Fill(b, k); n -= k;
        unsigned w = g_speakerW.load(); const unsigned r = g_speakerR.load();
        for (int i = 0; i < k; i++) {
            const unsigned nx = (w + 1) % kSpeakerFrames;
            if (nx == r) break;                                     // nobody is listening: lost
            g_speaker[w * 2] = b[i * 2]; g_speaker[w * 2 + 1] = b[i * 2 + 1]; w = nx;
        }
        g_speakerW.store(w);
    }
}

void TakeScreen() {
    static std::vector<uint32_t> fb(kScreenWidth * kScreenHeight);
    if (g_on->uic.poweredOff) std::fill(fb.begin(), fb.end(), 0u); else g_on->soc.Screen().Render(fb.data());
    // The backlight (the screen driver chip's, i2c.cpp). ASSUMPTION: the light is in proportion to the duty the
    // firmware sets. How bright the brightest setting the firmware uses (Screen Brightness 5, duty 0xB7) is in
    // absolute terms is not known; a choice of ours: it is shown at the host's full brightness, like the
    // television's picture, and a lower duty as its share of that (gamma 2.2).
    const int light = g_on->uic.poweredOff ? 0 : g_on->soc.ScreenLight();
    constexpr int kBrightest = 0xB7;
    const uint32_t k = light >= kBrightest ? 256u : uint32_t(std::pow(light / double(kBrightest), 1 / 2.2) * 256.0);
    // Power-Saving Mode (the driver chip's bit, i2c.cpp): the chip lowers the backlight to suit the picture and
    // lifts the pixels by as much, so only what is brighter than the lowered backlight can show loses light.
    // ASSUMPTION, the chip's rule not being known: the backlight goes down to the level that all but the
    // brightest 2 % of the picture stay under, never below 60 %, and follows a new picture over about a quarter
    // of a second. What is seen is each colour held to that level.
    {
        const bool rumble = !g_on->uic.poweredOff && g_on->soc.Rumbling();
        if (rumble != g_rumble.load()) {
            g_rumble.store(rumble);
            static const bool say = debug::Value("pad.rumble") != nullptr;
            if (say) std::printf("[gamepad] rumble %s\n", rumble ? "on" : "off");
        }
    }
    {
        const bool lights = !g_on->uic.poweredOff && g_on->soc.SensorBarOn();
        if (lights != g_sensorBar.load()) {
            g_sensorBar.store(lights);
            static const bool say = debug::Value("pad.ir") != nullptr;
            if (say) std::printf("[gamepad] Sensor Bar lights %s\n", lights ? "on" : "off");
        }
    }
    static float ceiling = 255.0f;
    float want = 255.0f;
    if (light > 0 && g_on->soc.ScreenSaving()) {
        uint32_t hist[256] = {};
        for (uint32_t c : fb) { const uint32_t r = c >> 16 & 0xff, g = c >> 8 & 0xff, b = c & 0xff; hist[r > g ? (r > b ? r : b) : (g > b ? g : b)]++; }
        uint32_t over = 0; int level = 255;
        while (level > 0 && over + hist[level] <= uint32_t(fb.size() / 50)) over += hist[level--];
        want = float(level) < 0.6f * 255.0f ? 0.6f * 255.0f : float(level);
    }
    ceiling += (want - ceiling) * 0.1f;
    const uint32_t top = uint32_t(ceiling + 0.5f);
    std::lock_guard<std::mutex> hold(g_lock);
    for (int i = 0; i < kScreenWidth * kScreenHeight; i++) {         // 0xAARRGGBB -> R G B A
        const uint32_t c = fb[i]; uint8_t* o = &g_screen[i * 4];
        const uint32_t r = std::min(c >> 16 & 0xff, top), g = std::min(c >> 8 & 0xff, top), b = std::min(c & 0xff, top);
        o[0] = uint8_t((r * k) >> 8); o[1] = uint8_t((g * k) >> 8); o[2] = uint8_t((b * k) >> 8); o[3] = 0xff;
    }
    g_screenPowered = !g_on->uic.poweredOff;
    g_screenGeneration.fetch_add(1, std::memory_order_release);
}

void Thread() {
    host::SetThreadName("GamePad");
    host::SetThreadInteractive();
    // The person switches the GamePad on a little after the console (g_onAfter, seconds of the console's time).
    // Why not at the same moment: this model of the GamePad is ready to join 0.6 s after its power comes on, far
    // sooner than a real one (flash reads, the Wi-Fi chip's start-up and its joining take no time here), and the
    // console's host chip takes its network down and up again about 1 s after the console starts. A GamePad
    // that joined in between is dropped, and its firmware takes that as a failed connection.
    // NOT MODELLED, and the real cure: how long those steps take on the GamePad.
    if (g_startOff) {
        PowerOn(g_startMode);
        g_on->uic.poweredOff = true;
        g_powerReleased = true;
        if (g_on->soc.Radio().LoadWakeMemory(g_dir + "/gamepad_wifi_memory.bin"))
            g_uicKeep.standby = true;
    } else {
        {
            const double after = g_onAfter * 1e6, t0 = HostMicroseconds();
            while (!g_stop.load() && double(world_clock_us()) < after && !(world_clock_us() == 0 && HostMicroseconds() - t0 > 3e6)) NapMicroseconds(1000);
        }
        PowerOn(g_startMode);
    }
    long long cyc = 0, tvHeldUntil = 0, flashAt = 0;
    bool blanked = false;
    while (!g_stop.load()) {
        Uic& uic = g_on->uic;
        { std::lock_guard<std::mutex> hold(g_lock); uic.input = g_want; }
        int sp = g_special.exchange(-1);
        // The TV button on a GamePad that is running is a button like the others: a bit in the report, and the
        // firmware puts its TV Remote over the picture. Only a GamePad that is off is started by it, in TV
        // remote mode. (SYNC always restarts it, into pairing.)
        if (sp == Uic::kModeTvRemote && !uic.poweredOff) { tvHeldUntil = cyc + kClock / 5; sp = -1; }
        if (cyc < tvHeldUntil) uic.input.extra_buttons |= 0x20;
        if (sp >= 0) uic.PressSpecial(sp);
        if (g_tagChanged.exchange(false)) {
            std::lock_guard<std::mutex> hold(g_lock);
            g_on->nfc.Tag(g_tag);
        }
        if (uic.poweredOff) {
            // Off: nothing runs until POWER is pressed anew, or, in stand-by, until the Wi-Fi chip's filter lets
            // a wake packet from the console through (uic.h says which mode the UIC then starts).
            auto start = [&](int mode, uint8_t param) {
                uic.rebootRequest = mode;
                std::memset(g_uicKeep.subParam, 0, sizeof g_uicKeep.subParam); g_uicKeep.subParam[0] = param;
                g_uicKeep.standby = false;
            };
            const bool standby = g_uicKeep.standby;
            if (!(uic.input.power_status & 0x02)) g_powerReleased = true;
            else if (g_powerReleased && uic.rebootRequest < 0) start(standby ? Uic::kModeStandalone : Uic::kModeNormal, standby ? 1 : 0);
            uint8_t own[6], from[6], m[600];
            const bool listening = standby && g_on->soc.Radio().WakeFilter(own, from);
            for (int n; (n = air_get(AIR_STATION, m, sizeof m)) > 0; ) {
                if (!(listening && m[0] == 'W' && n >= 13 && !std::memcmp(m + 1, from, 6) && uic.rebootRequest < 0)) continue;
                std::fprintf(stderr, "[gamepad] woken by the console's wake packet\n");
                start(Uic::kModeStandalone, 0);
            }
            NapMicroseconds(2000);
        } else {
            g_on->soc.Run(kSlice);
            cyc += kSlice; g_cycles.store(static_cast<unsigned long long>(cyc));
            {   // pad.state: once a second of the GamePad's time, what its processor is doing
                static const bool on = debug::Value("pad.state") != nullptr; static long long next;
                if (on && cyc >= next) { next = cyc + kClock; g_on->soc.PrintState(stderr, cyc / 108e6); }
            }
            // What the firmware wrote to its flash goes to flash.bin.overlay within 2 s of the GamePad's time (and
            // when it stops), so that a pairing survives a crash of this program.
            if (!g_flash.dirty) flashAt = cyc + 2 * kClock;
            else if (cyc >= flashAt) { g_flash.Save(); flashAt = cyc + 2 * kClock; }
            TakeSound();
            GiveMicrophone();
            GiveCamera();
            KeepPace(cyc);
        }
        if (uic.rebootRequest >= 0) {            // the UIC restarts the system chip in another mode
            const int mode = uic.rebootRequest;
            std::fprintf(stderr, "[gamepad] the UIC restarts the SoC in mode %d\n", mode);
            PowerOff(); PowerOn(mode);
            cyc = 0; tvHeldUntil = 0; flashAt = 0; g_cycles.store(0);
            continue;
        }
        // Follow the LCD scan, including the firmware's adjustments to its last line.
        // Once powered down the scan stops, so publish one final black frame.
        if (uic.poweredOff ? !blanked : g_on->soc.Screen().TakeRefresh()) TakeScreen();
        blanked = uic.poweredOff;
    }
    g_on->soc.PrintSamples();   // (pad.pc.sample: where the processor's time went)
    PowerOff();
}

uint16_t Stick(float v) { const int s = 0x800 + int(v * 0x7ff); return uint16_t(s < 0 ? 0 : s > 0xfff ? 0xfff : s); }

} // namespace

bool Start(const std::string& dir, bool realtime, double onAfter, std::string& error, int mode, bool startOff) {
    if (g_started) return true;
    g_startMode = mode;
    g_startOff = startOff;
    g_dir = dir;
    g_paced = realtime;
    g_onAfter = onAfter;
    if (!g_flash.Load(dir, error)) return false;
    if (const char* b = debug::Value("pad.uic.battery")) Battery(std::atoi(b));
    g_stop.store(false);
    g_thread = std::thread(Thread);
    g_started = true;
    return true;
}

void Stop() {
    if (!g_started) return;
    g_stop.store(true);
    g_thread.join();
    g_started = false;
    g_flash.Save();
    g_flash.data.clear();
}

bool Running() { return g_started; }
uint64_t Cycles() { return g_cycles.load(); }

void SetInput(const Input& in) {
    std::lock_guard<std::mutex> hold(g_lock);
    g_want.buttons = in.buttons & 0xfffe;
    g_want.extra_buttons = uint8_t((in.l3 ? 0x80 : 0) | (in.r3 ? 0x40 : 0));
    g_want.power_status = uint8_t((g_want.power_status & ~0x02) | (in.power ? 0x02 : 0));
    g_want.lx = Stick(in.lx); g_want.ly = Stick(in.ly); g_want.rx = Stick(in.rx); g_want.ry = Stick(in.ry);
    g_want.touch_down = in.touch;
    // Where the finger is; the button controller's model turns it into the panel's reading (uic.cpp, TouchRaw).
    if (in.touch) {
        g_want.tx = uint16_t(std::clamp(in.tx, 0, kScreenWidth - 1));
        g_want.ty = uint16_t(std::clamp(in.ty, 0, kScreenHeight - 1));
    }
}

void Volume(int step) {
    std::lock_guard<std::mutex> hold(g_lock);
    const int v = g_want.volume + step * 0x10;
    g_want.volume = uint8_t(v < 0 ? 0 : v > 0xff ? 0xff : v);
}

void SetVolume(int position) {
    std::lock_guard<std::mutex> hold(g_lock);
    g_want.volume = uint8_t(position < 0 ? 0 : position > 0xff ? 0xff : position);
}

int VolumeSlider() {
    std::lock_guard<std::mutex> hold(g_lock);
    return g_want.volume;
}

void Motion(const int16_t acc[3], const int32_t gyro[3]) {
    std::lock_guard<std::mutex> hold(g_lock);
    for (int i = 0; i < 3; i++) { g_want.acc[i] = acc[i]; g_want.gyro[i] = gyro[i]; }
}

// STAND-IN, with these ASSUMPTIONS (nothing of the sensors is modelled, and none of this was seen working in a
// title):
// - Axes. The raw x, y, z of both sensors are taken as: x towards the person, y to the right, z out of the
//   screen, all positive. That rests on two things only: lying flat reads +0x1000 on the accelerometer's z, and
//   a positive rate on the gyroscope's y raised the view in one title (a turn about the axis to the right).
//   The signs of x and y are not known.
// - Accelerometer: 0x1000 for 1 g, from the rest value above.
// - Gyroscope: 155250 for one turn a second. That number is in the settings memory three times (0x1235, after
//   three small numbers taken to be the zero offsets), and the console's library reports rates in turns a
//   second; that the number is the reading at one turn a second is a guess. The zero offsets are not added.
void MotionSensed(const float acc[3], const float rate[3]) {
    static const int from[3] = { 2, 0, 1 };            // raw x y z <- the GamePad's towards, right, out
    constexpr float kPerG = 4096.0f, kPerRadian = 155250.0f / 6.2831853f;
    std::lock_guard<std::mutex> hold(g_lock);
    for (int i = 0; i < 3; i++) {
        g_want.acc[i] = int16_t(std::clamp(acc[from[i]] * kPerG, -32768.0f, 32767.0f));
        g_want.gyro[i] = int32_t(std::clamp(rate[from[i]] * kPerRadian, -8388608.0f, 8388607.0f));
    }
}
void MotionAtRest() {
    const int16_t acc[3] = { 0, 0, 0x1000 }; const int32_t gyro[3] = { 0, 0, 0 };
    Motion(acc, gyro);
}

void PressSync() { g_special.store(Uic::kModePairing); }
void PressTv() { g_special.store(Uic::kModeTvRemote); }

// Both are bits of the button controller's input report, which the firmware reads (0x11830, 0x11ba0): byte 4
// bit 5 for a plug in the headphone socket, bit 0 for the AC adapter. ASSUMPTIONS: the plug's kind (bits 3
// and 4) is left 0. With the adapter in, the battery level reported is 0 (uic.cpp, BatteryLevel).
void Headphones(bool in) { std::lock_guard<std::mutex> hold(g_lock); g_want.power_status = uint8_t((g_want.power_status & ~0x20) | (in ? 0x20 : 0)); }
bool HeadphonesIn() { std::lock_guard<std::mutex> hold(g_lock); return g_want.power_status & 0x20; }
void Charger(bool in) { std::lock_guard<std::mutex> hold(g_lock); g_want.power_status = uint8_t((g_want.power_status & ~0x01) | (in ? 0x01 : 0)); }
bool ChargerIn() { std::lock_guard<std::mutex> hold(g_lock); return g_want.power_status & 0x01; }

// (uic.cpp says where the level goes and what is assumed about it.)
void Battery(int level) { std::lock_guard<std::mutex> hold(g_lock); g_want.battery_level = uint8_t(std::clamp(level, 1, 6)); }
int BatteryLevel() { std::lock_guard<std::mutex> hold(g_lock); return g_want.battery_level; }

bool Tag(const char* path, std::string* error) {
    std::string why;
    auto image = path ? TagImage::Load(path, why) : nullptr;
    if (path && !image) {
        if (error) *error = why;
        else std::fprintf(stderr, "[nfc] %s\n", why.c_str());
        return false;
    }
    std::lock_guard<std::mutex> hold(g_lock);
    g_tag = std::move(image);
    g_tagChanged.store(true);
    return true;
}

bool TagPresent() { std::lock_guard<std::mutex> hold(g_lock); return bool(g_tag); }

uint64_t ScreenGeneration() { return g_screenGeneration.load(std::memory_order_acquire); }

bool Screen(uint8_t* rgba) {
    std::lock_guard<std::mutex> hold(g_lock);
    std::memcpy(rgba, g_screen, sizeof g_screen);
    return g_screenPowered;
}

bool CameraOn() { return g_cameraOn.load(std::memory_order_relaxed); }
bool Rumbling() { return g_rumble.load(std::memory_order_relaxed); }
bool SensorBarOn() { return g_sensorBar.load(std::memory_order_relaxed); }
void Camera(const uint8_t* rgbx) {
    std::lock_guard<std::mutex> lk(g_cameraLock);
    g_cameraDark = rgbx == nullptr; g_cameraNew = true;
    if (rgbx) g_cameraPicture.assign(rgbx, rgbx + size_t(kCameraWidth) * kCameraHeight * 4);
}
bool MicrophoneOn() { return g_micOn.load(std::memory_order_relaxed); }
void Microphone(const int16_t* samples, int count) {
    // Gentle 40 Hz DC-blocking high-pass filter + unity gain with a smooth soft-knee limiter above 24000.
    // The host already applies the user's input volume and Wii U Chat (Vidyo AGC + +6 dB DRC mix) applies
    // its own voice gain, so adding extra preamp gain causes normal speech to clip.
    static float hpPrevIn = 0.0f, hpPrevOut = 0.0f;
    constexpr float kKnee = 24000.0f;
    constexpr float kHead = 32400.0f - kKnee;
    unsigned w = g_micW.load(); const unsigned r = g_micR.load();
    for (int i = 0; i < count; i++) {
        const unsigned nx = (w + 1) % kMicSamples;
        if (nx == r) break;
        const float in = float(samples[i]);
        const float hp = in - hpPrevIn + 0.9947f * hpPrevOut;
        hpPrevIn = in; hpPrevOut = hp;
        float v = hp;
        const float av = std::abs(v);
        if (av > kKnee) {
            const float over = av - kKnee;
            const float limited = kKnee + (kHead * over) / (kHead + over);
            v = v >= 0.0f ? limited : -limited;
        }
        g_mic[w] = int16_t(std::clamp(v, -32768.0f, 32767.0f));
        w = nx;
    }
    g_micW.store(w);
}

int Speaker(int16_t* out, int max) {
    unsigned r = g_speakerR.load();
    const unsigned w = g_speakerW.load();
    int n = 0;
    for (; n < max && r != w; n++, r = (r + 1) % kSpeakerFrames) { out[n * 2] = g_speaker[r * 2]; out[n * 2 + 1] = g_speaker[r * 2 + 1]; }
    g_speakerR.store(r);
    return n;
}

} // namespace gamepad
