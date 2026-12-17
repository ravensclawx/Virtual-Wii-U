#pragma once
// What the person does at the console's SD card slot and at one of its USB ports, from the host's side at
// any time (the menu bar, the control pipe): a card pushed in or pulled out, a drive plugged in or unplugged.
// The console's board (Latte) looks at these as it runs and moves the card or the drive accordingly.
#include <cstdint>
#include <mutex>
#include <string>

namespace console {

struct MediaSlot {
    void Insert(const std::string& imageFile) { std::lock_guard<std::mutex> g(m_); file_ = imageFile; change_++; }
    void Remove() { std::lock_guard<std::mutex> g(m_); if (!file_.empty()) { file_.clear(); change_++; } }
    // The image file in the slot (empty: nothing) and a count that changes with every insertion and removal.
    std::string Current(uint32_t& change) { std::lock_guard<std::mutex> g(m_); change = change_; return file_; }
    bool Occupied() { std::lock_guard<std::mutex> g(m_); return !file_.empty(); }
private:
    std::mutex m_;
    std::string file_;
    uint32_t change_ = 1;
};

MediaSlot& TheSdSlot();     // the SD card slot behind the front flap
MediaSlot& TheUsbPort();    // one of the external USB ports

} // namespace console
