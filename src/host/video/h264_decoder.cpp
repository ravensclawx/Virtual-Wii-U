// host::H264Decoder: see h264_decoder.h. Decoded by FFmpeg.
#include "host/video/h264_decoder.h"
#include "host/video/ffmpeg_h264.h"
#include <cstring>

namespace host {

struct H264Decoder::Impl {
    FfH264 dec;
    std::vector<uint8_t> sps;
    std::vector<std::vector<uint8_t>> pps;
    bool open = false;
};

H264Decoder::H264Decoder() : impl_(new Impl) {}
H264Decoder::~H264Decoder() { delete impl_; }

bool H264Decoder::Decode(const std::vector<uint8_t>& sps, const std::vector<std::vector<uint8_t>>& ppsList,
                    const std::vector<std::vector<uint8_t>>& nals, Picture& out) {
    Impl& d = *impl_;
    std::vector<uint8_t> stream;
    if (!d.open || sps != d.sps || ppsList != d.pps) {
        d.dec.Reset();
        d.sps = sps; d.pps = ppsList; d.open = true;
    }
    // Parameter sets go in front of every picture: FFmpeg keeps the newest, and a picture never lacks them.
    FfH264::Append(stream, sps.data(), sps.size());
    for (const auto& p : ppsList) FfH264::Append(stream, p.data(), p.size());
    for (const auto& n : nals) FfH264::Append(stream, n.data(), n.size());
    FfH264::Frame f;
    if (!d.dec.Decode(stream.data(), stream.size(), f)) return false;
    // Two planes: luma, then Cb and Cr interleaved (NV12).
    const uint32_t w = f.width, h = f.height, ch = (h + 1) / 2, cw = (w + 1) / 2;
    out.width = w; out.height = h;
    out.luma.resize(size_t(w) * h);
    out.chroma.resize(size_t(w) * ch);
    for (uint32_t r = 0; r < h; r++) std::memcpy(&out.luma[size_t(r) * w], f.y + size_t(r) * f.yStride, w);
    for (uint32_t r = 0; r < ch; r++) {
        uint8_t* dst = &out.chroma[size_t(r) * w];
        if (f.uv) { std::memcpy(dst, f.uv + size_t(r) * f.uvStride, w); continue; }
        const uint8_t* u = f.u + size_t(r) * f.uStride; const uint8_t* v = f.v + size_t(r) * f.vStride;
        for (uint32_t x = 0; x < cw && 2 * x + 1 < w + 1; x++) { dst[2 * x] = u[x]; if (2 * x + 1 < w) dst[2 * x + 1] = v[x]; }
    }
    return true;
}

} // namespace host
