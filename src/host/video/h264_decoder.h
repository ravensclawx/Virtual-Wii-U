#pragma once
#include <cstddef>
#include <cstdint>
#include <vector>

namespace host {

// H.264 picture decoding on the host (FFmpeg). The video block of the graphics
// chip hands over the stream's parameter sets and one coded picture at a time, and gets the
// decoded picture back as two planes (luma, interleaved chroma).
class H264Decoder {
public:
    H264Decoder();
    ~H264Decoder();
    H264Decoder(const H264Decoder&) = delete;
    H264Decoder& operator=(const H264Decoder&) = delete;

    struct Picture {
        uint32_t width = 0, height = 0;
        std::vector<uint8_t> luma;     // width * height
        std::vector<uint8_t> chroma;   // width * height / 2, Cb and Cr interleaved
    };
    // sps / ppsList: raw parameter set units (no start code). nals: the picture's slice units.
    // False if the decoder gave no picture.
    bool Decode(const std::vector<uint8_t>& sps, const std::vector<std::vector<uint8_t>>& ppsList,
                const std::vector<std::vector<uint8_t>>& nals, Picture& out);

private:
    struct Impl;
    Impl* impl_;
};

} // namespace host
