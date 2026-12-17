// The GamePad host chip's video input and encoder. See video.h for what is known and from where.
#include "debug/debug.h"
#include "console/drh/video.h"
#include "host/radio/usb_air_bridge.h"
#include "host/video/h264_encoder.h"
#include <algorithm>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <pthread.h>
#include <thread>

namespace console {

namespace {
constexpr uint32_t kVin = 0xF0009000u, kVenc = 0xF0008440u, kEng = 0xF0008C00u;
constexpr uint32_t kUnit = 0x69Eu, kGap = 16u;
}

namespace {
// drh.video.dump=<file>: what the encoder puts out, written as an ordinary H.264 stream for looking at it
// with a standard player: parameter sets and a slice header in front of each frame, escapes put back (the
// conversion cemu-gamepad's wupstream_camera does for the same block in the GamePad). A debugging aid only.
struct Dump {
    FILE* f = nullptr; unsigned frameNum = 0, idr = 0;
    std::vector<uint8_t> b; int n = 0;
    void Put(int count, unsigned v) { for (int i = count - 1; i >= 0; i--, n++) { if (n % 8 == 0) b.push_back(0); if (v >> i & 1u) b.back() |= uint8_t(0x80 >> n % 8); } }
    void Ue(unsigned v) { int len = 0; for (unsigned t = v + 1; t > 1; t >>= 1) len++; Put(len, 0); Put(len + 1, v + 1); }
    void Out(const std::vector<uint8_t>& head, const std::vector<uint8_t>* data) {
        static const uint8_t sc[] = { 0, 0, 0, 1 };
        std::fwrite(sc, 1, 4, f);
        std::fputc(head[0], f);
        int z = 0;
        auto put = [&](uint8_t c) { if (z >= 2 && c <= 3) { std::fputc(3, f); z = 0; } std::fputc(c, f); z = c ? 0 : z + 1; };
        for (size_t i = 1; i < head.size(); i++) put(head[i]);
        if (data) for (uint8_t c : *data) put(c);
    }
    void Frame(const std::vector<uint8_t>& slice, bool key) {
        if (key) {
            frameNum = 0; idr++;
            b.clear(); n = 0;
            Put(8, 0x67); Put(8, 77); Put(8, 0); Put(8, 31); Ue(0); Ue(0); Ue(2); Ue(1); Put(1, 0); Ue(53); Ue(29); Put(1, 1); Put(1, 1);
            Put(1, 1); Ue(0); Ue(5); Ue(0); Ue(0); Put(1, 0); Put(1, 1); while (n % 8) Put(1, 0);
            Out(b, nullptr);
            Out({ 0x68, 0xEE, 0x06, 0x7A }, nullptr);
        }
        b.clear(); n = 0;
        Put(8, key ? 0x65 : 0x61); Ue(0); Ue(key ? 7 : 5); Ue(0); Put(4, frameNum & 15u);
        if (key) { Ue(idr & 1u); Put(2, 0); } else { Put(3, 0); Ue(0); }
        Ue(0); Ue(0); Ue(0); Ue(0);
        while (n % 8) Put(1, 1);
        Out(b, &slice);
        frameNum++;
        std::fflush(f);
    }
};
Dump* g_dump = nullptr;
}

struct DrhVideo::AsyncEncoder {
    DrhVideo& owner;
    std::mutex mu;
    std::condition_variable cv;
    std::thread th;
    bool stop = false, busy = false, hasResult = false, ok = false, key = false, blank = false;
    int kbps = 16000;
    std::vector<uint8_t> pic, slice;

    explicit AsyncEncoder(DrhVideo& o) : owner(o) {
        th = std::thread([this] {
            pthread_setname_np(owner.w == kW ? "DRH-Enc" : "Cam-Enc");
            pthread_set_qos_class_self_np(QOS_CLASS_USER_INTERACTIVE, 0);
            std::unique_lock<std::mutex> lk(mu);
            for (;;) {
                cv.wait(lk, [&] { return stop || busy; });
                if (stop) break;
                const bool k = key, b = blank;
                const int br = kbps;
                lk.unlock();
                bool r = false;
                if (host::H264Encoder::Available()) {
                    if (!owner.enc) owner.enc = new host::H264Encoder(owner.w, owner.h);
                    static const bool paceLog = debug::Value("pad.pace") != nullptr;
                    const auto t0 = paceLog ? std::chrono::steady_clock::now() : std::chrono::steady_clock::time_point();
                    r = owner.enc->Encode(b ? nullptr : pic.data(), owner.w * 4, br, k, slice);
                    if (paceLog) {
                        const double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
                        owner.encProfMs += ms; owner.encProfCount++; owner.encProfBytes += slice.size();
                        const double nowSec = std::chrono::duration<double>(std::chrono::steady_clock::now().time_since_epoch()).count();
                        if (nowSec >= owner.encProfNext) {
                            std::fprintf(stderr, "[%s-enc] %u frames/s, enc=%.1f ms/s (avg %.2f ms/f), avg=%.0f B/f, dropped=%llu\n",
                                         owner.tag, owner.encProfCount, owner.encProfMs,
                                         owner.encProfCount ? owner.encProfMs / owner.encProfCount : 0.0,
                                         owner.encProfCount ? double(owner.encProfBytes) / owner.encProfCount : 0.0,
                                         (unsigned long long)owner.dropped);
                            owner.encProfMs = 0; owner.encProfCount = 0; owner.encProfBytes = 0; owner.encProfNext = nowSec + 1.0;
                        }
                    }
                }
                lk.lock();
                ok = r; busy = false; hasResult = true;
                cv.notify_all();
            }
        });
    }
    ~AsyncEncoder() {
        { std::lock_guard<std::mutex> lk(mu); stop = true; }
        cv.notify_all();
        if (th.joinable()) th.join();
    }
};

DrhVideo::DrhVideo(int width, int height, const char* name) : w(width), h(height), tag(name) {
    const bool drh = width == kW;
    trace = debug::Value(drh ? "drh.video" : "pad.camera") != nullptr;
    if (const char* path = drh ? debug::Value("drh.video.dump") : nullptr) if (!g_dump) { if (FILE* f = std::fopen(path, "wb")) { g_dump = new Dump; g_dump->f = f; } }
}
DrhVideo::~DrhVideo() { delete async; delete enc; }

void DrhVideo::WaitAsync() {
    if (!async) return;
    std::unique_lock<std::mutex> lk(async->mu);
    async->cv.wait(lk, [&] { return !async->busy; });
}

void DrhVideo::Reset() {
    WaitAsync();
    if (async) { std::lock_guard<std::mutex> lk(async->mu); async->hasResult = false; }
    std::memset(regs, 0, sizeof regs);
    vinStatus = encStatus = engStatus = 0;
    vinMask = encMask = engMask = 0xFF;
    report = pendingReport = wp = 0; reportQueue.clear(); due = publishAt = ~0ull; have = false; asyncKicked = false; encOn = false; first = true; inFlight = false;
    delete enc; enc = nullptr;
}

void DrhVideo::KickAsync(bool key) {
    if (!clock || !host::H264Encoder::Available()) return;
    if (!async) async = new AsyncEncoder(*this);
    WaitAsync();
    {
        std::lock_guard<std::mutex> lk(async->mu);
        async->blank = blank;
        if (!blank) async->pic.swap(picture);
        async->key = key;
        async->kbps = BitrateKbps();
        async->hasResult = false;
        async->busy = true;
    }
    asyncKicked = true;
    async->cv.notify_one();
}

uint32_t DrhVideo::Read(uint32_t a) {
    switch (a) {
    case kVin + 0x00: return (R(a) & ~2u) | (inFlight ? 2u : 0u);
    case kVin + 0x28: return (R(a) & 0xFF000000u) | (vinMask << 8) | vinStatus;
    case kVin + 0x18: return frameTime;
    case kVenc + 0x28: return (R(a) & 0xFF000000u) | (encMask << 16) | encStatus;
    case kVenc + 0x3C: { const uint32_t v = report; report &= 0x00FFFFFFu; return v; }   // the report is read once
    case kEng + 0x00: return R(a) & ~1u;                                                 // the enable reads back 0
    case kEng + 0x70: return (R(a) & 0xFF000000u) | (engMask << 8) | engStatus;
    default: return R(a);
    }
}

void DrhVideo::Write(uint32_t a, uint32_t v) {
    switch (a) {
    case kVin + 0x28: vinStatus &= ~((v >> 16) & 0xFFu); vinMask = (v >> 8) & 0xFFu; edge = true; break;
    case kVenc + 0x28:
        encStatus &= ~((v >> 8) & 0xFFu);
        encMask = (v >> 16) & 0xFFu;
        if (((v >> 8) & 2u) && !reportQueue.empty()) {
            report = reportQueue.front();
            reportQueue.pop_front();
            encStatus |= 2u;
        }
        edge = true;
        break;
    case kEng + 0x70: engStatus &= ~((v >> 16) & 0xFFu); engMask = (v >> 8) & 0xFFu; edge = true; break;
    case kEng + 0x00:
        // Bit 0 starts the encoder and reads back 0. Writing it as 0 does not stop it: the firmware does so at
        // every frame while it encodes (0x9914, 0x81dc).
        if ((v & 1u) && !encOn) {
            encOn = true; first = true;
            wp = (R(kVenc + 0x2C) & 0x00FFFFFFu) - kGap;   // writing begins at the write start, its 16 unwritten bytes before it
            if (trace) std::printf("[%s] video: the encoder is started, writing from %06x\n", tag, wp + kGap);
        }
        break;
    case kEng + 0x74:
        // Bit 2 flushes the encoder's unit (the firmware's reset, 0x71a2; camera.c's vin_reset): it stops.
        if ((v & 4u) && encOn) {
            WaitAsync();
            if (async) { std::lock_guard<std::mutex> lk(async->mu); async->hasResult = false; }
            encOn = false; pendingReport = 0; reportQueue.clear(); due = publishAt = ~0ull; have = false; asyncKicked = false; inFlight = false;
            if (trace) std::printf("[%s] video: the encoder is flushed and stops\n", tag);
        }
        break;
    // The ring's write start. The encoder begins at the value held when it is started; after that the register
    // is where writing goes on from the ring's end. Seen from the firmware: at a first start it writes the
    // ring's start before and after; at a restart it writes where its ring had got to, starts, and at the
    // start event writes the ring's start (and reads the picture from where its ring had got to).
    // ASSUMPTION: a write while the encoder runs does not move the place it is writing at.
    case kVenc + 0x2C: if (!encOn) wp = v & 0x00FFFFFFu; break;
    case kVin + 0x00:
        if (trace && ((v ^ R(a)) & 1u)) std::printf("[%s] video: the capture is switched %s\n", tag, (v & 1u) ? "on" : "off");
        break;
    default: break;
    }
    R(a) = v;
}

// The encoder's output: every chunk starts with 16 bytes left unwritten, then up to 0x69E bytes, and so on.
// DRH programs the slice height in macroblock rows in kVenc + 0x38 bits [14:8] (0xF0008478, typically 6 -> 5
// chunks for 30 MB rows) and tags every packet with extheader 0x85 <rows>. The real GamePad's VDEC firmware
// (drc_lvc 0x18110) accumulates that 0x85 row count per chunkEnd into VDEC+0x38 while the camera shares the
// codec engine, so reporting all expected chunks per frame ensures all 30 MB rows are decoded.
bool DrhVideo::PutChunks(const std::vector<uint8_t>& data, uint32_t numChunks, std::vector<uint32_t>& outReports) {
    outReports.clear();
    const uint32_t wrap = R(kVenc + 0x2C) & 0x00FFFFFFu, end = R(kVenc + 0x30) & 0x00FFFFFFu;
    if (!mem || end <= wrap || wp >= end || wp + kGap < wrap || data.empty()) return false;
    if (numChunks == 0) numChunks = 1;
    if (numChunks > 1 && data.size() < size_t(numChunks) * 4u) {
        numChunks = std::max<uint32_t>(1u, uint32_t(data.size() / 4u));
    }
    const uint32_t size = end - wrap;
    uint32_t total = 0;
    for (uint32_t c = 0; c < numChunks; c++) {
        const size_t start = (size_t(c) * data.size()) / numChunks;
        const size_t stop = (size_t(c + 1) * data.size()) / numChunks;
        const size_t len = stop - start;
        const uint32_t units = uint32_t((len + kUnit - 1) / kUnit);
        total += uint32_t(len) + units * kGap;
    }
    const uint32_t rp = R(kVenc + 0x20) & 0x00FFFFFFu;
    uint32_t used = 0;
    // (0: the firmware has not set it yet. At a frame's start it stands past the 16 unwritten bytes, 0x8980.)
    if (rp && rp < end && rp >= wrap) used = (wp + kGap + size - rp) % size;
    if (used + total + kGap >= size) return false;
    auto step = [&](uint32_t n) { wp += n; if (wp >= end) wp = wrap + (wp - end); };
    for (uint32_t c = 0; c < numChunks; c++) {
        const size_t start = (size_t(c) * data.size()) / numChunks;
        const size_t stop = (size_t(c + 1) * data.size()) / numChunks;
        size_t done = start;
        while (done < stop) {
            step(kGap);
            uint32_t n = uint32_t(std::min<size_t>(kUnit, stop - done));
            while (n) {
                const uint32_t part = std::min(n, end - wp);
                uint8_t* p = mem(wp, part);
                if (!p) return false;
                std::memcpy(p, &data[done], part);
                done += part; n -= part; step(part);
            }
        }
        uint32_t rep = wp & 0x00FFFFFFu;
        if (c + 1 == numChunks) rep |= (1u << 27);
        outReports.push_back(rep);
    }
    return true;
}

// A refresh of the console's GamePad output begins. If the capture runs, the picture that now comes in is the
// encoder's next frame: it says so at once (status bit 0) and reports the data when the picture is in.
void DrhVideo::Frame(const uint8_t* rgbx, int stride) {
    frames++;
    if (due != ~0ull) Publish(true);                          // (the last one, if the chip's clock did not get there)
    vinStatus |= 1u;                                          // the input's frame event
    if (usClock) frameTime = usClock();
    inFlight = Capturing();
    if (!Encoding()) { have = false; return; }
    have = true; blank = rgbx == nullptr; asyncKicked = false;
    if (rgbx) {
        picture.resize(size_t(w) * h * 4);
        if (stride == w * 4) std::memcpy(picture.data(), rgbx, size_t(w) * h * 4);
        else for (int y = 0; y < h; y++) std::memcpy(&picture[size_t(y) * w * 4], rgbx + size_t(y) * stride, size_t(w) * 4);
    }
    encStatus |= 1u;                                          // a frame starts
    // ASSUMPTION: the data is reported 15 ms after the frame's start (the picture takes 16.7 ms to come in;
    // both DRH and GamePad firmwares expect this phase relative to frameTime). Two-stage schedule:
    //   1) At T + 5 ms: firmware has already run its frame-start ISR and finalized keyframe bit 7 + bitrate;
    //      kick AsyncEncoder in parallel on the worker thread (takes ~1.2 ms DRH / ~3.5 ms camera).
    //   2) At T + 15 ms: AsyncEncoder is already done; publish into the ring with zero stall on the CPU thread.
    if (clock) {
        // Over real 5 GHz USB Wi-Fi, kick x264 at T + 0.5 ms (after DRH's frame-start ISR sets bit 7)
        // and publish at T + 2.5 ms so even 16-packet IDRs finish over USB + 5 GHz Wi-Fi well before
        // the real GamePad's 16.683 ms decode-before-scanout deadline.
        const bool realWifi = (w == kW) && host::radio::UsbAirBridge::Instance().Active();
        publishAt = *clock + (realWifi ? 270000u : 1620000u);
        due = host::H264Encoder::Available() ? (*clock + (realWifi ? 54000u : 540000u)) : publishAt;
    } else {
        Publish(true);
    }
}

void DrhVideo::Publish(bool forceNow) {
    if (!have || !encOn) { due = publishAt = ~0ull; return; }
    // Stage 1 (T + 5 ms): start asynchronous encoding once firmware has finalized kEng+0x00 bit 7.
    if (!forceNow && !asyncKicked && clock && host::H264Encoder::Available()) {
        const bool key = first || (R(kEng + 0x00) & 0x80u);
        KickAsync(key);
        due = publishAt;
        return;
    }
    due = publishAt = ~0ull;
    have = false;
    inFlight = false;
    const bool kicked = asyncKicked;
    asyncKicked = false;
    // Bit 7 of the engine's control asks for a key frame; the firmware sets it just after the frame's start
    // (0x9914) and clears it a frame later, so it is looked at when the frame is compressed.
    const bool key = first || (R(kEng + 0x00) & 0x80u);
    bool ok = false;
    if (async && kicked) {
        WaitAsync();
        if (async->hasResult && async->key == key) {
            ok = async->ok;
            slice.swap(async->slice);
            async->hasResult = false;
        } else {
            async->hasResult = false;
            ok = Encode(async->blank ? nullptr : async->pic.data(), w * 4, key);
        }
    } else {
        ok = Encode(blank ? nullptr : picture.data(), w * 4, key);
    }
    if (!ok) return;
    const uint32_t mbH = uint32_t((h + 15) / 16);
    const uint32_t rowsPerSlice = (R(kVenc + 0x38) >> 8) & 0x7Fu;
    const uint32_t numChunks = (w == kW && rowsPerSlice > 0 && rowsPerSlice < mbH)
                               ? (mbH + rowsPerSlice - 1u) / rowsPerSlice
                               : 1u;
    std::vector<uint32_t> reps;
    if (!PutChunks(slice, numChunks, reps) || reps.empty()) {
        dropped++;
        encStatus |= 4u;                                      // ASSUMPTION: a full ring is reported as error bit 2
        if (trace) std::printf("[%s] video: no room in the ring for a frame of %zu bytes\n", tag, slice.size());
        return;
    }
    first = false;
    encoded++; keys += key; bytes += slice.size();
    if (g_dump && w == kW) g_dump->Frame(slice, key);
    reportQueue.clear();
    report = reps[0];
    for (size_t i = 1; i < reps.size(); i++) reportQueue.push_back(reps[i]);
    encStatus |= 2u;                                          // data, up to the first chunk's report position
    if (trace && (key || encoded % 600 == 0 || encoded < 8)) std::printf("[%s] video: frame %llu, %zu bytes%s, %zu chunks, ring at %06x\n", tag, (unsigned long long)encoded, slice.size(), key ? ", key" : "", reps.size(), wp);
}

int DrhVideo::BitrateKbps() const {
    // The firmware gives the encoder a bit budget per macroblock (+0x808 of the tables: 0xF0008808); the picture
    // is 54 x 30 macroblocks at 59.94 a second.
    const uint32_t perMb = R(0xF0008808u) & 0xFFFu;
    const uint32_t mbs = uint32_t((w + 15) / 16) * uint32_t((h + 15) / 16);
    int kbps = perMb ? int(uint64_t(perMb) * mbs * 5994u / 100000u) : 16000;
    // Over 20 MHz 1SS USB Wi-Fi, cap video bitrate to 7.5 Mbps (crisp at 854x480) so heavy 3D scenes
    // and IDRs stay ~4-8 packets (~2-4 ms airtime) instead of saturating the 16.683 ms frame budget.
    if (w == kW && host::radio::UsbAirBridge::Instance().Active()) {
        kbps = std::min(kbps, 7500);
    }
    return kbps;
}

// The compression is the host's work (host/video/h264_encoder.h); what the chip's registers say about it is here.
bool DrhVideo::Encode(const uint8_t* rgbx, int stride, bool key) {
    if (!host::H264Encoder::Available()) {
        static bool said = false;
        if (!said) { said = true; std::printf("[%s] video: built without the encoder (run tools/build_x264_drh.sh, then configure again): no picture goes out\n", tag); }
        return false;
    }
    const int kbps = BitrateKbps();
    if (!enc) enc = new host::H264Encoder(w, h);
    return enc->Encode(rgbx, stride, kbps, key, slice);
}

} // namespace console
