#pragma once
// H.264 compression on the host, for a chip model whose encoder block is answered at its real interface and
// whose compression is done here (rule 4 of PHILOSOPHY.md). The one user is the DRH's encoder (console/drh/video.h).
//
// STAND-IN: the compression is done by x264 carrying the GamePad patch (third_party/x264-drh-mode.patch, GPL;
// tools/build_x264_drh.sh builds it). The build takes it in when it is there (VIRTUAL_WII_U_X264_DRH); without it
// Available() is false and nothing is ever put out.
#include <cstdint>
#include <vector>

namespace host {

class H264Encoder {
public:
    // False: this build has no encoder.
    static bool Available();

    H264Encoder(int width, int height);
    ~H264Encoder();
    H264Encoder(const H264Encoder&) = delete;
    H264Encoder& operator=(const H264Encoder&) = delete;

    // Compresses one picture into the stream the GamePad's decoder takes: one slice per picture.
    //   rgbx, stride: the picture, 4 bytes a pixel in memory order R, G, B, x; null for a blank one.
    //   kbps: the most the stream may take. A change opens the encoder anew, and the picture is then a key frame.
    //   key: an I picture that starts a new sequence; otherwise a P picture.
    // On success `slice` holds the bare slice data: no start code, NAL header or emulation prevention. False,
    // with `slice` as it was, when the encoder gave nothing.
    bool Encode(const uint8_t* rgbx, int stride, int kbps, bool key, std::vector<uint8_t>& slice);

private:
    struct Impl;
    Impl* p_ = nullptr;
};

} // namespace host
