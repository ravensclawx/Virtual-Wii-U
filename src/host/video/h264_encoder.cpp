// See h264_encoder.h.
#include "host/video/h264_encoder.h"
#include <cstdio>
#include <cstring>
#ifdef __aarch64__
#include <arm_neon.h>
#endif

#ifdef VIRTUAL_WII_U_X264_DRH
extern "C" {
#include <x264.h>
}
#endif

namespace host {

#ifdef VIRTUAL_WII_U_X264_DRH

struct H264Encoder::Impl {
    int width = 0, height = 0;
    x264_t* h = nullptr;
    x264_picture_t pic;
    bool picOk = false;
    int kbps = 0;
    int64_t pts = 0;
    ~Impl() { if (h) x264_encoder_close(h); if (picOk) x264_picture_clean(&pic); }
};

bool H264Encoder::Available() { return true; }
H264Encoder::H264Encoder(int width, int height) : p_(new Impl) { p_->width = width; p_->height = height; }
H264Encoder::~H264Encoder() { delete p_; }

bool H264Encoder::Encode(const uint8_t* rgbx, int stride, int kbps, bool key, std::vector<uint8_t>& slice) {
    Impl* enc = p_;
    const int kW = enc->width, kH = enc->height;
    if (enc->h && enc->kbps != kbps) { x264_encoder_close(enc->h); enc->h = nullptr; key = true; }
    if (!enc->h) {
        x264_param_t p;
        x264_param_default_preset(&p, "ultrafast", "zerolatency");
        // The stream the GamePad's decoder takes: these are the settings of cemu-gamepad's wupstream.
        // Explicitly enable deblock=0:0 because ultrafast disables deblocking, while the GamePad decoder runs it on.
        static const char* const set[][2] = { { "drh-mode", "1" }, { "ref", "1" }, { "bframes", "0" }, { "cabac", "1" },
            { "deblock", "0:0" }, { "constrained-intra", "1" }, { "intra-refresh", "0" }, { "weightp", "0" }, { "8x8dct", "0" },
            { "chroma-qp-offset", "0" }, { "mvrange", "64" }, { "partitions", "i4x4" }, { "scenecut", "0" },
            { "keyint", "infinite" }, { "slices", "1" }, { "sliced-threads", "0" }, { "threads", "1" }, { "aud", "0" },
            { "ipratio", "1.0" } };
        for (const auto& s : set)
            if (x264_param_parse(&p, s[0], s[1]) < 0) { std::printf("[DRH] video: this x264 does not know %s: it is not the patched build\n", s[0]); return false; }
        p.i_width = kW; p.i_height = kH; p.i_csp = X264_CSP_I420; p.i_fps_num = 60000; p.i_fps_den = 1001;
        p.rc.i_rc_method = X264_RC_CRF; p.rc.f_rf_constant = 18;
        p.rc.i_vbv_max_bitrate = kbps; p.rc.i_vbv_buffer_size = kbps / 60 > 0 ? kbps / 60 : 1;
        p.i_log_level = X264_LOG_ERROR;
        x264_param_apply_profile(&p, "high");
        enc->h = x264_encoder_open(&p);
        if (!enc->h) { std::printf("[DRH] video: the encoder could not be opened\n"); return false; }
        if (!enc->picOk) { if (x264_picture_alloc(&enc->pic, X264_CSP_I420, kW, kH) < 0) return false; enc->picOk = true; }
        enc->kbps = kbps;
        std::printf("[DRH] video: encoder open, %d x %d, at most %d kbit/s\n", kW, kH, kbps);
    }
    x264_picture_t& pic = enc->pic;
    uint8_t* Y = pic.img.plane[0]; uint8_t* U = pic.img.plane[1]; uint8_t* V = pic.img.plane[2];
    const int ys = pic.img.i_stride[0], cs = pic.img.i_stride[1];
    if (!rgbx) {
        for (int y = 0; y < kH; y++) std::memset(Y + y * ys, 16, kW);
        for (int y = 0; y < kH / 2; y++) { std::memset(U + y * cs, 128, kW / 2); std::memset(V + y * cs, 128, kW / 2); }
    } else {
        // BT.601, limited range (ASSUMPTION: the real input's matrix is not known).
        for (int y = 0; y < kH; y += 2) {
            const uint8_t* r0 = rgbx + size_t(y) * stride; const uint8_t* r1 = r0 + stride;
            uint8_t* y0 = Y + y * ys; uint8_t* y1 = y0 + ys;
            uint8_t* u = U + (y / 2) * cs; uint8_t* v = V + (y / 2) * cs;
            int x = 0;
#ifdef __aarch64__
            const uint8x16_t c66 = vdupq_n_u8(66), c129 = vdupq_n_u8(129), c25 = vdupq_n_u8(25);
            const uint16x8_t yBias = vdupq_n_u16(128 + 4096);
            const int16x8_t cuR = vdupq_n_s16(-38), cuG = vdupq_n_s16(-74), cuB = vdupq_n_s16(112);
            const int16x8_t cvR = vdupq_n_s16(112), cvG = vdupq_n_s16(-94), cvB = vdupq_n_s16(-18);
            const int16x8_t cBias = vdupq_n_s16(128);
            for (; x + 16 <= kW; x += 16) {
                uint8x16x4_t p0 = vld4q_u8(r0 + x * 4);
                uint8x16x4_t p1 = vld4q_u8(r1 + x * 4);
                auto luma16 = [&](const uint8x16x4_t& p) -> uint8x16_t {
                    uint16x8_t lo = vmlal_u8(yBias, vget_low_u8(p.val[0]), vget_low_u8(c66));
                    lo = vmlal_u8(lo, vget_low_u8(p.val[1]), vget_low_u8(c129));
                    lo = vmlal_u8(lo, vget_low_u8(p.val[2]), vget_low_u8(c25));
                    uint16x8_t hi = vmlal_high_u8(yBias, p.val[0], c66);
                    hi = vmlal_high_u8(hi, p.val[1], c129);
                    hi = vmlal_high_u8(hi, p.val[2], c25);
                    return vcombine_u8(vshrn_n_u16(lo, 8), vshrn_n_u16(hi, 8));
                };
                vst1q_u8(y0 + x, luma16(p0));
                vst1q_u8(y1 + x, luma16(p1));
                // 2x2 box average for chroma (8 output pairs from 16x2 pixels)
                uint16x8_t sr = vaddq_u16(vpaddlq_u8(p0.val[0]), vpaddlq_u8(p1.val[0]));
                uint16x8_t sg = vaddq_u16(vpaddlq_u8(p0.val[1]), vpaddlq_u8(p1.val[1]));
                uint16x8_t sb = vaddq_u16(vpaddlq_u8(p0.val[2]), vpaddlq_u8(p1.val[2]));
                int16x8_t ar = vreinterpretq_s16_u16(vrshrq_n_u16(sr, 2));
                int16x8_t ag = vreinterpretq_s16_u16(vrshrq_n_u16(sg, 2));
                int16x8_t ab = vreinterpretq_s16_u16(vrshrq_n_u16(sb, 2));
                int16x8_t uu = vmlaq_s16(vmlaq_s16(vmlaq_s16(cBias, ar, cuR), ag, cuG), ab, cuB);
                int16x8_t vv = vmlaq_s16(vmlaq_s16(vmlaq_s16(cBias, ar, cvR), ag, cvG), ab, cvB);
                vst1_u8(u + x / 2, vadd_u8(vreinterpret_u8_s8(vshrn_n_s16(uu, 8)), vdup_n_u8(128)));
                vst1_u8(v + x / 2, vadd_u8(vreinterpret_u8_s8(vshrn_n_s16(vv, 8)), vdup_n_u8(128)));
            }
#endif
            for (; x < kW; x += 2) {
                int sr = 0, sg = 0, sb = 0;
                for (int k = 0; k < 2; k++) {
                    const uint8_t* a = r0 + (x + k) * 4; const uint8_t* b = r1 + (x + k) * 4;
                    y0[x + k] = uint8_t((66 * a[0] + 129 * a[1] + 25 * a[2] + 128 + 4096) >> 8);
                    y1[x + k] = uint8_t((66 * b[0] + 129 * b[1] + 25 * b[2] + 128 + 4096) >> 8);
                    sr += a[0] + b[0]; sg += a[1] + b[1]; sb += a[2] + b[2];
                }
                sr = (sr + 2) >> 2; sg = (sg + 2) >> 2; sb = (sb + 2) >> 2;
                u[x / 2] = uint8_t((-38 * sr - 74 * sg + 112 * sb + 128 + 32768) >> 8);
                v[x / 2] = uint8_t((112 * sr - 94 * sg - 18 * sb + 128 + 32768) >> 8);
            }
        }
    }
    pic.i_type = key ? X264_TYPE_IDR : X264_TYPE_AUTO;
    pic.i_pts = enc->pts++;
    x264_nal_t* nal = nullptr; int count = 0; x264_picture_t out;
    if (x264_encoder_encode(enc->h, &nal, &count, &pic, &out) < 0) return false;
    slice.clear();
    for (int i = 0; i < count; i++) {                        // slices only: without start code, NAL header, escapes
        if (nal[i].i_type != NAL_SLICE && nal[i].i_type != NAL_SLICE_IDR) continue;
        const uint8_t* d = nal[i].p_payload;
        const int n = nal[i].i_payload, s = d[2] == 1 ? 3 : 4;
        int zeros = 0;
        for (int k = s + 1; k < n; k++) {
            if (zeros >= 2 && d[k] == 3) { zeros = 0; continue; }
            zeros = d[k] ? 0 : zeros + 1;
            slice.push_back(d[k]);
        }
    }
    return !slice.empty();
}

#else

struct H264Encoder::Impl {};
bool H264Encoder::Available() { return false; }
H264Encoder::H264Encoder(int, int) {}
H264Encoder::~H264Encoder() { delete p_; }
bool H264Encoder::Encode(const uint8_t*, int, int, bool, std::vector<uint8_t>&) { return false; }

#endif

} // namespace host
