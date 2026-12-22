#include "console/bluetooth.h"
#include "console/disc_drive.h"
#include "console/media_slots.h"
#include "console/usb_keyboard.h"
#include "remote/wii_remote.h"
#include <chrono>
#include <algorithm>
#include "app/control.h"
#include "app/frontend.h"
#include "gamepad/buttons.h"
#include <cctype>
#include <cstdio>
#include "host/posix.h"
#if defined(_WIN32)
#include <windows.h>
#endif
#include <sstream>

namespace app {

// The control pipe. Linux: a FIFO at the path given (made if missing). Windows: the named pipe
// \\.\pipe\<name>, where <name> is the last part of the path given; a writer connects, writes its lines
// and goes, and the pipe waits for the next one.
#if defined(_WIN32)
void Control::Open(const std::string& fifo) {
    if (fifo.empty()) return;
    const size_t slash = fifo.find_last_of("/\\");
    const std::string name = "\\\\.\\pipe\\" + (slash == std::string::npos ? fifo : fifo.substr(slash + 1));
    HANDLE h = CreateNamedPipeA(name.c_str(), PIPE_ACCESS_INBOUND, PIPE_TYPE_BYTE | PIPE_READMODE_BYTE | PIPE_NOWAIT,
                                1, 0, 4096, 0, nullptr);
    if (h == INVALID_HANDLE_VALUE) { std::fprintf(stderr, "[CONTROL] cannot make %s\n", name.c_str()); return; }
    pipe_ = h;
    fd_ = 0;   // open
    std::printf("[CONTROL] listening on %s\n", name.c_str());
}

void Control::Close() {
    if (pipe_) CloseHandle(static_cast<HANDLE>(pipe_));
    pipe_ = nullptr;
    fd_ = -1;
}

long Control::ReadPipe(char* buf, size_t size) {
    HANDLE h = static_cast<HANDLE>(pipe_);
    if (!h) return -1;
    // In non-waiting mode ConnectNamedPipe returns at once: no writer yet (ERROR_PIPE_LISTENING), one connected,
    // or one that has already written and gone (ERROR_NO_DATA), whose lines are still in the pipe to be read.
    const DWORD c = ConnectNamedPipe(h, nullptr) ? 0 : GetLastError();
    if (c == ERROR_PIPE_LISTENING) return 0;
    DWORD got = 0;
    if (ReadFile(h, buf, DWORD(size), &got, nullptr) && got > 0) return long(got);
    const DWORD e = GetLastError();
    // The writer has gone and the pipe is empty: ready for the next one.
    if (c == ERROR_NO_DATA || e == ERROR_BROKEN_PIPE || e == ERROR_PIPE_NOT_CONNECTED) DisconnectNamedPipe(h);
    return 0;
}
#else
void Control::Open(const std::string& fifo) {
    if (!fifo.empty()) {
        ::mkfifo(fifo.c_str(), 0600);
        fd_ = ::open(fifo.c_str(), O_RDWR | O_NONBLOCK);
        if (fd_ < 0) std::fprintf(stderr, "[CONTROL] cannot open %s\n", fifo.c_str());
    }
}

void Control::Close() {
    if (fd_ >= 0) ::close(fd_);
}

long Control::ReadPipe(char* buf, size_t size) { return long(::read(fd_, buf, size)); }
#endif

void Control::Poll(uint64_t tbNow, bool& quit) {
    auto& scripted = scripted_;
    auto& scriptedTurn = scriptedTurn_;
    auto& controlBuf = buf_;
    auto& fe = fe_;
    const int controlFd = fd_;
    if (controlFd < 0) return;
    // One deadline per device. A new press replaces the previous one without leaving a
    // detached thread that could release the next press or outlive a console restart.
    auto update = [](Press& p, std::atomic<uint32_t>& target, uint32_t mask = 0, int ms = 0) {
        const auto now = std::chrono::steady_clock::now();
        if (!mask && (!p.mask || now < p.until)) return;
        target.fetch_and(~p.mask);
        target.fetch_or(mask);
        p = {now + std::chrono::milliseconds(ms), mask};
    };
    update(remotePress_, remote::TheHands().buttons);
    update(classicPress_, remote::TheHands().pro);
    update(proPress_, remote::TheHands(remote::Kind::Pro).pro);
    char tmp[512];
    for (long n; (n = ReadPipe(tmp, sizeof tmp)) > 0; ) controlBuf.append(tmp, size_t(n));
    for (size_t nl; (nl = controlBuf.find('\n')) != std::string::npos; ) {
        const std::string line = controlBuf.substr(0, nl);
        std::istringstream ls(line);
        controlBuf.erase(0, nl + 1);
        std::string cmd; ls >> cmd;
        // The front end's own (app/ui.h, UiCommand), on the main thread.
        if (cmd.size() > 2 && cmd.compare(0, 2, "ui") == 0) { fe.PostUi(line); continue; }
        const double tbPerMs = 62156.25;
        auto hold = [&](double ms) { scripted.active = true; scripted.releaseTb = tbNow + uint64_t(ms * tbPerMs); };
        if (cmd == "touch") {
            int x = 0, y = 0; double ms = 200; ls >> x >> y >> ms;
            scripted.pad = {}; scripted.pad.touch = true; scripted.pad.tx = x; scripted.pad.ty = y; hold(ms);
        } else if (cmd == "press") {
            std::string names; double ms = 150; ls >> names >> ms;
            static const struct { const char* n; uint32_t b; } tab[] = {
                {"a", GAMEPAD_BUTTON_A}, {"b", GAMEPAD_BUTTON_B}, {"x", GAMEPAD_BUTTON_X}, {"y", GAMEPAD_BUTTON_Y},
                {"left", GAMEPAD_BUTTON_LEFT}, {"right", GAMEPAD_BUTTON_RIGHT}, {"up", GAMEPAD_BUTTON_UP}, {"down", GAMEPAD_BUTTON_DOWN},
                {"zl", GAMEPAD_BUTTON_ZL}, {"zr", GAMEPAD_BUTTON_ZR}, {"l", GAMEPAD_BUTTON_L}, {"r", GAMEPAD_BUTTON_R},
                {"plus", GAMEPAD_BUTTON_PLUS}, {"minus", GAMEPAD_BUTTON_MINUS}, {"home", GAMEPAD_BUTTON_HOME} };
            uint32_t b = 0;
            scripted.pad = {};
            std::istringstream ns(names); std::string one;
            while (std::getline(ns, one, '+')) {
                for (auto& c : one) c = char(std::tolower(c));
                for (auto& t : tab) if (one == t.n) b |= t.b;
                if (one == "l3") scripted.pad.l3 = true;
                if (one == "r3") scripted.pad.r3 = true;
                if (one == "power") scripted.pad.power = true;
            }
            scripted.pad.buttons = uint16_t(b); hold(ms);
        } else if (cmd == "stick") {
            float x = 0, y = 0; double ms = 300; ls >> x >> y >> ms;
            scripted.pad = {}; scripted.pad.lx = x; scripted.pad.ly = y; hold(ms);
        } else if (cmd == "motion") { // raw sensor values: accelerometer x y z, gyroscope x y z; kept until changed
            int v[6] = {0, 0, 0, 0, 0, 0}; for (int& q : v) ls >> q;
            const int16_t acc[3] = { int16_t(v[0]), int16_t(v[1]), int16_t(v[2]) }; const int32_t gyro[3] = { v[3], v[4], v[5] };
            gamepad::Motion(acc, gyro);
        } else if (cmd == "remote") { // the Wii Remote: sync | press NAMES MS (c and z: the Nunchuk's) | point X Y [pad] (thousandths of the television's screen, or the GamePad's) | away | tilt | nunchuk | stick | ntilt
            std::string what; ls >> what;
            remote::Hands& h = remote::TheHands();
            if (what == "sync") h.sync.fetch_add(1);
            else if (what == "away") { h.pointX.store(-1); h.pointY.store(-1); }
            // tilt AX AY AZ: its acceleration in thousandths of g (at rest face up: 0 0 1000); nunchuk in|out;
            // stick X Y: the Nunchuk's, in thousandths; ntilt AX AY AZ: the Nunchuk's acceleration
            else if (what == "tilt") { int v[3] = { 0, 0, 1000 }; for (int& q : v) ls >> q; h.ax.store(v[0]); h.ay.store(v[1]); h.az.store(v[2]); }
            else if (what == "ntilt") { int v[3] = { 0, 0, 1000 }; for (int& q : v) ls >> q; h.nax.store(v[0]); h.nay.store(v[1]); h.naz.store(v[2]); }
            else if (what == "nunchuk") { std::string v; ls >> v; h.extension = v == "out" ? remote::Extension::None : remote::Extension::Nunchuk; }
            else if (what == "stick") { int x = 0, y = 0; ls >> x >> y; h.nx.store(x); h.ny.store(y); }
            else if (what == "point") { int x = 500, y = 500; std::string at; ls >> x >> y >> at; h.atGamePad.store(at == "pad"); h.pointX.store(x); h.pointY.store(y); }
            else if (what == "press") {
                std::string names; int ms = 150; ls >> names >> ms;
                uint32_t b = 0;
                std::istringstream ns(names); std::string one;
                while (std::getline(ns, one, '+')) { for (auto& c : one) c = char(std::tolower(c)); b |= remote::ButtonNamed(one); }
                update(remotePress_, h.buttons, b, ms);
            }
        } else if (cmd == "pro" || cmd == "classic") { // the Pro Controller: sync | press NAMES MS | stick LX LY RX RY (thousandths, up positive)
            std::string what; ls >> what;
            const bool classic = cmd == "classic";
            remote::Hands& h = remote::TheHands(classic ? remote::Kind::Remote : remote::Kind::Pro);
            if (classic && what == "in") h.extension = remote::Extension::Classic;
            else if (classic && what == "pro") h.extension = remote::Extension::ClassicPro;
            else if (classic && what == "out") h.extension = remote::Extension::None;
            else if (classic && what == "triggers") {
                int l = 0, r = 0; ls >> l >> r;
                h.lt = std::clamp(l, 0, 1000); h.rt = std::clamp(r, 0, 1000);
            } else if (what == "sync") h.sync.fetch_add(1);
            else if (what == "stick") { int v[4] = { 0, 0, 0, 0 }; for (int& q : v) ls >> q; h.lx.store(v[0]); h.ly.store(v[1]); h.rx.store(v[2]); h.ry.store(v[3]); }
            else if (what == "press") {
                std::string names; int ms = 150; ls >> names >> ms;
                uint32_t b = 0;
                std::istringstream ns(names); std::string one;
                while (std::getline(ns, one, '+')) { for (auto& c : one) c = char(std::tolower(c)); b |= remote::ProButtonNamed(one); }
                update(classic ? classicPress_ : proPress_, h.pro, b, ms);
            }
        } else if (cmd == "padsync") { gamepad::PressSync();
        } else if (cmd == "headphones") { std::string v; ls >> v; gamepad::Headphones(v != "out");   // headphones in | out
        } else if (cmd == "charger") { std::string v; ls >> v; gamepad::Charger(v != "out");         // charger in | out
        } else if (cmd == "battery") { int v = 6; ls >> v; gamepad::Battery(v);                       // battery 1..6
        } else if (cmd == "tv") { gamepad::PressTv();
        } else if (cmd == "amiibo") {
            std::string file;
            std::getline(ls >> std::ws, file);
            if (!file.empty() && file.back() == '\r') file.pop_back();
            if (file.size() >= 2 && file.front() == '"' && file.back() == '"') file = file.substr(1, file.size() - 2);
            gamepad::Tag(file.empty() || file == "off" ? nullptr : file.c_str());
        } else if (cmd == "turn") { // gyroscope rate x y z for ms of console time, then back to rest (accelerometer kept)
            int g[3] = {0, 0, 0}; double ms = 300; ls >> g[0] >> g[1] >> g[2] >> ms;
            const int32_t gyro[3] = { g[0], g[1], g[2] };
            scriptedTurn.acc[0] = 0; scriptedTurn.acc[1] = 800; scriptedTurn.acc[2] = 0;
            gamepad::Motion(scriptedTurn.acc, gyro);
            scriptedTurn.active = true; scriptedTurn.endTb = tbNow + uint64_t(ms * tbPerMs);
        } else if (cmd == "sync") { // the console's red SYNC button
            pressSync_();
        } else if (cmd == "synchold") { // the console's SYNC button held ten seconds: every paired controller is forgotten
            console::SyncHolds().fetch_add(1);
        } else if (cmd == "power") { // the console's POWER button
            fe.consolePower.fetch_add(1);
        } else if (cmd == "disc") { // a disc image pushed into the drive
            std::string file; std::getline(ls >> std::ws, file);
            console::TheDiscSlot().Insert(file);
        } else if (cmd == "sdcard" || cmd == "usb") { // sdcard FILE | off: a card image in the SD slot; usb FILE | off: a drive image in a USB port
            std::string file; std::getline(ls >> std::ws, file);
            console::MediaSlot& slot = cmd == "usb" ? console::TheUsbPort() : console::TheSdSlot();
            if (file.empty() || file == "off") slot.Remove(); else slot.Insert(file);
        } else if (cmd == "kbd") { // kbd on | off | tap <hid_hex>
            std::string what; ls >> what;
            if (what == "on") console::TheUsbKeyboard().SetConnected(true);
            else if (what == "off") console::TheUsbKeyboard().SetConnected(false);
            else if (what == "tap") {
                unsigned code = 0; ls >> std::hex >> code;
                if (code >= 0x04 && code <= 0xE7) {
                    console::TheUsbKeyboard().SetKey(uint8_t(code), true);
                    console::TheUsbKeyboard().SetKey(uint8_t(code), false);
                }
            }
        } else if (cmd == "eject") { // the console's EJECT button
            fe.consoleEject.fetch_add(1);
        } else if (cmd == "pause") { fe.paused.store(true);
        } else if (cmd == "resume") { fe.paused.store(false);
        } else if (cmd == "shot") {
            std::string prefix;
            std::getline(ls >> std::ws, prefix);
            if (!prefix.empty() && prefix.back() == '\r') prefix.pop_back();
            if (!prefix.empty()) shot_(prefix);
        } else if (cmd == "dump") fe.dumpState.store(true);
        else if (cmd == "quit") quit = true;
        else continue;
        std::printf("[CONTROL] %s at guest %.2fs\n", cmd.c_str(), double(tbNow) / 62156250.0); std::fflush(stdout);
        if (scripted.active) { fe.scripted.store(true); gamepad::SetInput(scripted.pad); }
    }
    if (scripted.active && tbNow >= scripted.releaseTb) { scripted.active = false; gamepad::SetInput(gamepad::Input{}); fe.scripted.store(false); }
    if (scriptedTurn.active && tbNow >= scriptedTurn.endTb) {
        scriptedTurn.active = false;
        const int32_t rest[3] = { 0, 0, 0 };
        gamepad::Motion(scriptedTurn.acc, rest);
    }
}

}
