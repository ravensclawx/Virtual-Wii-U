#include "host/video/h264_decoder.h"
#import <CoreMedia/CoreMedia.h>
#import <CoreVideo/CoreVideo.h>
#import <VideoToolbox/VideoToolbox.h>
#include <cstdio>
#include <cstring>

namespace host {

struct H264Vt::Impl {
    CMVideoFormatDescriptionRef format = nullptr;
    VTDecompressionSessionRef session = nullptr;
    std::vector<uint8_t> sps;
    std::vector<std::vector<uint8_t>> pps;
    Picture* out = nullptr;
    bool got = false;

    void Close() {
        if (session) { VTDecompressionSessionInvalidate(session); CFRelease(session); session = nullptr; }
        if (format) { CFRelease(format); format = nullptr; }
    }
    static void Output(void* refcon, void*, OSStatus status, VTDecodeInfoFlags, CVImageBufferRef image, CMTime, CMTime) {
        auto* self = static_cast<Impl*>(refcon);
        if (status != noErr || !image || !self->out) { if (status != noErr) std::printf("[H264] decoder reported error %d\n", int(status)); return; }
        CVPixelBufferLockBaseAddress(image, kCVPixelBufferLock_ReadOnly);
        Picture& p = *self->out;
        const size_t w = CVPixelBufferGetWidthOfPlane(image, 0), h = CVPixelBufferGetHeightOfPlane(image, 0);
        const size_t ch = CVPixelBufferGetHeightOfPlane(image, 1);
        p.width = uint32_t(w); p.height = uint32_t(h);
        p.luma.resize(w * h); p.chroma.resize(w * ch);
        const uint8_t* y = static_cast<const uint8_t*>(CVPixelBufferGetBaseAddressOfPlane(image, 0));
        const uint8_t* c = static_cast<const uint8_t*>(CVPixelBufferGetBaseAddressOfPlane(image, 1));
        const size_t ys = CVPixelBufferGetBytesPerRowOfPlane(image, 0), cs = CVPixelBufferGetBytesPerRowOfPlane(image, 1);
        for (size_t r = 0; r < h; r++) std::memcpy(&p.luma[r * w], y + r * ys, w);
        for (size_t r = 0; r < ch; r++) std::memcpy(&p.chroma[r * w], c + r * cs, w);
        CVPixelBufferUnlockBaseAddress(image, kCVPixelBufferLock_ReadOnly);
        self->got = true;
    }
    bool Open() {
        Close();
        std::vector<const uint8_t*> ptrs{ sps.data() };
        std::vector<size_t> sizes{ sps.size() };
        for (auto& p : pps) { ptrs.push_back(p.data()); sizes.push_back(p.size()); }
        OSStatus st = CMVideoFormatDescriptionCreateFromH264ParameterSets(kCFAllocatorDefault, ptrs.size(), ptrs.data(), sizes.data(), 4, &format);
        if (st != noErr) { std::printf("[H264] parameter sets rejected (%d)\n", int(st)); return false; }
        NSDictionary* attrs = @{ (id)kCVPixelBufferPixelFormatTypeKey : @(kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange) };
        VTDecompressionOutputCallbackRecord cb{ Output, this };
        st = VTDecompressionSessionCreate(kCFAllocatorDefault, format, nullptr, (__bridge CFDictionaryRef)attrs, &cb, &session);
        if (st != noErr) { std::printf("[H264] decoder session not created (%d)\n", int(st)); Close(); return false; }
        return true;
    }
};

H264Vt::H264Vt() : impl_(new Impl) {}
H264Vt::~H264Vt() { impl_->Close(); delete impl_; }

bool H264Vt::Decode(const std::vector<uint8_t>& sps, const std::vector<std::vector<uint8_t>>& ppsList,
                    const std::vector<std::vector<uint8_t>>& nals, Picture& out) {
    @autoreleasepool {
        if (!impl_->session || sps != impl_->sps || ppsList != impl_->pps) {
            impl_->sps = sps; impl_->pps = ppsList;
            if (!impl_->Open()) return false;
        }
        std::vector<uint8_t> avcc;
        for (auto& n : nals) {
            const uint32_t len = uint32_t(n.size());
            const uint8_t be[4] = { uint8_t(len >> 24), uint8_t(len >> 16), uint8_t(len >> 8), uint8_t(len) };
            avcc.insert(avcc.end(), be, be + 4);
            avcc.insert(avcc.end(), n.begin(), n.end());
        }
        CMBlockBufferRef block = nullptr;
        OSStatus st = CMBlockBufferCreateWithMemoryBlock(kCFAllocatorDefault, nullptr, avcc.size(), kCFAllocatorDefault, nullptr, 0, avcc.size(), kCMBlockBufferAssureMemoryNowFlag, &block);
        if (st != noErr) return false;
        CMBlockBufferReplaceDataBytes(avcc.data(), block, 0, avcc.size());
        CMSampleBufferRef sample = nullptr;
        const size_t sampleSize = avcc.size();
        st = CMSampleBufferCreateReady(kCFAllocatorDefault, block, impl_->format, 1, 0, nullptr, 1, &sampleSize, &sample);
        CFRelease(block);
        if (st != noErr) return false;
        impl_->out = &out; impl_->got = false;
        VTDecodeInfoFlags info = 0;
        st = VTDecompressionSessionDecodeFrame(impl_->session, sample, 0, nullptr, &info);   // synchronous
        VTDecompressionSessionWaitForAsynchronousFrames(impl_->session);
        CFRelease(sample);
        impl_->out = nullptr;
        if (st != noErr) std::printf("[H264] decode failed (%d)\n", int(st));
        return impl_->got;
    }
}

} // namespace host
