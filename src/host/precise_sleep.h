#pragma once
#include <chrono>
#include <thread>
#ifdef _WIN32
#include <windows.h>
#endif

namespace host {

// GamePad audio arrives every 3 ms. A normal Windows sleep can outlast
// several packets even when the requested delay is only a few microseconds.
inline void PreciseSleep(std::chrono::nanoseconds delay) {
#ifdef _WIN32
    struct Timer {
        HANDLE handle = CreateWaitableTimerExW(nullptr, nullptr, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION,
                                               TIMER_MODIFY_STATE | SYNCHRONIZE);
        ~Timer() { if (handle) CloseHandle(handle); }
    };
    static thread_local Timer timer;
    LARGE_INTEGER due;
    due.QuadPart = -(delay.count() + 99) / 100; // relative, in 100 ns units
    if (timer.handle && SetWaitableTimer(timer.handle, &due, 0, nullptr, nullptr, FALSE) &&
        WaitForSingleObject(timer.handle, INFINITE) == WAIT_OBJECT_0) return;
#endif
    std::this_thread::sleep_for(delay);
}

} // namespace host
