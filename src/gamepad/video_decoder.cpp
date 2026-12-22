// See video_decoder.h.
#include "debug/switches.h"
#include "gamepad/video_decoder.h"
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <vector>
#include "host/video/ffmpeg_h264.h"

#define VDEC_IRQ 18
#define PIC_W 854
#define PIC_H 480
#define DECODE_CYCLES 108000            /* 1 ms at 108 MHz */

namespace gamepad {

struct VideoDecoder::Impl {
    Services& soc;

    uint32_t vr[0x40 / 4] = {}, er[0x100 / 4] = {};
    uint32_t rp = 0; bool rp_arm = false;
    uint32_t queue[8] = {}; int qn = 0;
    bool running = false, first_pic = false;
    uint32_t events = 0;
    int64_t busy = 0;
    unsigned frame_num = 0, idr_id = 0;
    int trace = 0;                 /* pad.vdec */

    std::vector<uint32_t> decoded = std::vector<uint32_t>(PIC_W * PIC_H), shown = std::vector<uint32_t>(PIC_W * PIC_H);
    bool have_decoded = false, have_shown = false;
    unsigned long n_pictures = 0, n_errors = 0;

    /* ------------------------------------------------------------ the host's decoder */
    struct Bits { uint8_t *p; size_t n, cap; uint32_t acc; int bits; };
    static void PutByte(Bits *b, uint8_t v) {
        if (b->n == b->cap) { b->cap = b->cap ? b->cap * 2 : 256; b->p = (uint8_t *)realloc(b->p, b->cap); }
        b->p[b->n++] = v;
    }
    static void PutBits(Bits *b, uint32_t v, int n) {
        for (int i = n - 1; i >= 0; i--) {
            b->acc = b->acc << 1 | ((v >> i) & 1);
            if (++b->bits == 8) { PutByte(b, (uint8_t)b->acc); b->acc = 0; b->bits = 0; }
        }
    }
    static void PutUe(Bits *b, uint32_t v) {
        int len = 0; for (uint32_t t = v + 1; t > 1; t >>= 1) len++;
        PutBits(b, 0, len); PutBits(b, v + 1, len + 1);
    }
    static void PutSe(Bits *b, int v) { PutUe(b, v > 0 ? (uint32_t)(2 * v - 1) : (uint32_t)(-2 * v)); }
    static void PutTrailing(Bits *b) { PutBits(b, 1, 1); while (b->bits) PutBits(b, 0, 1); }

    /* The stream's parameter sets, which the GamePad's decoder holds in itself: the encoder sends slices alone. */
    static void BuildParameterSets(Bits *sps, Bits *pps) {
        PutBits(sps, 0x67, 8); PutBits(sps, 77, 8); PutBits(sps, 0, 8); PutBits(sps, 31, 8);   /* main profile, level 3.1 */
        PutUe(sps, 0);                   /* id */
        PutUe(sps, 0);                   /* frame numbers of 4 bits */
        PutUe(sps, 2);                   /* picture order: as decoded */
        PutUe(sps, 1);                   /* one reference picture */
        PutBits(sps, 0, 1);
        PutUe(sps, 864 / 16 - 1); PutUe(sps, 480 / 16 - 1);
        PutBits(sps, 1, 1);                   /* frames only */
        PutBits(sps, 1, 1);
        PutBits(sps, 1, 1); PutUe(sps, 0); PutUe(sps, (864 - PIC_W) / 2); PutUe(sps, 0); PutUe(sps, 0);   /* shown 854 wide */
        PutBits(sps, 0, 1);
        PutTrailing(sps);
        PutBits(pps, 0x68, 8);
        PutUe(pps, 0); PutUe(pps, 0);
        PutBits(pps, 1, 1);                   /* CABAC */
        PutBits(pps, 0, 1);
        PutUe(pps, 0);
        PutUe(pps, 0); PutUe(pps, 0);
        PutBits(pps, 0, 1); PutBits(pps, 0, 2);
        PutSe(pps, 32 - 26);             /* QP 32 */
        PutSe(pps, 0);
        PutSe(pps, 0);
        PutBits(pps, 1, 1);                   /* the slice header says how the in-loop filter runs */
        PutBits(pps, 1, 1);                   /* constrained intra prediction */
        PutBits(pps, 0, 1);
        PutTrailing(pps);
    }

    /* A unit's bytes with a 3 after two zeros where a start code could be read. */
    static std::vector<uint8_t> Escape(const uint8_t *p, size_t n) {
        std::vector<uint8_t> out; out.reserve(n + n / 2 + 4); int zeros = 0;
        for (size_t i = 0; i < n; i++) {
            if (zeros >= 2 && p[i] <= 3) { out.push_back(3); zeros = 0; }
            out.push_back(p[i]);
            zeros = p[i] ? 0 : zeros + 1;
        }
        return out;
    }

    /* One picture's slice unit (escaped): the header the GamePad's decoder puts in front, then `data`, the slice's
       CABAC data. */
    std::vector<uint8_t> BuildSlice(const uint8_t *data, size_t n, bool idr) const {
        Bits b = {};
        PutBits(&b, idr ? 0x65 : 0x41, 8);
        PutUe(&b, 0);                             /* first macroblock */
        PutUe(&b, idr ? 7 : 5);                   /* I or P, the same for the whole picture */
        PutUe(&b, 0);
        PutBits(&b, frame_num & 15, 4);
        if (idr) PutUe(&b, idr_id & 0xffff);
        else { PutBits(&b, 0, 1); PutBits(&b, 0, 1); }     /* the default single reference, list as it is */
        if (idr) { PutBits(&b, 0, 1); PutBits(&b, 0, 1); } else PutBits(&b, 0, 1);
        if (!idr) PutUe(&b, 0);                   /* CABAC start tables 0 */
        PutSe(&b, 0);                             /* QP 32 */
        PutUe(&b, 0); PutSe(&b, 0); PutSe(&b, 0);   /* in-loop filter on, no offsets */
        while (b.bits) PutBits(&b, 1, 1);              /* fill to a whole byte with ones */
        for (size_t i = 0; i < n; i++) PutByte(&b, data[i]);
        std::vector<uint8_t> out = Escape(b.p, b.n);
        free(b.p);
        return out;
    }

    /* FFmpeg's decoder; its 4:2:0 picture is made BGRA here with the BT.601 video-range matrix (the stream says
       nothing of its colours; BT.601 is what a decoder assumes for standard-definition video). */
    host::FfH264 dec;
    std::vector<uint8_t> paramSets;          /* Annex B, sent before every picture */

    bool SessionOpen(void) {
        if (!paramSets.empty()) return true;
        Bits sps = {}, pps = {};
        BuildParameterSets(&sps, &pps);
        const std::vector<uint8_t> s = Escape(sps.p, sps.n), p = Escape(pps.p, pps.n);
        free(sps.p); free(pps.p);
        host::FfH264::Append(paramSets, s.data(), s.size());
        host::FfH264::Append(paramSets, p.data(), p.size());
        return true;
    }

    static uint8_t Clamp8(int v) { return uint8_t(v < 0 ? 0 : v > 255 ? 255 : v); }

    bool Decode(const uint8_t *data, size_t n, bool idr) {
        if (!SessionOpen()) return false;
        std::vector<uint8_t> stream = paramSets;
        const std::vector<uint8_t> nal = BuildSlice(data, n, idr);
        host::FfH264::Append(stream, nal.data(), nal.size());
        host::FfH264::Frame f;
        if (!dec.Decode(stream.data(), stream.size(), f)) {
            if (trace) fprintf(stderr, "[vdec] FFmpeg's decoder: no picture from a%s picture of %zu bytes\n", idr ? " key" : "", n);
            return false;
        }
        const uint32_t w = f.width < PIC_W ? f.width : PIC_W, h = f.height < PIC_H ? f.height : PIC_H;
        for (uint32_t y = 0; y < h; y++) {
            const uint8_t *yr = f.y + size_t(y) * f.yStride;
            uint8_t *dst = reinterpret_cast<uint8_t *>(&decoded[size_t(y) * PIC_W]);
            for (uint32_t x = 0; x < w; x++) {
                int cb, cr;
                if (f.uv) { const uint8_t *c = f.uv + size_t(y / 2) * f.uvStride + (x & ~1u); cb = c[0]; cr = c[1]; }
                else { cb = f.u[size_t(y / 2) * f.uStride + x / 2]; cr = f.v[size_t(y / 2) * f.vStride + x / 2]; }
                const int c = 298 * (int(yr[x]) - 16), d = cb - 128, e = cr - 128;
                dst[4 * x + 0] = Clamp8((c + 516 * d + 128) >> 8);             /* B */
                dst[4 * x + 1] = Clamp8((c - 100 * d - 208 * e + 128) >> 8);   /* G */
                dst[4 * x + 2] = Clamp8((c + 409 * e + 128) >> 8);             /* R */
                dst[4 * x + 3] = 255;
            }
        }
        have_decoded = true;
        return true;
    }
    void SessionClose(void) { dec.Reset(); paramSets.clear(); }

    /* ------------------------------------------------------------ the registers */
    void UpdateInterrupt(void) {
        if (events & ~(vr[0x30 / 4] >> 16) & 0xff) soc.Raise(VDEC_IRQ);
    }

    void Stop(void) { running = false; qn = 0; busy = 0; }

    uint32_t Read(uint32_t off, int size) {
        switch (off & ~3u) {
        case 0x2c: return rp;
        case 0x30: return (vr[0x30 / 4] & 0x00ff0000) | events;
        case 0x34: return (vr[0x34 / 4] & ~7u) | (uint32_t)(qn > 7 ? 7 : qn);
        }
        return vr[off / 4];
    }
    void Write(uint32_t off, uint32_t val, int size) {
        if (trace > 1 && (off & ~3u) != 0x30) fprintf(stderr, "[vdec] w +%02x <- %08x (rp %06x, %d waiting)\n", off, val, rp, qn);
        switch (off & ~3u) {
        case 0x00:
            if ((val & (1u << 24)) && qn < 8) queue[qn++] = val & 0x00ffffff;
            return;
        case 0x24:
            if (!val) rp_arm = true;
            else if (rp_arm) { rp = val & 0x00ffffff; rp_arm = false; }
            break;
        case 0x30:
            events &= ~((val >> 8) & 0xff);
            vr[0x30 / 4] = val & 0x00ff0000;
            UpdateInterrupt();
            return;
        }
        vr[off / 4] = val;
    }
    std::function<void(uint32_t, uint32_t)> engineSeen;
    // (bit 0 of the control, the encoder's start, reads back 0: console/drh/video.h)
    uint32_t EngineRead(uint32_t off, int size) { return off < 4 ? er[0] & ~1u : er[off / 4]; }
    void EngineWrite(uint32_t off, uint32_t val, int size) {
        if (trace > 1) fprintf(stderr, "[vdec] eng w +%02x <- %08x\n", off, val);
        if ((off & ~3u) == 0x00) {
            if (val & (1u << 17)) Stop();
            if (val & (1u << 16)) {
                running = true; first_pic = true; busy = 0;
                if (trace) fprintf(stderr, "[vdec] started, reading from %06x, %d waiting\n", rp, qn);
            }
            val &= ~(3u << 16);
        }
        if ((off & ~3u) == 0x74 && (val & 0x200)) Stop();
        er[off / 4] = val;
        if (engineSeen) engineSeen(off & ~3u, val);
    }

    void Picture(void) {
        uint32_t end = queue[0], lo = vr[0x24 / 4] & 0x00ffffff, hi = vr[0x28 / 4] & 0x00ffffff;
        memmove(queue, queue + 1, sizeof queue - sizeof queue[0]); qn--;
        static uint8_t buf[0x40000]; size_t n = 0;           /* (scratch) */
        if (hi > lo && rp < lo && rp + (hi - lo) >= lo && rp + (hi - lo) < hi) rp += hi - lo;   /* a start given below the ring: see above */
        uint32_t a = rp;
        if (hi > lo && a >= lo && a < hi && end >= lo && end <= hi) {
            while (a != end && n < sizeof buf) {
                uint8_t *p = soc.Memory(a);
                buf[n++] = p ? *p : 0;
                if (++a >= hi && a != end) a = lo;
            }
        }
        rp = end;
        bool idr = first_pic, ok = n > 0;
        if (ok) {
            if (idr) { frame_num = 0; idr_id++; } else frame_num++;
            ok = Decode(buf, n, idr);
        }
        if (ok) { first_pic = false; n_pictures++; events |= 1; }
        else { n_errors++; events |= 2; }
        if (trace && (idr || !ok || n_pictures % 600 == 0)) fprintf(stderr, "[vdec] picture %lu%s, %zu bytes%s\n", n_pictures, idr ? " (key)" : "", n, ok ? "" : ": not decoded");
        UpdateInterrupt();
    }

    void Tick(int cycles) {
        if (!running || !qn) return;
        if (busy <= 0) { busy = DECODE_CYCLES; return; }
        busy -= cycles;
        if (busy <= 0) Picture();
    }

    /* the display takes the newest decoded picture */
    void Flip(void) {
        if (!have_decoded) return;
        shown = decoded; have_shown = true;
    }
    const uint32_t *Shown(void) const { return have_shown ? shown.data() : NULL; }

    explicit Impl(Services& soc) : soc(soc) {
        trace = debug::Value("pad.vdec") ? atoi(debug::Value("pad.vdec")) > 1 ? 2 : 1 : 0;
        soc.Map(0xf0008480, 0x40, "vdec", [this](uint32_t off, int size) { return Read(off, size); }, [this](uint32_t off, uint32_t val, int size) { Write(off, val, size); });
        soc.Map(0xf0008c00, 0x100, "veng", [this](uint32_t off, int size) { return EngineRead(off, size); }, [this](uint32_t off, uint32_t val, int size) { EngineWrite(off, val, size); });
    }

    /* the system chip loses power: the host's decoder is given back */
    ~Impl() {
        SessionClose();
    }
};

VideoDecoder::VideoDecoder(Services& soc) : impl_(new Impl(soc)) {}
VideoDecoder::~VideoDecoder() = default;
void VideoDecoder::Tick(int cycles) { impl_->Tick(cycles); }
void VideoDecoder::OnEngineWrite(std::function<void(uint32_t, uint32_t)> seen) { impl_->engineSeen = std::move(seen); }
void VideoDecoder::Flip() { impl_->Flip(); }
const uint32_t* VideoDecoder::Shown() const { return impl_->Shown(); }

} // namespace gamepad
