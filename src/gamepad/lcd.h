#pragma once
// The screen controller of the GamePad's system chip (0xF0009400): one layer of 854 x 480, 8 bits a pixel
// through a palette (or RGB565), a gamma curve, and the decoder's picture under it.
//
// ASSUMPTIONS (PHILOSOPHY.md rule 6): how opaque the layer is over the picture, black with both switched off,
// and the timing of the scan;
// both are set out where they are used (lcd.cpp).
#include "gamepad/services.h"
#include <cstdint>
#include <memory>

namespace gamepad {

class VideoDecoder;

class Lcd {
public:
    static constexpr uint32_t kWidth = 854, kHeight = 480;

    Lcd(Services& soc, VideoDecoder& decoder);
    ~Lcd();

    void Tick(int cycles);
    bool TakeRefresh(); // The scan reached the display interrupt since the last sample.
    // What the screen shows now: kWidth x kHeight pixels, 0xAARRGGBB.
    void Render(uint32_t* out);

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace gamepad
