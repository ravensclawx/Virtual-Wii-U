#include "debug/switches.h"
#include "console/latte/gpu/uvd.h"
#include "console/memory.h"
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <vector>

namespace console {

namespace {
// Register numbers (offsets into the GPU aperture), as in AMD's own headers for this family.
enum : uint32_t {
    SEMA_ADDR_LOW = 0xEF00, SEMA_ADDR_HIGH = 0xEF04, SEMA_CMD = 0xEF08,
    GPCOM_VCPU_CMD = 0xEF0C, GPCOM_VCPU_DATA0 = 0xEF10, GPCOM_VCPU_DATA1 = 0xEF14,
    ENGINE_CNTL = 0xEF18, NO_OP = 0xEFFC,
    VCPU_CNTL = 0xF660, SOFT_RESET = 0xF680, RBC_IB_BASE = 0xF684, RBC_IB_SIZE = 0xF688,
    RBC_RB_BASE = 0xF68C, RBC_RB_RPTR = 0xF690, RBC_RB_WPTR = 0xF694, RBC_RB_CNTL = 0xF6A4,
    STATUS = 0xF6BC, CONTEXT_ID = 0xF6F4,
};
}

Uvd::Uvd(Bus& bus) : bus_(bus) { trace_ = debug::Value("uvd.trace") != nullptr; }

void Uvd::HexDump(const char* what, uint32_t addr, uint32_t n) {
    std::printf("[UVD] %s @%08x:", what, addr);
    for (uint32_t i = 0; i < n; i += 4) { if (i && !(i & 31)) std::printf("\n[UVD]   +%03x:", i); std::printf(" %08x", bus_.Read32(addr + i)); }
    std::printf("\n");
}

uint32_t Uvd::Read(uint32_t offset) {
    uint32_t v = regs_.count(offset) ? regs_[offset] : 0u;
    switch (offset) {
    case STATUS: v = running_ ? 2u : 0u; break;   // bit 1: firmware is up
    case RBC_RB_RPTR: v = rptr_; break;
    }
    if (trace_) std::printf("[UVD] rd +%04x -> %08x\n", offset, v);
    return v;
}

void Uvd::Write(uint32_t offset, uint32_t val) {
    if (trace_) std::printf("[UVD] wr +%04x <- %08x\n", offset, val);
    regs_[offset] = val;
    switch (offset) {
    case SOFT_RESET:
    case VCPU_CNTL: {
        // The decoder processor runs once its clock is on (VCPU_CNTL bit 9) and its reset (bit 3) is released.
        const bool run = (regs_[VCPU_CNTL] & 0x200u) && !(regs_[SOFT_RESET] & 0x8u);
        if (run && !running_ && trace_) std::printf("[UVD] decoder processor started; firmware image at cache offset %08x\n", regs_[0xF608]);
        running_ = run;
        break;
    }
    case RBC_RB_RPTR: rptr_ = val; break;
    case RBC_RB_WPTR: RunRing(); break;
    }
}

// The ring holds register writes: a header (register number / 4, count - 1 in bits 16..29) and data words.
void Uvd::RunRing() {
    if (!running_) return;
    const uint32_t base = regs_[RBC_RB_BASE];
    const uint32_t sizeLog2 = regs_[RBC_RB_CNTL] & 0x1Fu;   // ring size in words, log2
    const uint32_t mask = (1u << sizeLog2) - 1u;
    const uint32_t wptr = regs_[RBC_RB_WPTR] & mask;
    uint32_t guard = 0;
    while ((rptr_ & mask) != wptr && guard++ < 0x100000u) {
        const uint32_t hdr = bus_.Read32(base + (rptr_ & mask) * 4u);
        rptr_ = (rptr_ + 1u) & mask;
        if ((hdr >> 30) != 0u) { if (trace_) std::printf("[UVD] ring: word %08x skipped\n", hdr); continue; }
        const uint32_t reg = (hdr & 0xFFFFu) << 2, count = ((hdr >> 16) & 0x3FFFu) + 1u;
        for (uint32_t i = 0; i < count && (rptr_ & mask) != wptr; i++) {
            const uint32_t v = bus_.Read32(base + (rptr_ & mask) * 4u);
            rptr_ = (rptr_ + 1u) & mask;
            RingWrite(reg, v, false);
        }
    }
}

void Uvd::RingWrite(uint32_t reg, uint32_t val, bool fromIb) {
    if (trace_) std::printf("[UVD] %s: +%04x <- %08x\n", fromIb ? "  ib" : "ring", reg, val);
    regs_[reg] = val;
    switch (reg) {
    case GPCOM_VCPU_CMD: Command(val >> 1, (uint64_t(regs_[GPCOM_VCPU_DATA1]) << 32) | regs_[GPCOM_VCPU_DATA0]); break;
    case ENGINE_CNTL:
        if (trace_) std::printf("[UVD] engine control %x: msg %08x dpb %08x target %08x feedback %08x bitstream %08x\n", val, msgAddr_, dpbAddr_, targetAddr_, feedbackAddr_, bitstreamAddr_);
        if (val & 1u) Execute();
        break;
    case RBC_IB_SIZE: {
        const uint32_t base = regs_[RBC_IB_BASE];
        for (uint32_t i = 0; i < val; ) {
            const uint32_t hdr = bus_.Read32(base + i * 4u); i++;
            if ((hdr >> 30) != 0u) continue;
            const uint32_t r = (hdr & 0xFFFFu) << 2, count = ((hdr >> 16) & 0x3FFFu) + 1u;
            inIb_ = true;
            for (uint32_t k = 0; k < count && i < val; k++, i++) RingWrite(r, bus_.Read32(base + i * 4u), true);
            inIb_ = false;
        }
        break;
    }
    }
}

void Uvd::Command(uint32_t cmd, uint64_t addr) {
    const uint32_t a = uint32_t(addr);
    if (trace_) std::printf("[UVD] command %x, address %llx%s\n", cmd, (unsigned long long)addr, inIb_ ? "" : " (ring)");
    switch (cmd) {
    case 0:
        if (!inIb_) {
            // Fence: outside a command buffer, command 0 stores the context number at the address.
            bus_.Write32(a, regs_[CONTEXT_ID]);
            break;
        }
        msgAddr_ = a;
        if (trace_) HexDump("message", a, 0x2D0);
        // Create and destroy carry no other buffers and no engine start: they take effect here.
        if (bus_.Read32(a + 4) != 1u) Execute();
        break;
    case 1:
        if (!inIb_) {
            // Trap: outside a command buffer, command 1 raises the block's interrupt. The two data
            // registers stay readable for the handler.
            if (raiseIrq) raiseIrq();
            break;
        }
        dpbAddr_ = a; break;
    case 2: targetAddr_ = a; break;
    case 3: feedbackAddr_ = a; break;
    case 0x100: bitstreamAddr_ = a; break;
    default:
        std::printf("[UVD] unknown command %x (address %llx)\n", cmd, (unsigned long long)addr);
        break;
    }
}

uint8_t Uvd::MsgByte(uint32_t msg, uint32_t off) { return bus_.Read8(msg + (off & ~3u) + 3u - (off & 3u)); }

namespace {
// Writes a parameter set: bits, Exp-Golomb codes, and the escape bytes of the unit syntax.
struct BitWriter {
    std::vector<uint8_t> bytes;
    uint32_t cur = 0, n = 0;
    void Bits(uint32_t v, uint32_t count) { for (uint32_t i = count; i-- > 0; ) { cur = (cur << 1) | ((v >> i) & 1u); if (++n == 8) { bytes.push_back(uint8_t(cur)); cur = 0; n = 0; } } }
    void Ue(uint32_t v) { v++; uint32_t len = 0; for (uint32_t t = v; t > 1; t >>= 1) len++; Bits(0, len); Bits(v, len + 1); }
    void Se(int32_t v) { Ue(v > 0 ? uint32_t(2 * v - 1) : uint32_t(-2 * v)); }
    std::vector<uint8_t> Unit(uint8_t header) {
        Bits(1, 1); while (n) Bits(0, 1);   // trailing bits
        std::vector<uint8_t> out{ header };
        uint32_t zeros = 0;
        for (uint8_t b : bytes) {
            if (zeros >= 2 && b <= 3) { out.push_back(3); zeros = 0; }
            out.push_back(b);
            zeros = b ? 0 : zeros + 1;
        }
        return out;
    }
};
// Reads the first Exp-Golomb codes of a slice header.
struct BitReader {
    std::vector<uint8_t> d; uint32_t pos = 0;
    BitReader(const uint8_t* p, size_t len) {
        uint32_t zeros = 0;
        for (size_t i = 0; i < len && d.size() < 32; i++) {
            if (zeros >= 2 && p[i] == 3) { zeros = 0; continue; }
            d.push_back(p[i]); zeros = p[i] ? 0 : zeros + 1;
        }
    }
    uint32_t Bit() { const uint32_t b = pos / 8 < d.size() ? (d[pos / 8] >> (7 - (pos & 7))) & 1u : 0u; pos++; return b; }
    uint32_t Ue() { uint32_t z = 0; while (!Bit() && z < 32) z++; uint32_t v = 1; for (uint32_t i = 0; i < z; i++) v = (v << 1) | Bit(); return v - 1; }
};
}

void Uvd::Execute() {
    const uint32_t msg = msgAddr_;
    if (!msg) return;
    const uint32_t type = bus_.Read32(msg + 4), handle = bus_.Read32(msg + 8);
    switch (type) {
    case 0:   // create
        if (trace_) std::printf("[UVD] create: stream %08x, type %u, %ux%u\n", handle, bus_.Read32(msg + 0x10), bus_.Read32(msg + 0x1C), bus_.Read32(msg + 0x20));
        h264_.reset(); sps_.clear(); pps_.clear();
        sessionFlags_ = bus_.Read32(msg + 0x14);
        break;
    case 1:   // decode
        if (bus_.Read32(msg + 0x10) == 0u) DecodeH264(msg);
        else std::printf("[UVD] decode request for stream type %u: not modelled\n", bus_.Read32(msg + 0x10));
        break;
    case 2:   // destroy
        if (trace_) std::printf("[UVD] destroy: stream %08x\n", handle);
        h264_.reset(); sps_.clear(); pps_.clear();
        break;
    default:
        std::printf("[UVD] message type %u: not modelled\n", type);
        break;
    }
    msgAddr_ = 0;
}

void Uvd::DecodeH264(uint32_t msg) {
    auto w = [&](uint32_t off) { return bus_.Read32(msg + off); };
    auto b = [&](uint32_t off) { return MsgByte(msg, off); };
    const uint32_t width = w(0x18), height = w(0x1C), bsdSize = w(0x58);
    const uint32_t pitch = w(0x70), lumaTop = w(0x80), chromaTop = w(0x88);
    const uint32_t spsFlags = w(0xE8), ppsFlags = w(0xEC);
    if (trace_) {
        std::printf("[UVD] decode: %ux%u, %u stream bytes, target pitch %u tiling %u/%u field %u, luma +%x chroma +%x, frame_num %u, picture slot %u, flags %x %x\n",
                    width, height, bsdSize, pitch, w(0x74), w(0x78), w(0x7C), lumaTop, chromaTop, w(0x1E4), w(0x2B0), spsFlags, ppsFlags);
        HexDump("stream", bitstreamAddr_, bsdSize < 0x60 ? bsdSize : 0x60);
        if (feedbackAddr_) HexDump("feedback before", feedbackAddr_, 0x40);
    }
    const uint8_t* bs = bus_.GetPhysPtr(bitstreamAddr_, bsdSize);
    if (!bs || !width || !height) { std::printf("[UVD] decode request without usable stream data\n"); return; }

    // The picture's units: split at the start codes.
    std::vector<std::vector<uint8_t>> nals;
    // ASSUMPTION: in a session made with flag bit 1 (the camera library's: one picture in, one out) the data
    // after the first start code is one slice as the GamePad's encoder made it, without the escape bytes of an
    // ordinary stream, so 00 00 0x in it is data. Nothing on the PowerPC side says so (the driver passes the
    // GamePad's bytes on untouched and they do hold such runs); that the firmware goes by this flag is a guess.
    // The host's decoder wants the escapes, so they are put in here.
    if ((sessionFlags_ & 2u) && bsdSize > 5 && bs[0] == 0 && bs[1] == 0 && bs[2] == 0 && bs[3] == 1) {
        uint32_t end = bsdSize;
        while (end > 5 && bs[end - 1] == 0) end--;          // (the driver pads the size to 256 with zeros)
        std::vector<uint8_t> unit; unit.reserve(end);
        unit.push_back(bs[4]);
        uint32_t zeros = 0;
        for (uint32_t i = 5; i < end; i++) {
            if (zeros >= 2 && bs[i] <= 3) { unit.push_back(3); zeros = 0; }
            unit.push_back(bs[i]);
            zeros = bs[i] ? 0 : zeros + 1;
        }
        const uint32_t t = unit[0] & 0x1Fu;
        if (t == 1 || t == 5) nals.push_back(std::move(unit));
    } else {
        std::vector<uint32_t> starts;
        for (uint32_t i = 0; i + 3 <= bsdSize; i++) if (bs[i] == 0 && bs[i + 1] == 0 && bs[i + 2] == 1) { starts.push_back(i + 3); i += 2; }
        if (starts.empty()) nals.emplace_back(bs, bs + bsdSize);
        for (size_t k = 0; k < starts.size(); k++) {
            uint32_t end = k + 1 < starts.size() ? starts[k + 1] - 3 : bsdSize;
            while (end > starts[k] && bs[end - 1] == 0) end--;
            const uint32_t t = bs[starts[k]] & 0x1Fu;
            if (end > starts[k] && (t == 1 || t == 5)) nals.emplace_back(bs + starts[k], bs + end);
        }
    }
    if (nals.empty()) { std::printf("[UVD] decode request with no slice in its stream data\n"); return; }
    uint32_t ppsId = 0;
    { BitReader r(nals[0].data() + 1, nals[0].size() - 1); r.Ue(); r.Ue(); ppsId = r.Ue(); }

    // The sequence and picture parameter sets, rebuilt from the fields the driver passes.
    const bool frameMbsOnly = spsFlags & 4u, transform8x8 = ppsFlags & 1u;
    BitWriter s;
    s.Bits(100, 8); s.Bits(0, 8); s.Bits(42, 8);           // High profile syntax, level 4.2
    s.Ue(0);                                               // sequence parameter set 0
    s.Ue(b(0xF0) ? b(0xF0) : 1); s.Ue(b(0xF1)); s.Ue(b(0xF2)); s.Bits(0, 1); s.Bits(0, 1);
    s.Ue(b(0xF3));                                         // log2_max_frame_num_minus4
    s.Ue(b(0xF4));                                         // pic_order_cnt_type
    if (b(0xF4) == 0) s.Ue(b(0xF5));
    else if (b(0xF4) == 1) { s.Bits((spsFlags >> 3) & 1u, 1); s.Se(0); s.Se(0); s.Ue(0); }
    s.Ue(b(0xF6));                                         // reference frames
    s.Bits(0, 1);
    s.Ue((width + 15) / 16 - 1);
    s.Ue((height + 15) / 16 / (frameMbsOnly ? 1 : 2) - 1);
    s.Bits(frameMbsOnly, 1);
    if (!frameMbsOnly) s.Bits((spsFlags >> 1) & 1u, 1);
    s.Bits(spsFlags & 1u, 1);                              // direct_8x8_inference
    s.Bits(0, 1);                                          // no cropping
    // Usability information with only the bitstream restriction: no picture is held back for reordering. The chip
    // writes every picture to its target as it is decoded and the driver library puts them in display order;
    // without this FFmpeg would hand them back late, in display order (host side only: the guest sees no SPS).
    s.Bits(1, 1);                                          // vui_parameters_present_flag
    s.Bits(0, 1); s.Bits(0, 1); s.Bits(0, 1); s.Bits(0, 1); // aspect ratio, overscan, video signal, chroma location
    s.Bits(0, 1); s.Bits(0, 1); s.Bits(0, 1); s.Bits(0, 1); // timing, NAL HRD, VCL HRD, pic_struct
    s.Bits(1, 1);                                          // bitstream_restriction_flag
    s.Bits(1, 1); s.Ue(0); s.Ue(0); s.Ue(16); s.Ue(16);    // motion vectors over boundaries, no size limits, mv lengths
    s.Ue(0);                                               // max_num_reorder_frames
    s.Ue(b(0xF6) ? b(0xF6) : 1);                           // max_dec_frame_buffering
    std::vector<uint8_t> sps = s.Unit(0x67);

    bool flat = true;
    for (uint32_t i = 0; i < 96 + (transform8x8 ? 128u : 0u); i++) if (b(0x104 + i) != 16) flat = false;
    if (!flat) { static bool said = false; if (!said) { said = true; std::printf("[UVD] stream uses its own scaling lists: not passed to the decoder yet (picture will be wrong)\n"); } }
    BitWriter p;
    p.Ue(ppsId); p.Ue(0);
    p.Bits((ppsFlags >> 8) & 1u, 1);                       // entropy coding mode
    p.Bits((ppsFlags >> 7) & 1u, 1);                       // picture order present
    p.Ue(0);                                               // one slice group
    p.Ue(b(0xFE)); p.Ue(b(0xFF));
    p.Bits((ppsFlags >> 6) & 1u, 1); p.Bits((ppsFlags >> 4) & 3u, 2);
    p.Se(int8_t(b(0xF8))); p.Se(int8_t(b(0xF9))); p.Se(int8_t(b(0xFA)));
    p.Bits((ppsFlags >> 3) & 1u, 1); p.Bits((ppsFlags >> 2) & 1u, 1); p.Bits((ppsFlags >> 1) & 1u, 1);
    p.Bits(transform8x8, 1); p.Bits(0, 1); p.Se(int8_t(b(0xFB)));
    std::vector<uint8_t> pps = p.Unit(0x68);

    if (sps != sps_) { sps_ = sps; pps_.clear(); }
    pps_[ppsId] = pps;
    std::vector<std::vector<uint8_t>> ppsList;
    for (auto& kv : pps_) ppsList.push_back(kv.second);

    if (!h264_) h264_ = std::make_unique<host::H264Decoder>();
    host::H264Decoder::Picture pic;
    const bool ok = h264_->Decode(sps_, ppsList, nals, pic);
    if (trace_ || !ok) std::printf("[UVD] picture %llu: %s (%ux%u from the decoder, %zu slice units, parameter set %u)\n",
                                   (unsigned long long)pictures_, ok ? "decoded" : "NOT decoded", pic.width, pic.height, nals.size(), ppsId);
    pictures_++;
    // The firmware's report, in the feedback buffer: the word at +8 is the result the driver library reads after
    // the interrupt (uvd.rpl 0x0e361c7c; its own names: 2 "SOP (Decode OK)", 6 "SH_ERR"). ASSUMPTION: which code
    // the firmware gives a picture it cannot decode; a slice error is taken. The word at +0xC is left alone.
    if (feedbackAddr_) bus_.Write32(feedbackAddr_ + 8u, ok ? 2u : 6u);
    if (!ok || !targetAddr_) return;                       // (no target: the driver had no surface to give)
    if (w(0x74) != 0 || w(0x78) > 1) { static bool said = false; if (!said) { said = true; std::printf("[UVD] tiled decode target (mode %u/%u): not modelled, written as linear\n", w(0x74), w(0x78)); } }
    // Into the decode target: luma rows, then interleaved chroma rows, at the pitch the driver gave.
    const uint32_t cw = pic.width < pitch ? pic.width : pitch;
    const uint32_t rows = pic.height < height ? pic.height : height;
    if (uint8_t* dst = bus_.GetPhysPtr(targetAddr_ + lumaTop, pitch * rows))
        for (uint32_t y = 0; y < rows; y++) std::memcpy(dst + y * pitch, &pic.luma[size_t(y) * pic.width], cw);
    if (uint8_t* dst = bus_.GetPhysPtr(targetAddr_ + chromaTop, pitch * (rows / 2)))
        for (uint32_t y = 0; y < rows / 2; y++) std::memcpy(dst + y * pitch, &pic.chroma[size_t(y) * pic.width], cw);
}

} // namespace console
