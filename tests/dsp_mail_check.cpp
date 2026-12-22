#include "cpu/dsp/dsp.h"
#include <chrono>
#include <thread>

int main() {
    using namespace std::chrono_literals;
    console::DspCore dsp;
    // Poll the incoming mailbox, echo the low half of the message and halt.
    constexpr uint8_t task[] = {
        0x00, 0xde, 0xff, 0xfe, // LR ACM0, mail high
        0x02, 0xa0, 0x80, 0x00, // ANDF ACM0, pending bit
        0x02, 0x9d, 0x00, 0x00, // jump back if clear
        0x00, 0xc0, 0xff, 0xff, // LR AR0, mail low
        0x00, 0xe0, 0xff, 0xfd, // SR reply low, AR0
        0x00, 0x21              // HALT
    };
    for (unsigned i = 1; i <= 16; ++i) {
        dsp.Reset();
        dsp.SetHalted(true);
        dsp.StartTask(task, sizeof task, 0, nullptr, 0, 0, 0);
        if (!dsp.Running()) return 1;
        dsp.SetHalted(false);
        const auto deadline = std::chrono::steady_clock::now() + 1s;
        while (dsp.Busy() && std::chrono::steady_clock::now() < deadline)
            std::this_thread::sleep_for(50us);
        if (dsp.Busy()) return 1;
        dsp.CpuWriteMail(i);
        while (dsp.Running() && std::chrono::steady_clock::now() < deadline)
            std::this_thread::sleep_for(50us);
        if (dsp.Running() || dsp.CpuMailPending() || dsp.CpuReadMail() != (0x80000000u | i)) return 1;
    }
    // Shutdown while a program is computing continuously, without a
    // mailbox wait or HALT instruction that would release the worker lock.
    constexpr uint8_t loop[] = {0x00, 0x00, 0x02, 0x9f, 0x00, 0x00};
    dsp.Reset();
    dsp.SetHalted(false);
    const auto before = dsp.stepsRun.load();
    dsp.StartTask(loop, sizeof loop, 0, nullptr, 0, 0, 0);
    const auto timeout = std::chrono::steady_clock::now() + 1s;
    while (dsp.stepsRun.load() == before && std::chrono::steady_clock::now() < timeout)
        std::this_thread::sleep_for(50us);
    if (dsp.stepsRun.load() == before || !dsp.Running()) return 2;
    return 0;
}
