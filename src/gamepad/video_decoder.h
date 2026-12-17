#pragma once
// The GamePad's H.264 decoder: the stream unit at 0xF0008480 and the engine's control at 0xF0008C00.
//
// Modelled at its registers, as the firmware's video output driver uses them (LVC, drvvout, 0x17400-0x1a700):
//
//   stream unit
//   +0x00  a picture to decode: bit 24 and the address where its data ends (0x18106). The driver adds one only
//          while +0x34 holds less than 4 (0x18996).
//   +0x0C  control (bit 0 from a setting, 0x17ee0). Kept, no effect here.
//   +0x24  start of the stream's ring in memory, +0x28 its end (0x175e2). Before a start the driver writes 0,
//          then where the first picture's data begins, then the ring's start again (0x18186-0x1819a).
//   +0x2C  how far the decoder has read; the driver works out the ring's free room from it (0x192fa).
//   +0x30  bits 0-7 events (0: a picture is decoded, handler 0x17916 -> the driver's event 0x40; 1: an error),
//          bits 8-15 written with 1 to clear the event, bits 16-23 masks (1 = off). Interrupt line 18.
//   +0x34  bits 0-2: pictures waiting.
//   +0x38  written 0 at a stop (0x17b4e). Kept, no effect here.
//
//   engine
//   +0x00  bit 16 written to start (0x17f86), bit 17 to stop (0x17a46).
//   +0x74  bit 9 written with others to flush at a stop; the driver waits to read bits 3, 4 and 9 set (0x17aa6).
//
// What comes out of the registers alone cannot be known from the firmware, so these are ASSUMPTIONS:
//   - the first write to +0x24 after a 0 sets the read position. The driver writes there the end of the first
//     picture's data less its size (0x1818e-0x18198), without regard for the ring's bounds: when that picture
//     runs over the ring's end the value lies below the ring's start. Taken as one ring length further on;
//   - bits 16 and 17 of the engine's control act when written and read back 0 (the driver ORs each into the
//     value it reads, so a stored bit could not tell a stop from a start);
//   - a picture takes 5 ms to decode;
//   - the stream itself: each picture is the CABAC data of one H.264 slice with no header in front, 864 x 480
//     (shown 854 wide), slice QP 32, one reference picture, in-loop filter on, constrained intra prediction;
//     the first picture after a start is an IDR picture, the others P pictures. This is the format of the
//     user's cemu-gamepad / wup-homebrew work, and what Virtual-Wii-U's DRH encoder model sends.
//
// The decoding itself is done by the Mac (VideoToolbox): a parameter set and a slice header are put in front of
// each picture's data. The picture store in the GamePad's memory is not written: nothing reads it.
// The picture shown changes when the display's scan reaches the line in the LCD's +0xF8 (lcd.cpp).
//
#include <functional>
#include "gamepad/services.h"
#include <cstdint>
#include <memory>

namespace gamepad {

class VideoDecoder {
public:
    explicit VideoDecoder(Services& soc);
    ~VideoDecoder();

    void Tick(int cycles);
    // The codec engine (0xF0008C00) also serves the encoder (the camera's): each word written there is shown.
    void OnEngineWrite(std::function<void(uint32_t offset, uint32_t word)> seen);
    // The screen takes the newest decoded picture.
    void Flip();
    // The picture on the screen (854 x 480, 0xAARRGGBB), or null before the first.
    const uint32_t* Shown() const;

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace gamepad
