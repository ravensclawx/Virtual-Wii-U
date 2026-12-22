// The control pipe. Scripted input: text commands arrive on a FIFO and set what a person would do to the
// GamePad (the same buttons, sticks and touch panel the window's keyboard and mouse work). Durations are
// in guest milliseconds.
//   touch X Y [ms]   press NAME[+NAME..] [ms]   stick LX LY [ms]   motion AX AY AZ GX GY GZ   turn GX GY GZ [ms]
//   padsync   tv   amiibo FILE|off      (the GamePad's SYNC and TV buttons, a tag on its reader)
//   classic in | pro | out | press NAMES MS | stick LX LY RX RY | triggers L R (0..1000)
//   pro sync | press NAMES MS | stick LX LY RX RY   (the Wii U Pro Controller)
//   remote sync | press NAMES MS | point X Y [pad] | away   (the Wii Remote; X Y in thousandths of the television's
//                                                         screen, or with "pad" of the GamePad's)
//   disc FILE   (a disc image into the drive; eject takes it out)
//   synchold   (SYNC held: the console forgets every paired controller)
//   sync   power   eject   (the console's SYNC, POWER and EJECT buttons)   shot PREFIX   pause   resume   dump   quit
//   ui...   the front end's windows (app/gui/ui_commands.cpp: uishot, uiopen, uimenu, uiclick, uiset, uikey...)
#pragma once
#include <cstdint>
#include <chrono>
#include <functional>
#include <string>
#include "gamepad/gamepad.h"

namespace app {

struct Frontend;

class Control {
public:
    // `pressSync`: the console's red SYNC button. `shot`: writes the screens to files that start with a prefix.
    Control(Frontend& fe, std::function<void()> pressSync, std::function<void(const std::string&)> shot)
        : fe_(fe), pressSync_(std::move(pressSync)), shot_(std::move(shot)) {}

    void Open(const std::string& fifo);   // empty: there is no pipe
    void Close();
    // Takes the commands that have arrived and lets go of what a finished one held. `tbNow`: the console's
    // time in Espresso timebase ticks. Sets `quit` when told to quit.
    void Poll(uint64_t tbNow, bool& quit);

private:
    Frontend& fe_;
    std::function<void()> pressSync_;
    std::function<void(const std::string&)> shot_;
    struct Scripted { gamepad::Input pad{}; uint64_t releaseTb = 0; bool active = false; } scripted_;
    struct ScriptedTurn { uint64_t endTb = 0; bool active = false; int16_t acc[3] = {0, 0, 0}; } scriptedTurn_; // timed gyroscope rate
    struct Press {
        std::chrono::steady_clock::time_point until{};
        uint32_t mask = 0;
    } remotePress_, proPress_, classicPress_;
    int fd_ = -1;                 // Linux: the FIFO
#if defined(_WIN32)
    void* pipe_ = nullptr;        // the named pipe (a HANDLE)
#endif
    // Reads what has arrived on the pipe, without waiting; <= 0 when nothing has.
    long ReadPipe(char* buf, size_t size);
    std::string buf_;
};

}
