// Runs the GamePad alone, with no console on the air, for a time and writes what its screen shows.
//   pad_boot <folder of the GamePad's dumps> [ms] [mode] [events]
// `mode`: the mode the button controller starts the system chip in. `events`: comma-separated, each
// <ms>:<what>, where <what> is shot=<file.png>, touch=<x>x<y> (held 150 ms), press=<button name> (held 150 ms),
// power (POWER held 300 ms), tv, sync. The folder's overlays are written as the GamePad would write them: use a
// copy. Debug switches: VIRTUAL_WII_U_DEBUG, as in the application.
#include "gamepad/buttons.h"
#include "gamepad/gamepad.h"
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <unistd.h>
#include <vector>
#include <zlib.h>

namespace {

void Chunk(FILE* f, const char* type, const std::vector<uint8_t>& data) {
    const uint32_t n = uint32_t(data.size());
    const uint8_t len[4] = { uint8_t(n >> 24), uint8_t(n >> 16), uint8_t(n >> 8), uint8_t(n) };
    std::fwrite(len, 1, 4, f); std::fwrite(type, 1, 4, f); std::fwrite(data.data(), 1, n, f);
    uint32_t c = uint32_t(crc32(crc32(0, reinterpret_cast<const Bytef*>(type), 4), data.data(), n));
    const uint8_t crc[4] = { uint8_t(c >> 24), uint8_t(c >> 16), uint8_t(c >> 8), uint8_t(c) };
    std::fwrite(crc, 1, 4, f);
}

bool WritePng(const std::string& path, const uint8_t* rgba, int w, int h) {
    FILE* f = std::fopen(path.c_str(), "wb");
    if (!f) return false;
    std::fwrite("\x89PNG\r\n\x1a\n", 1, 8, f);
    std::vector<uint8_t> head = { uint8_t(w >> 24), uint8_t(w >> 16), uint8_t(w >> 8), uint8_t(w), uint8_t(h >> 24), uint8_t(h >> 16), uint8_t(h >> 8), uint8_t(h), 8, 2, 0, 0, 0 };
    Chunk(f, "IHDR", head);
    std::vector<uint8_t> raw;
    raw.reserve(size_t(h) * (size_t(w) * 3 + 1));
    for (int y = 0; y < h; y++) {
        raw.push_back(0);
        for (int x = 0; x < w; x++) { const uint8_t* p = rgba + (size_t(y) * w + x) * 4; raw.insert(raw.end(), p, p + 3); }
    }
    uLongf n = compressBound(uLong(raw.size()));
    std::vector<uint8_t> z(n);
    compress2(z.data(), &n, raw.data(), uLong(raw.size()), 6);
    z.resize(n);
    Chunk(f, "IDAT", z);
    Chunk(f, "IEND", {});
    std::fclose(f);
    return true;
}

struct Event { double ms; std::string what, arg; bool done = false; };

uint16_t Button(const std::string& n) {
    static const struct { const char* n; uint16_t b; } tab[] = {
        {"a", GAMEPAD_BUTTON_A}, {"b", GAMEPAD_BUTTON_B}, {"x", GAMEPAD_BUTTON_X}, {"y", GAMEPAD_BUTTON_Y},
        {"left", GAMEPAD_BUTTON_LEFT}, {"right", GAMEPAD_BUTTON_RIGHT}, {"up", GAMEPAD_BUTTON_UP}, {"down", GAMEPAD_BUTTON_DOWN},
        {"zl", GAMEPAD_BUTTON_ZL}, {"zr", GAMEPAD_BUTTON_ZR}, {"l", GAMEPAD_BUTTON_L}, {"r", GAMEPAD_BUTTON_R},
        {"plus", GAMEPAD_BUTTON_PLUS}, {"minus", GAMEPAD_BUTTON_MINUS}, {"home", GAMEPAD_BUTTON_HOME} };
    for (auto& t : tab) if (n == t.n) return t.b;
    return 0;
}

}

int main(int argc, char** argv) {
    if (argc < 2) { std::fprintf(stderr, "usage: pad_boot <folder of the GamePad's dumps> [ms] [mode] [events]\n"); return 2; }
    const double total = argc > 2 ? std::atof(argv[2]) : 3000;
    const int mode = argc > 3 ? std::atoi(argv[3]) : 0;
    std::vector<Event> events;
    if (argc > 4) {
        std::string all = argv[4]; size_t at = 0;
        while (at < all.size()) {
            size_t end = all.find(',', at); if (end == std::string::npos) end = all.size();
            const std::string one = all.substr(at, end - at); at = end + 1;
            const size_t colon = one.find(':'); if (colon == std::string::npos) continue;
            Event e; e.ms = std::atof(one.substr(0, colon).c_str());
            const std::string rest = one.substr(colon + 1); const size_t eq = rest.find('=');
            e.what = rest.substr(0, eq); if (eq != std::string::npos) e.arg = rest.substr(eq + 1);
            events.push_back(e);
        }
    }
    std::string error;
    if (!gamepad::Start(argv[1], false, 0, error, mode)) { std::fprintf(stderr, "%s\n", error.c_str()); return 1; }
    std::vector<uint8_t> screen(gamepad::kScreenWidth * gamepad::kScreenHeight * 4);
    double releaseAt = -1;
    uint64_t last = 0; double base = 0;     // the cycle count starts again when the system chip restarts
    for (;;) {
        const uint64_t c = gamepad::Cycles();
        if (c < last) base += double(last) / 108000.0;
        last = c;
        const double ms = base + double(c) / 108000.0;
        if (releaseAt >= 0 && ms >= releaseAt) { gamepad::SetInput(gamepad::Input{}); releaseAt = -1; }
        for (auto& e : events) {
            if (e.done || ms < e.ms) continue;
            e.done = true;
            gamepad::Input in;
            if (e.what == "shot") { gamepad::Screen(screen.data()); WritePng(e.arg, screen.data(), gamepad::kScreenWidth, gamepad::kScreenHeight); std::fprintf(stderr, "[pad_boot] %.0f ms: %s\n", ms, e.arg.c_str()); continue; }
            if (e.what == "tv") { gamepad::PressTv(); continue; }
            if (e.what == "sync") { gamepad::PressSync(); continue; }
            if (e.what == "touch") { in.touch = true; std::sscanf(e.arg.c_str(), "%dx%d", &in.tx, &in.ty); releaseAt = ms + 150; }
            else if (e.what == "press") { in.buttons = Button(e.arg); releaseAt = ms + 150; }
            else if (e.what == "power") { in.power = true; releaseAt = ms + (e.arg.empty() ? 300 : std::atof(e.arg.c_str())); }
            else continue;
            std::fprintf(stderr, "[pad_boot] %.0f ms: %s %s\n", ms, e.what.c_str(), e.arg.c_str());
            gamepad::SetInput(in);
        }
        if (ms >= total) break;
        usleep(500);
    }
    gamepad::Stop();
    return 0;
}
