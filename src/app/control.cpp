#include "console/bluetooth.h"
#include "console/disc_drive.h"
#include "console/media_slots.h"
#include "console/usb_keyboard.h"
#include "remote/wii_remote.h"
#include <chrono>
#include <thread>
#include "app/control.h"
#include "app/frontend.h"
#include "gamepad/buttons.h"
#include <cctype>
#include <cstdio>
#include <fcntl.h>
#include <sstream>
#include <sys/stat.h>
#include <unistd.h>

namespace app {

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

void Control::Poll(uint64_t tbNow, bool& quit) {
    auto& scripted = scripted_;
    auto& scriptedTurn = scriptedTurn_;
    auto& controlBuf = buf_;
    auto& fe = fe_;
    const int controlFd = fd_;
    if (controlFd < 0) return;
    char tmp[512];
    for (ssize_t n; (n = ::read(controlFd, tmp, sizeof tmp)) > 0; ) controlBuf.append(tmp, size_t(n));
    for (size_t nl; (nl = controlBuf.find('\n')) != std::string::npos; ) {
        std::istringstream ls(controlBuf.substr(0, nl));
        controlBuf.erase(0, nl + 1);
        std::string cmd; ls >> cmd;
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
            else if (what == "nunchuk") { std::string v; ls >> v; h.nunchuk.store(v != "out"); }
            else if (what == "stick") { int x = 0, y = 0; ls >> x >> y; h.nx.store(x); h.ny.store(y); }
            else if (what == "point") { int x = 500, y = 500; std::string at; ls >> x >> y >> at; h.atGamePad.store(at == "pad"); h.pointX.store(x); h.pointY.store(y); }
            else if (what == "press") {
                std::string names; int ms = 150; ls >> names >> ms;
                uint32_t b = 0;
                std::istringstream ns(names); std::string one;
                while (std::getline(ns, one, '+')) { for (auto& c : one) c = char(std::tolower(c)); b |= remote::ButtonNamed(one); }
                h.buttons.store(b);
                std::thread([ms] { std::this_thread::sleep_for(std::chrono::milliseconds(ms)); remote::TheHands().buttons.store(0); }).detach();
            }
        } else if (cmd == "pro") { // the Pro Controller: sync | press NAMES MS | stick LX LY RX RY (thousandths, up positive)
            std::string what; ls >> what;
            remote::Hands& h = remote::TheHands(remote::Kind::Pro);
            if (what == "sync") h.sync.fetch_add(1);
            else if (what == "stick") { int v[4] = { 0, 0, 0, 0 }; for (int& q : v) ls >> q; h.lx.store(v[0]); h.ly.store(v[1]); h.rx.store(v[2]); h.ry.store(v[3]); }
            else if (what == "press") {
                std::string names; int ms = 150; ls >> names >> ms;
                uint32_t b = 0;
                std::istringstream ns(names); std::string one;
                while (std::getline(ns, one, '+')) { for (auto& c : one) c = char(std::tolower(c)); b |= remote::ProButtonNamed(one); }
                h.pro.store(b);
                std::thread([ms] { std::this_thread::sleep_for(std::chrono::milliseconds(ms)); remote::TheHands(remote::Kind::Pro).pro.store(0); }).detach();
            }
        } else if (cmd == "padsync") { gamepad::PressSync();
        } else if (cmd == "headphones") { std::string v; ls >> v; gamepad::Headphones(v != "out");   // headphones in | out
        } else if (cmd == "charger") { std::string v; ls >> v; gamepad::Charger(v != "out");         // charger in | out
        } else if (cmd == "battery") { int v = 6; ls >> v; gamepad::Battery(v);                       // battery 1..6
        } else if (cmd == "tv") { gamepad::PressTv();
        } else if (cmd == "amiibo") {
            std::string file; ls >> file; gamepad::Tag(file.empty() || file == "off" ? nullptr : file.c_str());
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
            std::string prefix; ls >> prefix; if (!prefix.empty()) shot_(prefix);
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
