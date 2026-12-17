#pragma once
// The GamePad host chip's video path: the video input (0xF0009000), the H.264 encoder's output side
// (0xF0008440, tables at 0xF0008800) and the codec engine's control (0xF0008C00). The console's GamePad picture
// comes in at the input; compressed frames come out in a ring in the chip's RAM, which the firmware cuts into
// packets and sends on without reading them.
//
// WHERE THE FACTS COME FROM
// From the DRH firmware (drvvcapt, program addresses):
//   - interrupt lines: 20 video input, 17 encoder data, 16 engine, 29 a second input event (0x8c38-0x8cc2);
//   - encoder data handler 0x8770: status at +0x28 (bit 1 data, bit 0, bits 2-3 errors), acknowledged with
//     bit n + 8; ring bounds +0x2C / +0x30, the firmware's read pointer +0x20, the report at +0x3C (low 24 bits
//     the write position, bit 27 "a frame ends here"); output in units of 16 unwritten bytes then up to 0x69E
//     bytes, which is the packet header and payload sh_vstrm sends (0x226f2);
//   - what it programs at start-up: 54 x 30 macroblocks, 854 x 480, the ring at 0x170020-0x1978F0.
// From the user's own work on the same block in the GamePad (wup-homebrew kernel/src/camera.c and vdec.c, and
// cemu-gamepad's wupstream, all tested by them on real GamePads), which agrees with the above where both speak:
//   - a frame is the bare CABAC slice data of one H.264 slice: no start code, NAL header, slice header or
//     emulation prevention; picture QP 32, one reference, constrained intra prediction, no plane prediction,
//     no 8x8 transform, deblocking on; the first frame of a run is an I picture, the rest are P;
//   - ENG +0x00 bit 0 enables the encoder and reads back 0, bit 7 asks for a key frame; VIN +0x00 bit 0 runs
//     the capture and bit 1 reads 1 while a frame is in flight; VIN +0x28 bit 0 is the frame event,
//     acknowledged with bit n + 16; reading +0x3C clears the report; the ring wraps to its write start.
// The compression itself is done by x264 with their GamePad patch (third_party/x264-drh-mode.patch), behind
// host/video/h264_encoder.h.
//
// NOT MODELLED, said plainly: the raw frame the input writes into RAM and the encoder's reference store (the
// firmware reads neither); the second input event (line 29: its meaning is not known, it is never raised);
// engine faults; the rate control registers beyond the bit budget per macroblock. What the block does when the
// ring is full is an ASSUMPTION: the frame is dropped and error bit 2 is raised.
#include <cstdint>
#include <deque>
#include <functional>
#include <vector>

namespace host { class H264Encoder; }

namespace console {

struct DrhVideo {
    static constexpr uint32_t kBase = 0xF0008400u, kSize = 0xD00u;
    static constexpr int kW = 854, kH = 480;

    std::function<uint8_t*(uint32_t addr, uint32_t len)> mem;   // the chip's RAM
    bool edge = false;       // an acknowledge was written: the interrupt lines are sampled afresh
    bool trace = false;

    // The same block is in the GamePad's chip, where its input is the camera (640 x 480): gamepad/soc.cpp.
    explicit DrhVideo(int width = kW, int height = kH, const char* name = "DRH");
    const int w, h;
    const char* const tag;
    ~DrhVideo();
    void Reset();
    static bool Owns(uint32_t a) { return a - kBase < kSize; }
    uint32_t Read(uint32_t a);               // a: word-aligned address
    void Write(uint32_t a, uint32_t v);      // v: the whole word
    bool Line20() const { return (vinStatus & ~vinMask & 0xFFu) != 0; }
    bool Line17() const { return (encStatus & ~encMask & 0xFFu) != 0; }
    bool Line16() const { return (engStatus & ~engMask & 0xFFu) != 0; }

    // One picture at the input (in the DRH the console's GamePad output, 854 x 480): w x h, 4 bytes a pixel in memory order R, G, B, x.
    // Call once per refresh of that output, between runs of the chip. Null: the output is on but blank.
    void Frame(const uint8_t* rgbx, int stride);
    // The chip's clock (108 MHz periods), and when the frame being encoded is reported. The encoder announces a
    // frame's start at once (status bit 0: the firmware's handler sets up its read pointer on it, 0x8926) and
    // its data when the frame has come in, which takes most of a refresh period.
    const uint64_t* clock = nullptr;
    // The input's frame time, VIN +0x18: the firmware reads it after the input's frame event as that picture's
    // time (0x835e, once its clock is set) and sends it with the picture's packets. Modelled as the chip's
    // microsecond counter (0xF0000408) held at the frame event. ASSUMPTION: that it is held, not running.
    std::function<uint32_t()> usClock;
    uint32_t frameTime = 0;
    uint64_t due = ~0ull;
    void Publish(bool forceNow = false);

    bool Capturing() const { return (R(0xF0009000u) & 1u) != 0; }
    bool Encoding() const { return encOn && Capturing(); }
    uint64_t frames = 0, encoded = 0, keys = 0, dropped = 0, bytes = 0;

private:
    uint32_t regs[kSize / 4] = {};
    uint32_t vinStatus = 0, vinMask = 0xFF, encStatus = 0, encMask = 0xFF, engStatus = 0, engMask = 0xFF;
    uint32_t report = 0;     // +0x3C of the encoder: where it has written to
    uint32_t pendingReport = 0;
    std::deque<uint32_t> reportQueue;
    uint32_t wp = 0;         // the next byte the encoder writes
    bool encOn = false, first = true, inFlight = false;
    host::H264Encoder* enc = nullptr;   // the compression, done on the host
    struct AsyncEncoder;
    AsyncEncoder* async = nullptr;
    std::vector<uint8_t> slice, picture;
    uint64_t publishAt = ~0ull;
    bool have = false, blank = false, asyncKicked = false;   // a picture is coming in and will be compressed
    double encProfMs = 0, encProfNext = 0;
    unsigned encProfCount = 0;
    size_t encProfBytes = 0;

    uint32_t& R(uint32_t a) { return regs[(a - kBase) / 4]; }
    uint32_t R(uint32_t a) const { return regs[(a - kBase) / 4]; }
    int BitrateKbps() const;
    void WaitAsync();
    void KickAsync(bool key);
    bool Encode(const uint8_t* rgbx, int stride, bool key);
    bool PutChunks(const std::vector<uint8_t>& data, uint32_t numChunks, std::vector<uint32_t>& outReports);
};

} // namespace console
