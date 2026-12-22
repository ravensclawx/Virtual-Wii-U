// What the on-screen display shows (the window draws it: src/app/window.cpp). Host-side figures only: nothing the
// guest can see. Counters are written by whichever thread does the work and read by the window's thread.
#pragma once
#include <atomic>
#include <cstdint>
#include <mutex>
#include <string>
#include <utility>
#include <vector>

namespace host::osd {

// Work a real console never does, and a person feels as a stutter: shader programs translated and compiled for the
// first time (not those found in the cache on disk), and pipelines the driver had to build.
inline std::atomic<uint32_t> shadersCompiled{0};
inline std::atomic<uint32_t> pipelinesBuilt{0};

// From the scheduler, about once a second: speed in percent of real Wii U time, and pictures handed to the
// television per host second, in tenths. `perfSerial` counts the samples (0: none yet).
inline std::atomic<uint32_t> speedPercent{0};
inline std::atomic<uint32_t> fpsTenths{0};
inline std::atomic<uint32_t> perfSerial{0};

// A line of text shown for a while. Any thread.
struct Note {
    std::string text;
    int milliseconds;
};
inline std::mutex g_noteLock;
inline std::vector<Note> g_notes;
inline void Notify(std::string text, int milliseconds = 3000) {
    std::lock_guard lock(g_noteLock);
    if (g_notes.size() < 16) g_notes.push_back({std::move(text), milliseconds});
}
inline std::vector<Note> TakeNotes() {
    std::lock_guard lock(g_noteLock);
    return std::exchange(g_notes, {});
}

} // namespace host::osd
