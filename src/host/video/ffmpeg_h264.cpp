#include "host/video/ffmpeg_h264.h"
#include <algorithm>
#include <cstdio>
extern "C" {
#include <libavcodec/avcodec.h>
#include <libavutil/frame.h>
#include <libavutil/log.h>
}

namespace host {

// Pictures are taken where FFmpeg decodes them, not from its output queue. FFmpeg hands pictures out in display
// order and drops a picture that comes after a later one in that order (a B-frame decoded after the picture it
// precedes, which the low-delay setting does not wait for); the chips this serves (the UVD, the GamePad's decoder)
// write every picture to its place as it is decoded. With one thread and whole pictures in a packet, the picture
// is finished when avcodec_send_packet returns, in the buffer the decoder last asked get_buffer2 for: that buffer
// is kept referenced here and read.
struct FfH264::Impl {
    AVCodecContext* ctx = nullptr;
    AVPacket* pkt = nullptr;
    AVFrame* frame = nullptr;
    // The newest picture buffer the decoder took.
    AVFrame* held = nullptr;
    uint64_t allocations = 0;

    static int GetBuffer(AVCodecContext* c, AVFrame* f, int flags) {
        const int r = avcodec_default_get_buffer2(c, f, flags);
        if (r < 0) return r;
        Impl* d = static_cast<Impl*>(c->opaque);
        av_frame_unref(d->held);
        if (av_frame_ref(d->held, f) >= 0) d->allocations++;
        return 0;
    }
    bool Open() {
        if (ctx) return true;
        av_log_set_level(AV_LOG_ERROR);
        const AVCodec* codec = avcodec_find_decoder(AV_CODEC_ID_H264);
        if (!codec) { std::printf("[H264] FFmpeg has no H.264 decoder\n"); return false; }
        ctx = avcodec_alloc_context3(codec);
        if (!ctx) return false;
        ctx->flags |= AV_CODEC_FLAG_LOW_DELAY;
        ctx->thread_count = 1;   // the picture must be finished when the packet has been sent
        ctx->opaque = this;
        ctx->get_buffer2 = &GetBuffer;
        if (avcodec_open2(ctx, codec, nullptr) < 0) { std::printf("[H264] FFmpeg's decoder could not be opened\n"); avcodec_free_context(&ctx); return false; }
        pkt = av_packet_alloc();
        frame = av_frame_alloc();
        held = av_frame_alloc();
        return pkt && frame && held;
    }
    void Close() {
        if (held) av_frame_free(&held);
        if (frame) av_frame_free(&frame);
        if (pkt) av_packet_free(&pkt);
        if (ctx) avcodec_free_context(&ctx);
    }
};

FfH264::FfH264() : impl_(new Impl) {}
FfH264::~FfH264() { impl_->Close(); delete impl_; }
void FfH264::Reset() { impl_->Close(); }

void FfH264::Append(std::vector<uint8_t>& out, const uint8_t* nal, size_t n) {
    static const uint8_t kStart[4] = { 0, 0, 0, 1 };
    out.insert(out.end(), kStart, kStart + 4);
    out.insert(out.end(), nal, nal + n);
}

bool FfH264::Decode(const uint8_t* annexB, size_t n, Frame& out) {
    if (!impl_->Open()) return false;
    Impl& d = *impl_;
    av_packet_unref(d.pkt);
    if (av_new_packet(d.pkt, int(n)) < 0) return false;
    std::copy(annexB, annexB + n, d.pkt->data);
    const uint64_t before = d.allocations;
    const int sent = avcodec_send_packet(d.ctx, d.pkt);
    // Whatever FFmpeg queued for output is not used: take it out so the queue never fills.
    for (;;) {
        av_frame_unref(d.frame);
        if (avcodec_receive_frame(d.ctx, d.frame) < 0) break;
    }
    av_frame_unref(d.frame);
    if (sent < 0 || d.allocations == before) return false;   // no picture was decoded from this packet
    const AVFrame& f = *d.held;
    out = {};
    out.width = uint32_t(d.ctx->width ? d.ctx->width : f.width);
    out.height = uint32_t(d.ctx->height ? d.ctx->height : f.height);
    out.y = f.data[0]; out.yStride = f.linesize[0];
    switch (f.format) {
    case AV_PIX_FMT_YUV420P: case AV_PIX_FMT_YUVJ420P:
        out.u = f.data[1]; out.uStride = f.linesize[1]; out.v = f.data[2]; out.vStride = f.linesize[2];
        return true;
    case AV_PIX_FMT_NV12:
        out.uv = f.data[1]; out.uvStride = f.linesize[1];
        return true;
    default:
        std::printf("[H264] FFmpeg gave pixel format %d, which is not 4:2:0 8-bit\n", f.format);
        return false;
    }
}

} // namespace host
