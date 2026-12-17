#pragma once
#include <cstddef>
#include <cstdint>
#include <vector>

namespace host {

// H.264 picture decoding on the Mac's own decoder (VideoToolbox). The video block of the graphics
// chip hands over the stream's parameter sets and one coded picture at a time, and gets the
// decoded picture back as two planes (luma, interleaved chroma).
class H264Vt {
public:
    H264Vt();
    ~H264Vt();
    H264Vt(const H264Vt&) = delete;
    H264Vt& operator=(const H264Vt&) = delete;

    struct Picture {
        uint32_t width = 0, height = 0;
        std::vector<uint8_t> luma;     // width * height
        std::vector<uint8_t> chroma;   // width * height / 2, Cb and Cr interleaved
    };
    // sps / ppsList: raw parameter set units (no start code). nals: the picture's slice units.
    // False if the Mac's decoder gave no picture.
    bool Decode(const std::vector<uint8_t>& sps, const std::vector<std::vector<uint8_t>>& ppsList,
                const std::vector<std::vector<uint8_t>>& nals, Picture& out);

private:
    struct Impl;
    Impl* impl_;
};

} // namespace host
