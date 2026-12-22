// H.264 decoding with FFmpeg's decoder (libavcodec). One instance is one stream:
// pictures that refer to earlier ones must go through the same instance. Each picture comes out as it is decoded,
// in decode order, as a hardware decoder writes it (B-frames included; see ffmpeg_h264.cpp).
#pragma once
#include <cstddef>
#include <cstdint>
#include <vector>

namespace host {

class FfH264 {
public:
    FfH264();
    ~FfH264();
    FfH264(const FfH264&) = delete;
    FfH264& operator=(const FfH264&) = delete;

    // A decoded picture, 4:2:0, valid until the next Decode.
    struct Frame {
        uint32_t width = 0, height = 0;
        const uint8_t* y = nullptr; const uint8_t* u = nullptr; const uint8_t* v = nullptr;
        int yStride = 0, uStride = 0, vStride = 0;
        const uint8_t* uv = nullptr; int uvStride = 0;   // set instead of u and v when the decoder gives NV12
    };
    // `annexB`: NAL units each after a 00 00 00 01 start code. True when a picture came out.
    bool Decode(const uint8_t* annexB, size_t n, Frame& out);
    void Reset();                    // forget the stream (new parameter sets)

    // Appends a start code and the unit to `out`.
    static void Append(std::vector<uint8_t>& out, const uint8_t* nal, size_t n);

private:
    struct Impl;
    Impl* impl_;
};

} // namespace host
