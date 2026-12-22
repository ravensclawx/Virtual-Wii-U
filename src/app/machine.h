// The machine: the console (console/console.h) as this program runs it, with the window for its screens, the
// host's sound output for its loudspeakers and the control pipe.
#pragma once
#include <string>
#include "console/console.h"

namespace app {

struct Frontend;
class Window;
class Audio;

struct MachineConfig : console::Config {
    std::string controlPipe;          // a FIFO with scripted input (see app/control.h); empty: none
    Window* window = nullptr;         // null: no picture is shown
    Audio* audio = nullptr;           // null: no sound is played
};

// Runs until fe.quit. Call on a thread with a large stack (the translators recurse). Returns the exit status.
int RunMachine(const MachineConfig& cfg, Frontend& fe);

}
