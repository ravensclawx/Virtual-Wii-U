// What the window's thread and the machine's thread tell each other. The machine (app/machine.h) runs on a host
// thread of its own; the window, the menu bar and the settings live on the main thread.
#pragma once
#include <atomic>
#include <mutex>
#include <string>
#include <vector>

namespace app {

struct Frontend {
    // to the machine
    std::atomic<bool> quit{false};          // stop and save
    std::atomic<bool> turnOff{false};       // the window's thread: turn the console off (POWER), then stop and save
    std::atomic<bool> paused{false};
    std::atomic<int> consoleSync{0};        // presses of the console's red SYNC button not yet delivered
    std::atomic<int> consoleEject{0};       // the same for its EJECT button
    std::atomic<int> consolePower{0};       // presses of the console's POWER button not yet delivered
    std::atomic<bool> dumpState{false};     // write a state dump (SIGUSR1, the control pipe's "dump")
    void RequestScreenshot(const std::string& prefix) { std::lock_guard<std::mutex> lk(m_); shot_ = prefix; }
    std::string TakeScreenshotRequest() { std::lock_guard<std::mutex> lk(m_); std::string s; s.swap(shot_); return s; }
    // The control pipe's commands for the front end ("ui..."), carried out on the main thread (app/ui.h, UiCommand).
    void PostUi(std::string line) { std::lock_guard<std::mutex> lk(m_); ui_.push_back(std::move(line)); }
    std::vector<std::string> TakeUi() { std::lock_guard<std::mutex> lk(m_); std::vector<std::string> v; v.swap(ui_); return v; }

    // from the machine
    std::string missingBootKey;          // reported after the machine thread has joined
    std::string failedImage;             // read only after the machine thread has joined
    std::atomic<bool> scripted{false};      // the control pipe holds the GamePad's controls: the window leaves them alone
    std::atomic<bool> finished{false};      // the machine has stopped and everything is saved
    std::atomic<bool> consoleOn{false};     // the console has power (false: stand-by, or not started)
    // The console's lamps (console/smc.h, Lamps): the POWER lamp's colour, whether it pulses, and the
    // notification lamp's register, a byte each from the lowest.
    std::atomic<uint32_t> lamps{0};

private:
    std::mutex m_;
    std::string shot_;
    std::vector<std::string> ui_;
};

}
