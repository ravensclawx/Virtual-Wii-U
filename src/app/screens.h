// The console's two pictures as the program shows them: the television and the GamePad's screen to the window,
// and to PNG files.
#pragma once
#include <cstdint>
#include <string>
#include <vector>

namespace console { class Console; }

namespace app {

class Window;

class Screens {
public:
    Screens();
    // Shows both screens. A screen whose newest image is a GPU render target is presented straight
    // from that texture; only screens drawn into guest RAM are copied out.
    // `board` null: the console is in stand-by; its outputs are dark, the GamePad's own screen goes on.
    void Present(console::Console* board, Window& window);
    // <prefix>_tv.png, <prefix>_drc.png and, with the built-in GamePad, <prefix>_pad.png.
    void Write(console::Console* board, const std::string& prefix);

private:
    std::vector<uint8_t> padFb_, tvFb_, drcFb_, wiiFb_;
    std::vector<uint32_t> scanCols_;
};

}
