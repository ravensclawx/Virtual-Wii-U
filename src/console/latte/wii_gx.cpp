#include "console/latte/wii_gx.h"
#include "console/memory.h"
#include "host/platform.h"
#include <algorithm>
#include <cstdio>
#include <cmath>
#include <cstring>
#include <condition_variable>
#include <mutex>
#include <thread>
#include <system_error>
#include <functional>

namespace console {

// Large draws partition the framebuffer by row. The submitting thread
// joins the work and waits before decoding the next FIFO command.
class WiiGx::RasterWorkers {
    std::mutex mutex_;
    std::condition_variable ready_, done_;
    std::vector<std::thread> threads_;
    std::function<void(unsigned)> draw_;
    unsigned generation_ = 0, pending_ = 0;
    bool stop_ = false;

    void Work(unsigned index) {
        unsigned last = 0;
        std::unique_lock lock(mutex_);
        for (;;) {
            ready_.wait(lock, [&] { return stop_ || last != generation_; });
            if (stop_) return;
            last = generation_;
            lock.unlock();
            draw_(index);
            lock.lock();
            if (!--pending_) done_.notify_one();
        }
    }
public:
    RasterWorkers() {
        const unsigned n = std::clamp(std::thread::hardware_concurrency(), 1u, 6u);
        threads_.reserve(n-1);
        for (unsigned i = 1; i < n; ++i) {
            try { threads_.emplace_back([this, i] { Work(i); }); }
            catch (const std::system_error&) { break; }
        }
    }
    ~RasterWorkers() {
        {
            std::lock_guard lock(mutex_);
            stop_ = true;
        }
        ready_.notify_all();
        for (auto& thread : threads_) thread.join();
    }
    template<class F> void Run(int top, int bottom, const F& draw) {
        const int count = int(threads_.size()) + 1;
        std::unique_lock lock(mutex_);
        draw_ = [&](int i) {
            draw(top + (bottom-top)*i/count, top + (bottom-top)*(i+1)/count);
        };
        pending_ = unsigned(threads_.size());
        ++generation_;
        lock.unlock();
        ready_.notify_all();
        draw_(0);
        lock.lock();
        done_.wait(lock, [&] { return !pending_; });
        draw_ = {};
    }
};

WiiGx::WiiGx() {
    // Default to RGBA until the guest writes the TEV swap tables.
    for (unsigned i = 0; i < 4; ++i) {
        bp_[0xF6 + 2*i] = 0x4;
        bp_[0xF7 + 2*i] = 0xE;
    }
    // Until programmed, use the centered non-AA copy kernel.
    bp_[0x53] = (21 << 12) | (22 << 18);
    bp_[0x54] = 21;
    bp_[0xF3] = 0x3F0000; // both comparisons pass until configured
}
WiiGx::~WiiGx() { SetThreaded(false); }

// The command processor reads the FIFO on a thread of its own, as the chip's does beside the
// processor: the processor that fills the FIFO goes on while the picture is drawn. What the two
// share are the pixel engine's finish and token events, the count of display copies and guest
// memory. The processor waits only when the FIFO holds more than kFifoLag bytes not yet read
// (our choice: the real FIFO's size and watermarks are the guest's and are not modelled).
void WiiGx::SetThreaded(bool on) {
    if (on == threaded_) return;
    if (on) {
        quit_ = false;
        threaded_ = true;
        reader_ = std::thread([this] { host::SetThreadName("Wii graphics"); ReadFifo(); });
        return;
    }
    WaitIdle(false);
    {
        std::lock_guard lock(queueMutex_);
        quit_ = true;
    }
    queueReady_.notify_all();
    reader_.join();
    threaded_ = false;
}

void WiiGx::Submit(Bus& bus) {
    constexpr size_t kFifoLag = 1024 * 1024;
    std::unique_lock lock(queueMutex_);
    queueIdle_.wait(lock, [&] { return queue_.size() < kFifoLag; });
    bus_ = &bus;
    queue_.insert(queue_.end(), gather_.begin(), gather_.end());
    lock.unlock();
    queueReady_.notify_one();
}

void WiiGx::ReadFifo() {
    std::vector<uint8_t> batch;
    std::unique_lock lock(queueMutex_);
    for (;;) {
        queueReady_.wait(lock, [&] { return quit_ || !queue_.empty(); });
        if (quit_) return;
        batch.swap(queue_);
        reading_ = true;
        lock.unlock();
        queueIdle_.notify_all();
        if (!blocked_) {
            stream_.insert(stream_.end(), batch.begin(), batch.end());
            const auto consumed = Decode(*bus_, stream_.data(), stream_.size(), false);
            stream_.erase(stream_.begin(), stream_.begin() + consumed);
        }
        batch.clear();
        lock.lock();
        reading_ = false;
        if (queue_.empty()) queueIdle_.notify_all();
    }
}

// Waits until the reader has nothing left. `discard`: what it has not started on is dropped.
void WiiGx::WaitIdle(bool discard) {
    if (!threaded_) return;
    std::unique_lock lock(queueMutex_);
    if (discard) queue_.clear();
    queueIdle_.wait(lock, [&] { return queue_.empty() && !reading_; });
}

void WiiGx::ResetFifo() {
    WaitIdle(true);
    used_ = cpControl_ = 0;
    stream_.clear();
    blocked_ = abort_ = false;
}

uint32_t WiiGx::Read(uint32_t address) const {
    switch (address) {
    case 0x0C000000: return cpControl_;
    case 0x0C00300C: return base_;
    case 0x0C003010: return end_;
    case 0x0C003014: return write_;
    case 0x0C003018: return abort_;
    case 0x0C001008: return peControl_ | tokenValue_.load() << 16;
    default: return 0;
    }
}

void WiiGx::Write(uint32_t address, uint32_t value) {
    switch (address) {
    case 0x0C000000: cpControl_ = value & 0x3F; break;
    case 0x0C00300C: base_ = value & 0x1FFFFFE0; break;
    case 0x0C003010: end_ = value & 0x1FFFFFE0; break;
    case 0x0C003014:
        // Rebinding the gather pipe starts a new aligned burst. An old
        // partial flush must not become the prefix of a display list.
        used_ = 0;
        write_ = value & 0x1FFFFFE0;
        break;
    case 0x0C003018:
        // PI FIFO abort. Neither a partially gathered burst nor an
        // incomplete command belongs to the next submission.
        abort_ = value & 1;
        if (abort_) {
            WaitIdle(true);
            used_ = 0;
            stream_.clear();
            blocked_ = false;
        }
        break;
    case 0x0C001008:
        if (value & 8) finish_ = false;
        if (value & 4) token_ = false;
        peControl_ = value & 0xFFF3u;
        tokenValue_ = value >> 16;
        break;
    }
}

void WiiGx::Gather(Bus& bus, unsigned bytes, uint32_t value) {
    if (abort_) return;
    // Stores to any address within the FIFO port append in bus order.
    while (bytes) {
        gather_[used_++] = uint8_t(value >> (8 * --bytes));
        if (used_ != gather_.size()) continue;
        used_ = 0;
        if (write_ < base_ || write_ > end_ || !end_) continue;
        auto* dst = bus.GetPhysPtr(write_, 32);
        if (!dst) continue;
        std::memcpy(dst, gather_.data(), 32);
        write_ = write_ == end_ ? base_ : write_ + 32;
        // With GPLink clear, PI gathers into RAM (e.g. building a display
        // list) without advancing the command processor FIFO.
        if ((cpControl_ & 0x10) && !blocked_) {
            if (threaded_) { Submit(bus); continue; }
            stream_.insert(stream_.end(), gather_.begin(), gather_.end());
            const auto consumed = Decode(bus, stream_.data(), stream_.size(), false);
            stream_.erase(stream_.begin(), stream_.begin() + consumed);
        }
    }
}

static uint32_t Word(const uint8_t* p) {
    return uint32_t(p[0]) << 24 | uint32_t(p[1]) << 16 | uint32_t(p[2]) << 8 | p[3];
}

// VCD selects direct data, byte indices or big-endian halfword indices
// independently for each attribute. Matrix indices always occupy one byte.
struct PolygonLayout {
    struct Field { unsigned mode, offset, size; };
    unsigned stride = 0;
    Field position{}, normal{}, color{}, texcoord{};

    bool Init(unsigned lo, unsigned hi, unsigned vat) {
        if ((lo & ~0x7E03u) || (hi & ~3u) || !(lo & 0x600)) return false;
        stride = (lo & 1) + ((lo >> 1) & 1);
        auto field = [&](Field& dst, unsigned mode, unsigned bytes) {
            mode &= 3;
            dst = {mode, stride, bytes};
            stride += mode == 1 ? bytes : mode ? mode - 1 : 0;
        };
        auto width = [](unsigned kind) { return kind < 2 ? 1u : kind < 4 ? 2u : 4u; };
        const unsigned pos = (vat >> 1) & 7, nrm = (vat >> 10) & 7, st = (vat >> 22) & 7;
        const unsigned colorFormat = (vat >> 14) & 7;
        static constexpr unsigned colorBytes[] = {2, 3, 4, 2, 3, 4, 0, 0};
        if (pos > 4 || ((lo & 0x1800) && ((vat & 512) || nrm > 4)) ||
            ((lo & 0x6000) && !colorBytes[colorFormat]) ||
            (hi && (!(vat & (1u << 21)) || st > 4))) return false;
        field(position, lo >> 9, (2 + (vat & 1))*width(pos));
        field(normal, lo >> 11, 3*width(nrm));
        field(color, lo >> 13, colorBytes[colorFormat]);
        field(texcoord, hi, 2*width(st));
        return true;
    }
};

size_t WiiGx::Decode(Bus& bus, const uint8_t* data, size_t size, bool list) {
    size_t cursor = 0;
    while (cursor < size) {
        const auto* p = data + cursor;
        const size_t left = size - cursor;
        if (p[0] == 0 || p[0] == 0x48) { ++cursor; continue; }
        if (left < 5) break;
        const uint32_t arg = Word(p + 1);
        switch (p[0]) {
        case 0x08:
            if (left < 6) goto partial;
            cp_[p[1]] = Word(p + 2);
            cursor += 6;
            break;
        case 0x10: {
            const unsigned count = 1 + ((arg >> 16) & 15);
            if (left < 5 + count * 4) goto partial;
            const unsigned first = arg & 0xFFFF;
            for (unsigned i = 0; i < count && first + i < xf_.size(); ++i)
                xf_[first + i] = Word(p + 5 + i * 4);
            cursor += 5 + count * 4;
            break;
        }
        case 0x20: case 0x28: case 0x30: case 0x38: {
            const unsigned array = 12 + (p[0] - 0x20) / 8;
            const unsigned count = 1 + ((arg >> 12) & 15);
            const uint32_t address = (cp_[0xA0 + array] & 0x3FFFFFFF) +
                (arg >> 16) * (cp_[0xB0 + array] & 255);
            const auto* src = bus.GetPhysPtr(address, count * 4);
            if (!src) goto unsupported;
            for (unsigned i = 0; i < count; ++i)
                xf_[(arg & 4095) + i] = Word(src + 4*i);
            cursor += 5;
            break;
        }
        case 0x40: {
            if (left < 9) goto partial;
            const uint32_t length = Word(p+5);
            if (list || length > 0x04000000) goto unsupported;
            if (length) {
                const auto* commands = bus.GetPhysPtr(arg & 0x3FFFFFFF, length);
                if (!commands || Decode(bus, commands, length, true) != length) {
                    blocked_ = true;
                    return cursor;
                }
            }
            cursor += 9;
            break;
        }
        case 0x61:
            LoadBp(bus, arg);
            cursor += 5;
            break;
        default: {
            const unsigned vat = cp_[0x70 + (p[0]&7)];
            // Keep the cached affine path for orthographic UI rectangles.
            // Perspective quads need the same clipping and divide as triangles.
            const bool rectangle = (cp_[0x50] == 0x200 ||
                (cp_[0x50] == 0x2200 && ((vat >> 14) & 7) == 5)) &&
                (vat & 14) == 8 && (xf_[0x1026] || cp_[0x60] > 3) &&
                (cp_[0x60] != 2 || cp_[0x50] == 0x200) && cp_[0x60] != 3;
            if ((p[0] & 0xF0) == 0x90 || (p[0] & 0xF8) == 0xA0 ||
                ((p[0] & 0xF8) == 0x80 && !rectangle)) {
                PolygonLayout layout;
                if (!layout.Init(cp_[0x50], cp_[0x60], vat)) goto unsupported;
                const unsigned count = arg >> 16;
                const unsigned bytes = 3 + count * layout.stride;
                if (left < bytes) goto partial;
                if (!Triangles(bus, p[0], count, p+3, layout)) goto unsupported;
                cursor += bytes;
                break;
            }
            if ((p[0] & 0xF8) == 0x80 && !(p[2] & 3)) {
                const unsigned count = arg >> 16;
                const unsigned stride = VertexStride(p[0] & 7);
                const unsigned bytes = 3 + count * stride;
                if (left < bytes) goto partial;
                for (unsigned i = 0; i < count; i += 4) {
                    if (!FillQuad(bus, p[0] & 7, p + 3 + i * stride)) goto unsupported;
                }
                cursor += bytes;
                break;
            }
        }
unsupported:
            // Never scan past unknown vertex data looking for a finish.
            std::printf("[GX] unsupported FIFO opcode %02x, next bytes %08x, write=%08x pending=%zu "
                        "VCD=%08x/%08x VAT=%08x GEN=%06x TEX=%06x TEV=%06x/%06x PE=%06x/%06x projection=%u\n",
                        unsigned(p[0]), arg, write_, left, cp_[0x50], cp_[0x60], cp_[0x70 + (p[0] & 7)],
                        bp_[0], bp_[0x88], bp_[0xC0], bp_[0xC1], bp_[0x41], bp_[0x43], xf_[0x1026]);
            blocked_ = true;
            return cursor;
        }
    }
partial:
    return cursor;
}

void WiiGx::LoadBp(Bus& bus, uint32_t word) {
    const unsigned index = word >> 24;
    const uint32_t data = (bp_[index] & ~mask_) | (word & mask_);
    bp_[index] = data;
    if (index >= 0xE0 && index <= 0xE7)
        ((data & 0x800000) ? konst_ : tev_)[index - 0xE0] = data;
    mask_ = index == 0xFE ? data : 0xFFFFFF;
    switch (index) {
    case 0x45: if (data & 2) finish_ = true; break;
    case 0x47: case 0x48:
        tokenValue_ = data & 0xFFFF;
        if (index == 0x48) token_ = true;
        break;
    case 0x52: Copy(bus, data); break;
    case 0x65: {
        // TLUT destination addresses are in 512-byte units, lengths in 32-byte lines.
        const unsigned offset = (data & 1023) * 512;
        const unsigned size = ((data >> 10) & 2047) * 32;
        if (!size) break;
        if (const auto* src = bus.GetPhysPtr(bp_[0x64] << 5, size)) {
            if (palette_.empty()) palette_.resize(1024 * 1024);
            std::memcpy(palette_.data() + offset, src, size);
        }
        break;
    }
    }
}

static float Float(uint32_t bits) {
    float value;
    std::memcpy(&value, &bits, sizeof(value));
    return value;
}

static bool AlphaPass(unsigned state, unsigned a) {
    auto compare = [a](unsigned mode, unsigned ref) {
        // Each comparison mode selects a subset of less, equal and greater.
        const unsigned relation = a < ref ? 1 : a == ref ? 2 : 4;
        return (mode & relation) != 0;
    };
    const bool left = compare(state >> 16, state & 255);
    const bool right = compare(state >> 19, (state >> 8) & 255);
    switch (state >> 22) {
    case 0: return left && right;
    case 1: return left || right;
    case 2: return left != right;
    default: return left == right;
    }
}

static uint32_t Blend(uint32_t src, uint32_t dst, unsigned alpha) {
    if (alpha == 255) return src;
    if (!alpha) return dst & 0xFFFFFF;
    uint32_t result = 0;
    for (int shift = 0; shift <= 16; shift += 8) {
        const unsigned a = (src >> shift) & 255, b = (dst >> shift) & 255;
        result |= ((a * alpha + b * (255-alpha) + 127) / 255) << shift;
    }
    return result;
}

// Blend two independent byte lanes at once. The weighted sum plus
// rounding and correction never exceeds 65535 in either lane.
static uint32_t BlendRgba(uint32_t src, uint32_t dst) {
    const unsigned alpha = src >> 24;
    if (!alpha) return dst;
    if (alpha == 255) return src;
    auto pair = [alpha](uint32_t a, uint32_t b) {
        constexpr uint32_t mask = 0x00FF00FF;
        const uint32_t n = (a & mask)*alpha + (b & mask)*(255-alpha) + 0x00800080;
        return ((n + ((n >> 8) & mask)) >> 8) & mask;
    };
    return pair(src, dst) | (pair(src >> 8, dst >> 8) << 8);
}

// The pixel engine can write the alpha plane independently. In particular,
// a mask pass can precede a color pass that blends against destination alpha.
struct PixelWrite {
    unsigned mode, constant;
    bool hasAlpha;

    uint32_t operator()(uint32_t rgb, unsigned alpha, uint32_t dst) const {
        const unsigned da = hasAlpha ? dst >> 24 : 255;
        const bool blend = mode & 1;
        const bool subtract = mode & 0x800;
        const bool writeAlpha = hasAlpha && (mode & 16);
        if (!blend && (mode & 2)) {
            // Logic operations are bitwise, including the alpha plane.
            const unsigned src = rgb | (alpha << 24);
            unsigned value = 0;
            switch ((mode >> 12) & 15) {
            case 0: break;
            case 1: value = src & dst; break;
            case 2: value = src & ~dst; break;
            case 3: value = src; break;
            case 4: value = ~src & dst; break;
            case 5: value = dst; break;
            case 6: value = src ^ dst; break;
            case 7: value = src | dst; break;
            case 8: value = ~(src | dst); break;
            case 9: value = ~(src ^ dst); break;
            case 10: value = ~dst; break;
            case 11: value = src | ~dst; break;
            case 12: value = ~src; break;
            case 13: value = ~src | dst; break;
            case 14: value = ~(src & dst); break;
            case 15: value = ~0u; break;
            }
            if (constant & 256) value = (value & 0xFFFFFF) | (constant << 24);
            const unsigned mask = ((mode & 8) ? 0xFFFFFF : 0) | (writeAlpha ? 0xFF000000u : 0);
            return (value & mask) | (dst & ~mask);
        }
        if (writeAlpha && !(constant & 256) && (mode & 0xFE9) == 0x4A9)
            return BlendRgba(rgb | (alpha << 24), dst);
        if ((mode & 8) && (!blend || (mode & 0xFE0) == 0x4A0)) {
            unsigned resultAlpha = dst >> 24;
            if (writeAlpha) {
                if (constant & 256) resultAlpha = constant & 255;
                else if (!blend) resultAlpha = alpha;
                else resultAlpha = (alpha*alpha + da*(255-alpha) + 127) / 255;
            }
            return (resultAlpha << 24) | Blend(rgb, dst, blend ? alpha : 255);
        }
        auto factor = [&](unsigned op, unsigned other) {
            switch (op & 7) {
            case 0: return 0u;
            case 1: return 255u;
            case 2: return other;
            case 3: return 255-other;
            case 4: return alpha;
            case 5: return 255-alpha;
            case 6: return da;
            default: return 255-da;
            }
        };
        uint32_t result = dst;
        for (unsigned shift = 0; shift <= 24; shift += 8) {
            if (shift == 24 ? !writeAlpha : !(mode & 8)) continue;
            const unsigned a = shift == 24 ? alpha : (rgb >> shift) & 255;
            const unsigned b = (dst >> shift) & 255;
            unsigned value = a;
            if (shift == 24 && (constant & 256)) value = constant & 255;
            else if (blend && subtract) value = b > a ? b-a : 0;
            else if (blend) value = std::min(255u,
                (a * factor(mode >> 8, b) + b * factor(mode >> 5, a) + 127) / 255);
            result = (result & ~(255u << shift)) | (value << shift);
        }
        return result;
    }
};

unsigned WiiGx::VertexStride(unsigned format) const {
    const unsigned vat = cp_[0x70 + format];
    const unsigned pos = (vat & 1) ? 12 : 8;
    const unsigned base = pos + (cp_[0x50] == 0x2200 ? 4 : 0);
    if (!cp_[0x60]) return base;
    if (cp_[0x60] == 2) return base + 1;
    const unsigned st = (vat >> 21) & 15;
    if (cp_[0x60] == 1 && st < 9) return base + (st < 5 ? 2 : 4);
    const unsigned sets = cp_[0x60] == 0x15 ? 3 : cp_[0x60] == 5 ? 2 : 1;
    return base + 8 * sets;
}

// BP splits each family of texture registers between 0x80 and 0xA0.
static unsigned TextureSlot(unsigned unit) {
    return (unit & 3) + (unit >= 4 ? 32 : 0);
}

struct Texture {
    const uint8_t* data;
    unsigned w, h, format, wrap, tw, th, bytes, tiles;

    const uint8_t* lut;
    unsigned lutFormat, lutBytes, length;
    bool linear = false;
    const std::array<uint8_t,4>* decoded = nullptr;

    bool Init(Bus& bus, const auto& bp, unsigned unit, const std::vector<uint8_t>& palette) {
        const unsigned slot = TextureSlot(unit);
        const unsigned image = bp[0x88+slot], addr = bp[0x94+slot];
        const unsigned mode = bp[0x80+slot], tlut = bp[0x98+slot];
        w = (image & 1023) + 1;
        h = ((image >> 10) & 1023) + 1;
        format = image >> 20;
        wrap = mode;
        if (format >= 8 && format <= 10) {
            const unsigned offset = (tlut & 1023) * 512;
            lutFormat = (tlut >> 10) & 3;
            lutBytes = format == 8 ? 32 : format == 9 ? 512 : 32768;
            if (offset + lutBytes > palette.size() || lutFormat == 3) return false;
            lut = palette.data() + offset;
        } else if (format > 6 && format != 14) return false;
        tw = (format >= 3 && format <= 6) || format == 10 ? 4 : 8;
        th = format == 0 || format == 8 || format == 14 ? 8 : 4;
        bytes = format == 6 ? 64 : 32;
        tiles = (w + tw - 1) / tw;
        length = tiles * ((h + th - 1) / th) * bytes;
        data = bus.GetPhysPtr(addr << 5, length);
        return data != nullptr;
    }

    static unsigned Coord(float t, unsigned size, unsigned mode) {
        if (!std::isfinite(t)) return 0;
        if ((mode & 3) == 1) t -= std::floor(t);
        if ((mode & 3) == 2) t = 1.f - std::abs(std::fmod(std::abs(t), 2.f) - 1.f);
        return std::min(size - 1, unsigned(std::clamp(t, 0.f, 1.f) * size));
    }

    // Texel centers lie half a sample past each edge. Wrap the two
    // neighbors independently so the last texel can blend into the first.
    struct Pair { unsigned lo, hi, weight; };
    static Pair Neighbors(float v, unsigned size, unsigned mode) {
        if (!std::isfinite(v)) v = 0;
        mode &= 3;
        if (mode == 1) v -= std::floor(v);
        else if (mode == 2) v = 1.f - std::abs(std::fmod(std::abs(v), 2.f) - 1.f);
        const float pos = std::clamp(v, 0.f, 1.f)*size - 0.5f;
        const int lo = int(std::floor(pos));
        const unsigned weight = unsigned((pos-lo)*256);
        return {lo < 0 ? (mode == 1 ? size-1 : 0u) : unsigned(lo),
                unsigned(lo+1) == size ? (mode == 1 ? 0u : size-1) : unsigned(lo+1), weight};
    }

    std::array<unsigned,4> Sample(float s, float t) const {
        if (!linear) return Texel(Coord(s,w,wrap), Coord(t,h,wrap >> 2));
        return Filter(Neighbors(s,w,wrap), Neighbors(t,h,wrap >> 2));
    }

    std::array<unsigned,4> Filter(Pair x, Pair y) const {
        if (decoded) {
            // The same sums as below, two channels to a 64-bit word.
            auto lanes = [&](unsigned px, unsigned py, uint64_t& rg, uint64_t& ba) {
                const auto& p = decoded[py*w+px];
                rg = p[0] | uint64_t(p[1]) << 32;
                ba = p[2] | uint64_t(p[3]) << 32;
            };
            uint64_t a0, a1, b0, b1, c0, c1, d0, d1;
            lanes(x.lo, y.lo, a0, a1);
            if (!x.weight && !y.weight) return {unsigned(a0), unsigned(a0 >> 32), unsigned(a1), unsigned(a1 >> 32)};
            lanes(x.hi, y.lo, b0, b1); lanes(x.lo, y.hi, c0, c1); lanes(x.hi, y.hi, d0, d1);
            const uint64_t wx = x.weight, wy = y.weight, half = 32768 | uint64_t(32768) << 32;
            const uint64_t r0 = ((a0*(256-wx) + b0*wx)*(256-wy) + (c0*(256-wx) + d0*wx)*wy + half) >> 16;
            const uint64_t r1 = ((a1*(256-wx) + b1*wx)*(256-wy) + (c1*(256-wx) + d1*wx)*wy + half) >> 16;
            return {unsigned(r0 & 0xFFFF), unsigned(r0 >> 32), unsigned(r1 & 0xFFFF), unsigned(r1 >> 32)};
        }
        const auto a = Texel(x.lo,y.lo);
        if (!x.weight && !y.weight) return a;
        const auto b = Texel(x.hi,y.lo), c = Texel(x.lo,y.hi), d = Texel(x.hi,y.hi);
        std::array<unsigned,4> result;
        for (unsigned k = 0; k < 4; ++k) {
            const unsigned top = a[k]*(256-x.weight) + b[k]*x.weight;
            const unsigned bottom = c[k]*(256-x.weight) + d[k]*x.weight;
            result[k] = (top*(256-y.weight) + bottom*y.weight + 32768) >> 16;
        }
        return result;
    }

    std::array<unsigned,4> Texel(unsigned x, unsigned y) const {
        if (decoded) {
            const auto& p = decoded[y*w+x];
            return {p[0],p[1],p[2],p[3]};
        }
        const auto* tile = data + ((y / th) * tiles + x / tw) * bytes;
        const unsigned n = (y % th) * tw + x % tw;
        if (format == 14) {
            // CMPR packs four big-endian 4x4 blocks in one 8x8 tile.
            const auto* block = tile + 8 * (((y & 4) >> 1) + ((x & 4) >> 2));
            const unsigned a = block[0] * 256 + block[1], b = block[2] * 256 + block[3];
            const unsigned index = (block[4 + (y & 3)] >> (6 - 2 * (x & 3))) & 3;
            auto component = [&](unsigned shift, unsigned mask) {
                const unsigned c = ((a >> shift) & mask) * 255 / mask;
                const unsigned d = ((b >> shift) & mask) * 255 / mask;
                if (index < 2) return index ? d : c;
                if (a <= b) return (c + d) / 2;
                return index == 2 ? (5*c + 3*d) / 8 : (3*c + 5*d) / 8;
            };
            return {component(11,31), component(5,63), component(0,31), a <= b && index == 3 ? 0u : 255u};
        }
        if (format == 6) {
            const auto* p = tile + 2*n;
            return {p[1], p[32], p[33], p[0]};
        }
        if (format >= 3) {
            const auto* pair = (format == 8 || format == 9) ? tile : tile + 2*n;
            unsigned encoding = format;
            if (lut) {
                unsigned index;
                if (format == 8) index = (tile[n/2] >> (n & 1 ? 0 : 4)) & 15;
                else if (format == 9) index = tile[n];
                else index = ((pair[0] & 63) << 8) | pair[1];
                pair = lut + 2 * index;
                encoding = 3 + lutFormat;
            }
            const unsigned v = (pair[0] << 8) | pair[1];
            auto five = [](unsigned c) { return ((c & 31) * 255 + 15) / 31; };
            if (encoding == 4) return {five(v >> 11), ((v >> 5) & 63) * 255 / 63, five(v), 255};
            if (encoding == 5 && (v & 0x8000)) return {five(v >> 10), five(v >> 5), five(v), 255};
            if (encoding == 5) return {((v >> 8) & 15)*17, ((v >> 4) & 15)*17, (v & 15)*17, (v >> 12)*255/7};
            return {v & 255, v & 255, v & 255, v >> 8};
        }
        if (format == 2) {
            const unsigned c = (tile[n] & 15) * 17;
            return {c,c,c,unsigned(tile[n] >> 4) * 17};
        }
        const unsigned c = format ? tile[n] : ((tile[n / 2] >> (x & 1 ? 0 : 4)) & 15) * 17;
        return {c,c,c,c};
    }
};

using Pixel = std::array<unsigned,4>;
// Each pair of KSEL registers also holds four two-bit input selectors.
static unsigned SwapTable(const auto& bp, unsigned index) {
    const unsigned r = 0xF6 + 2*(index & 3);
    return (bp[r] & 15) | ((bp[r+1] & 15) << 4);
}

static bool UsesRaster(const auto& bp, unsigned stages) {
    for (unsigned i = 0; i < stages; ++i) {
        for (unsigned j = 0; j < 4; ++j) {
            const unsigned rgb = (bp[0xC0+2*i] >> (12-4*j)) & 15;
            const unsigned alpha = (bp[0xC1+2*i] >> (13-3*j)) & 7;
            if (rgb == 10 || rgb == 11 || alpha == 5) return true;
        }
    }
    return false;
}

static unsigned TevConstant(const auto& konst, unsigned kc, unsigned k) {
    if (kc < 8) return kc ? 256 - kc * 32 : 255;
    const unsigned c = kc >= 16 ? (kc - 16) / 4 : k;
    return (konst[2*(kc & 3) + (c == 1 || c == 2)] >> (c & 1 ? 12 : 0)) & 255;
}

static Pixel Shade(const auto& bp_, const auto& konst_, const Texture* tex,
                   unsigned stages, bool sets, const auto& coord,
                   const auto& channel, const Pixel& raster) {
    auto order = [&](unsigned i) { return bp_[0x28 + i/2] >> (12 * (i & 1)); };
    Pixel out{};
    // TEV reads all four inputs before committing RGB and alpha
    // independently. Register 0 holds the previous stage result.
    Pixel reg[4]{};
    for (unsigned j = 0; j < 4; ++j)
        for (unsigned k = 0; k < 4; ++k) reg[j][k] = channel(j,k);
    for (unsigned i = 0; i < stages; ++i) {
        const unsigned route = order(i), unit = route & 7, uv = (route >> 3) & 7;
        Pixel sample{255,255,255,255};
        if ((route & 64) && sets)
            sample = tex[unit].Sample(coord(2*uv), coord(2*uv+1));
        const unsigned swaps = bp_[0xC1 + 2*i];
        const unsigned textureMap = SwapTable(bp_, swaps >> 2);
        const unsigned rasterMap = SwapTable(bp_, swaps);
        const unsigned sel = bp_[0xF6 + i/2] >> (4 + 10 * (i & 1));
        auto input = [&](unsigned k, unsigned j) -> int {
            const bool alpha = k == 3;
            const unsigned op = bp_[0xC0 + 2*i + alpha];
            const unsigned kc = (sel >> (alpha ? 5 : 0)) & 31;
            unsigned src = alpha ? ((op >> (13-3*j)) & 7) * 2 : (op >> (12-4*j)) & 15;
            if (alpha && src >= 12) src += src == 12 ? 2 : 1;
            if (src < 8) return reg[src/2][src & 1 ? 3 : k];
            if (src < 10) return sample[(textureMap >> (src & 1 ? 6 : 2*k)) & 3];
            if (src < 12) return raster[(rasterMap >> (src & 1 ? 6 : 2*k)) & 3];
            return src == 12 ? 255 : src == 13 ? 128 : src == 14 ? int(TevConstant(konst_, kc, k)) : 0;
        };
        // Packed compare modes use the same color A/B inputs for RGB
        // and alpha. R is the low byte, then G, then B. A8 and RGB8
        // select independent channel comparisons instead.
        const unsigned colorOp = bp_[0xC0 + 2*i];
        unsigned packedA = 0, packedB = 0;
        if (((colorOp & 0x30000) == 0x30000 && (colorOp & 0x300000) != 0x300000) ||
            ((swaps & 0x30000) == 0x30000 && (swaps & 0x300000) != 0x300000)) {
            for (unsigned k = 0; k < 3; ++k) {
                packedA |= unsigned(input(k,0)) << (8*k);
                packedB |= unsigned(input(k,1)) << (8*k);
            }
        }
        for (unsigned k = 0; k < 4; ++k) {
            const unsigned op = k == 3 ? swaps : colorOp;
            const int a = input(k,0), b = input(k,1), c = input(k,2), d = input(k,3);
            const unsigned bias = (op >> 16) & 3, scale = (op >> 20) & 3;
            int value;
            if (bias == 3) {
                constexpr unsigned masks[] = {0xFF, 0xFFFF, 0xFFFFFF, 0xFF};
                const unsigned mask = masks[scale];
                const unsigned lhs = scale == 3 ? unsigned(a) : packedA & mask;
                const unsigned rhs = scale == 3 ? unsigned(b) : packedB & mask;
                value = d + (((op & 0x40000) ? lhs == rhs : lhs > rhs) ? c : 0);
            } else {
                const int mix = (a * (255-c) + b * c + 127) / 255;
                value = d + ((op & 0x40000) ? -mix : mix) + (bias == 1 ? 128 : bias == 2 ? -128 : 0);
                value = scale == 3 ? value / 2 : value * (1 << scale);
            }
            out[k] = unsigned(std::clamp(value, 0, 255));
        }
        for (unsigned k = 0; k < 4; ++k)
            reg[(bp_[0xC0 + 2*i + (k == 3)] >> 22) & 3][k] = out[k];
    }
    return out;
}

// Direct or indexed XY/XYZ, normals, RGBA8 and ST.
// Positions and normals use the selected XF matrices. Color and alpha
// channels independently select material, lights and attenuation.
bool WiiGx::Triangles(Bus& bus, unsigned opcode, unsigned count, const uint8_t* indices, const PolygonLayout& layout) {
    const unsigned vat = cp_[0x70 + (opcode & 7)];
    const bool textured = layout.texcoord.mode != 0;
    const unsigned posFmt = vat & 15, stFmt = (vat >> 21) & 15;
    const unsigned components = 2 + (posFmt&1);
    const unsigned kindPos = posFmt >> 1, kindST = stFmt >> 1;
    const unsigned stride = layout.stride;
    const unsigned stages = 1 + ((bp_[0] >> 10) & 15);
    Texture tex[8]{};
    auto order = [&](unsigned i) { return bp_[0x28+i/2] >> (12*(i&1)); };
    for (unsigned i = 0; i < stages; ++i) {
        const unsigned j = order(i) & 7;
        if ((order(i) & 64) && !tex[j].data &&
            !tex[j].Init(bus, bp_, j, palette_)) return false;
    }
    unsigned generators = 0;
    for (unsigned i = 0; i < stages; ++i)
        if (order(i) & 64) generators = std::max(generators, 1u + ((order(i) >> 3) & 7));
    struct STQ { float s, t, q; };
    struct Vertex {
        float x, y, z, inv;
        Pixel color;
        float cx, cy, cz, cw;
        STQ uv[8];
    };
    auto attribute = [&](const uint8_t* vertex, PolygonLayout::Field field, unsigned array) -> const uint8_t* {
        const auto* src = vertex + field.offset;
        if (field.mode == 1) return src;
        const unsigned index = field.mode == 2 ? src[0] : (src[0] << 8) | src[1];
        return bus.GetPhysPtr((cp_[0xA0+array] & 0x3FFFFFFF) + index*(cp_[0xB0+array] & 255), field.size);
    };
    auto width = [](unsigned kind) { return kind < 2 ? 1u : kind < 4 ? 2u : 4u; };
    auto read = [](const uint8_t* p, unsigned kind, unsigned frac) {
        if (kind == 4) return Float(Word(p));
        int value = kind < 2 ? *p : (p[0] << 8) | p[1];
        if (kind == 1) value = int8_t(value);
        if (kind == 3) value = int16_t(value);
        return float(value) / float(1u << (frac & 31));
    };
    auto xf = [&](unsigned a) { return Float(xf_[a]); };
    auto vertex = [&](const uint8_t* idx, Vertex& v) {
        const unsigned matrix = ((cp_[0x50]&1 ? idx[0] : cp_[0x30]) & 63) * 4;
        const unsigned elem = width(kindPos);
        const auto* p = attribute(idx, layout.position, 0);
        v.color.fill(255);
        if (layout.color.mode) {
            const auto* color = attribute(idx, layout.color, 2);
            if (!color) return false;
            const unsigned format = (vat >> 14) & 7;
            const unsigned pair = (color[0] << 8) | color[1];
            auto five = [](unsigned x) { return ((x & 31) << 3) | ((x & 31) >> 2); };
            auto six = [](unsigned x) { return ((x & 63) << 2) | ((x & 63) >> 4); };
            switch (format) {
            case 0: v.color = {five(pair >> 11), six(pair >> 5), five(pair), 255}; break;
            case 1: case 2: v.color = {color[0], color[1], color[2], 255}; break;
            case 3:
                for (unsigned k = 0; k < 4; ++k) v.color[k] = ((pair >> (12-4*k)) & 15)*17;
                break;
            case 4: {
                const unsigned packed = (pair << 8) | color[2];
                for (unsigned k = 0; k < 4; ++k) v.color[k] = six(packed >> (18-6*k));
                break;
            }
            case 5: v.color = {color[0], color[1], color[2], color[3]}; break;
            }
        }
        if (!p) return false;
        float object[3]{}, pos[3]{};
        for (unsigned j = 0; j < components; ++j)
            object[j] = read(p+elem*j, kindPos, vat >> 4);
        for (unsigned k = 0; k < 3; ++k) {
            const unsigned m = matrix + k*4;
            pos[k] = xf(m+3);
            for (unsigned j = 0; j < components; ++j)
                pos[k] += xf(m+j)*object[j];
        }
        // XF normal matrices occupy three rows per transform. Normalize
        // after transforming so a scaled model still receives unit lighting.
        float rawNormal[3]{}, normal[3]{};
        if (layout.normal.mode) {
            const unsigned kind = (vat >> 10) & 7;
            const auto* n = attribute(idx, layout.normal, 1);
            if (!n) return false;
            const unsigned base = 0x400 + ((matrix/4)&31)*3;
            for (unsigned j = 0; j < 3; ++j) {
                const float value = kind == 4 ? Float(Word(n+j*4)) :
                    kind == 3 ? read(n+2*j, 3, 14) : float(int8_t(n[j]))/64;
                rawNormal[j] = value;
                for (unsigned k = 0; k < 3; ++k) normal[k] += xf(base+3*k+j)*value;
            }
            const float len = std::sqrt(normal[0]*normal[0]+normal[1]*normal[1]+normal[2]*normal[2]);
            if (len > 0) for (float& component : normal) component /= len;
        }
        for (unsigned k = 0; k < 4; ++k) {
            const unsigned config = xf_[k == 3 ? 0x1010 : 0x100E];
            auto component = [k](unsigned rgba) { return (rgba >> (24-8*k)) & 255; };
            const unsigned material = (config & 1) ? v.color[k] : component(xf_[0x100C]);
            float light = 255;
            if (config & 2) {
                light = config & 64 ? v.color[k] : component(xf_[0x100A]);
                const unsigned mask = ((config >> 2)&15) | ((config >> 7)&240);
                for (unsigned j = 0; j < 8; ++j) {
                    if (!(mask & (1u << j))) continue;
                    const unsigned base = 0x600 + 16*j;
                    // XF channel control selects independent diffuse and
                    // attenuation functions. Specular lights store their
                    // half vector in the direction field.
                    float factor = 1;
                    if (config & 0x380) {
                        float dot = 0, length2 = 0, angle = 0;
                        const bool spot = config & 0x400;
                        for (unsigned axis = 0; axis < 3; ++axis) {
                            const float delta = xf(base+10+axis) - pos[axis];
                            dot += delta*normal[axis];
                            length2 += delta*delta;
                            if (config & 0x200)
                                angle += xf(base+13+axis)*(spot ? delta : normal[axis]);
                        }
                        const float distance = std::sqrt(length2);
                        const float diffuse = distance > 0 ? dot/distance : 0;
                        if (config & 0x180)
                            factor = config & 256 ? std::max(0.f, diffuse) : diffuse;
                        if (config & 0x200) {
                            if (spot) angle = distance > 0 ? angle/distance : 0;
                            else if (dot <= 0) angle = 0;
                            angle = std::max(0.f, angle);
                            auto polynomial = [&](unsigned offset, float x) {
                                return xf(base+offset) + x*(xf(base+offset+1) + x*xf(base+offset+2));
                            };
                            const float divisor = polynomial(7, spot ? distance : angle);
                            factor *= divisor > 0 ? std::max(0.f, polynomial(4, angle))/divisor : 0;
                        }
                    }
                    light += component(xf_[base+3])*factor;
                }
            }
            v.color[k] = std::isfinite(light) ?
                unsigned(material*std::clamp(light, 0.f, 255.f)/255.f+.5f) : 0;
        }
        const bool ortho = xf_[0x1026] != 0;
        const float q = ortho ? 1.f : pos[2];
        v.cx = pos[0]*xf(0x1020) + q*xf(0x1021);
        v.cy = pos[1]*xf(0x1022) + q*xf(0x1023);
        v.cz = pos[2]*xf(0x1024) + xf(0x1025);
        v.cw = ortho ? 1.f : -pos[2];
        float u = 0, t = 0;
        if (textured) {
            const auto* st = attribute(idx, layout.texcoord, 4);
            if (!st) return false;
            u = read(st, kindST, vat >> 25);
            t = read(st+width(kindST), kindST, vat >> 25);
        }
        // TEV can use the mesh UVs for one stage and a normal map
        // lookup for another. Each XF generator owns its matrix and Q.
        for (unsigned g = 0; g < generators; ++g) {
            const unsigned config = xf_[0x1040+g];
            const unsigned source = (config >> 7) & 31;
            const unsigned index = (g == 0 && (cp_[0x50]&2) ? idx[cp_[0x50]&1] :
                g < 4 ? cp_[0x30] >> (6*(g+1)) : cp_[0x40] >> (6*(g-4))) & 63;
            auto& uv = v.uv[g];
            uv = {u,t,1};
            if (!config || (source > 1 && source != 5)) continue;
            // Texture generation starts from the vertex attribute. Using
            // the lighting normal here applies the model rotation twice.
            const float st[3] = {u,t,1};
            const auto* input = source == 0 ? object : source == 1 ? rawNormal : st;
            auto generate = [&](unsigned axis) {
                if (index == 60) return input[axis];
                const unsigned m = ((index+axis)&63)*4;
                return xf(m)*input[0] + xf(m+1)*input[1] +
                    xf(m+2)*((config & 4) ? input[2] : 1.f) + xf(m+3);
            };
            uv = {generate(0), generate(1), (config & 2) ? generate(2) : 1.f};
            if (xf_[0x1012] & 1) {
                const unsigned post = xf_[0x1050+g];
                if (post & 256) {
                    const float len = std::sqrt(uv.s*uv.s + uv.t*uv.t + uv.q*uv.q);
                    if (len > 0) { uv.s /= len; uv.t /= len; uv.q /= len; }
                }
                auto transform = [&](unsigned axis) {
                    const unsigned m = 0x500 + ((post+axis)&63)*4;
                    return xf(m)*uv.s + xf(m+1)*uv.t + xf(m+2)*uv.q + xf(m+3);
                };
                uv = {transform(0),transform(1),transform(2)};
            }
        }
        return true;
    };
    auto channel = [&](unsigned j, unsigned k) {
        return (tev_[2*j + (k == 1 || k == 2)] >> (k & 1 ? 12 : 0)) & 255;
    };
    const PixelWrite write{bp_[0x41], bp_[0x42], (bp_[0x43] & 7) == 1};
    const bool usesRaster = UsesRaster(bp_, stages);
    // Direct raster passthrough and additive highlights can avoid a
    // full register bank per fragment. Match both color and alpha ops.
    const bool passthrough = stages == 1 && bp_[0xC0] == 0x08AFFF &&
        bp_[0xC1] == 0x08BFF0 && SwapTable(bp_, 0) == 0xE4;
    const bool square = stages == 1 && bp_[0xC0] == 0x08F882 &&
        bp_[0xC1] == 0x08FFE0 && (order(0) & 64) && SwapTable(bp_, 0) == 0xE4;
    const bool additive = stages == 2 && bp_[0xC2] == 0x08F880 &&
        bp_[0xC3] == 0x08FF8A && (order(1) & 64);
    const bool texturedBase = additive && bp_[0xC0] == 0x08FFF8 &&
        bp_[0xC1] == 0x08FFC0 && (order(0) & 64) && SwapTable(bp_, 0) == 0xE4;
    const bool constantBase = additive && bp_[0xC0] == 0x08FFFE && bp_[0xC1] == 0x08FFE0;
    const unsigned highlightMap = square ? 0xE4 : SwapTable(bp_, bp_[0xC3] >> 2);
    Pixel base{};
    if (constantBase || square)
        base = Shade(bp_, konst_, tex, 1, false, [](unsigned) { return 0.f; }, channel, {});
    if (square)
        for (unsigned k = 0; k < 3; ++k) base[k] = channel(1,k);
    const unsigned zmode = bp_[0x40], cull = (bp_[0] >> 14) & 3;
    if (efb_.empty()) efb_.resize(Width*Height);
    if (depth_.empty()) depth_.resize(Width*Height, 0xFFFFFF);
    const int left = std::max(0, int((bp_[0x20] >> 12)&2047)-342);
    const int top = std::max(0, int(bp_[0x20]&2047)-342);
    const int right = std::min(int(Width), int((bp_[0x21] >> 12)&2047)-341);
    const int bottom = std::min(int(Height), int(bp_[0x21]&2047)-341);
    auto draw = [&](Texture* maps, const Vertex& a, const Vertex& b, const Vertex& c, int begin, int end) {
        if (!a.inv || !b.inv || !c.inv) return;
        // Use the same fixed-point endpoints in both directions. A pixel
        // center on a shared edge belongs to its top/left owner only.
        struct Edge {
            int64_t dx, dy, offset;
            int64_t at(int64_t x, int64_t y) const { return dx*y - dy*x + offset; }
            bool inclusive() const { return dy < 0 || (!dy && dx > 0); }
        };
        auto sub = [](float v) { return int64_t(std::lround(v*16)); };
        auto edge = [&](const Vertex& p, const Vertex& q) {
            const auto x = sub(p.x), y = sub(p.y), ex = sub(q.x), ey = sub(q.y);
            return Edge{ex-x, ey-y, x*ey-y*ex};
        };
        const auto ab = edge(a,b);
        const auto det = ab.at(sub(c.x),sub(c.y));
        if (!det || (cull & (det > 0 ? 2 : 1))) return;
        const auto U = det > 0 ? edge(c,a) : edge(a,c);
        const auto V = det > 0 ? ab : edge(b,a);
        const auto W = det > 0 ? edge(b,c) : edge(c,b);
        const float invArea = 1.f / float(std::abs(det));
        const int x0 = std::max(left, int(std::min({a.x,b.x,c.x})));
        const int x1 = std::min(right, int(std::ceil(std::max({a.x,b.x,c.x}))));
        const int y0 = std::max(begin, int(std::min({a.y,b.y,c.y})));
        const int y1 = std::min(end, int(std::ceil(std::max({a.y,b.y,c.y}))));
        if (x0 >= x1 || y0 >= y1) return;
        // Estimate the base-level footprint at the triangle centroid.
        // Different workers can be shading different triangles of a strip.
        for (unsigned i = 0; i < stages; ++i) {
            if (!(order(i) & 64)) continue;
            auto& map = maps[order(i) & 7];
            map.linear = (map.wrap & 16) != 0;
            if (map.linear == bool(map.wrap & 128)) continue;
            const unsigned g = (order(i) >> 3) & 7;
            const auto &A = a.uv[g], &B = b.uv[g], &C = c.uv[g];
            const float q = A.q + B.q + C.q;
            if (!q) continue;
            const float s = (A.s + B.s + C.s) / q, t = (A.t + B.t + C.t) / q;
            auto footprint = [&](float du, float dv, float dw) {
                const float dq = du*B.q + dv*C.q + dw*A.q;
                const float scale = 48.f*invArea/q;
                const float ds = (du*B.s + dv*C.s + dw*A.s - s*dq)*map.w*scale;
                const float dt = (du*B.t + dv*C.t + dw*A.t - t*dq)*map.h*scale;
                return ds*ds + dt*dt;
            };
            if (std::max(footprint(-U.dy,-V.dy,-W.dy), footprint(U.dx,V.dx,W.dx)) > 1.f)
                map.linear = (map.wrap & 128) != 0;
        }
        const bool constant = (!usesRaster || (a.color == b.color && b.color == c.color)) &&
            (passthrough || !generators);
        Pixel uniform{};
        if (constant) {
            uniform = Shade(bp_, konst_, maps, stages, true, [](unsigned) { return 0.f; }, channel, a.color);
            if (!AlphaPass(bp_[0xF3], uniform[3])) return;
        }
        // Intersect each scanline with the three integer half-planes.
        // Keep the top-left bias out of the barycentric weights. This
        // avoids walking empty pixels around long, narrow triangles.
        for (int y = y0; y < y1; ++y) {
            const int sy = y*16+8;
            int first = x0, last = x1;
            auto clip = [&](const Edge& e) {
                const int64_t start = e.at(first*16+8, sy) - !e.inclusive();
                const int64_t step = -16*e.dy;
                const int64_t finish = start + (last-first-1)*step;
                if (start < 0) {
                    if (finish < 0) return false;
                    first += int((-start-1)/step) + 1;
                } else if (finish < 0) {
                    last = first + int(start/(-step)) + 1;
                }
                return true;
            };
            if (!clip(U) || !clip(V) || !clip(W)) continue;
            for (int x = first; x < last; ++x) {
                const int sx = x*16+8;
                const auto eu = U.at(sx,sy), ev = V.at(sx,sy), ew = W.at(sx,sy);
                const float u = float(eu)*invArea, v = float(ev)*invArea, w = float(ew)*invArea;
                const unsigned offset = y*Width+x;
                // Preserve constant depth exactly, including the 24-bit far plane.
                const float z = a.z + u*(b.z-a.z) + v*(c.z-a.z);
                if (!(z >= 0 && z <= 16777215)) continue;
                const unsigned d = unsigned(z);
                auto& prior = depth_[offset];
                if ((zmode & 1) && !((zmode >> 1) & (d < prior ? 1 : d == prior ? 2 : 4))) continue;
                if (constant) {
                    if ((zmode & 17) == 17) prior = d;
                    auto& dst = efb_[offset];
                    dst = write((uniform[0]<<16) | (uniform[1]<<8) | uniform[2], uniform[3], dst);
                    continue;
                }
                auto coord = [&](unsigned axis) {
                    const unsigned g = axis/2;
                    const auto &A = a.uv[g], &B = b.uv[g], &C = c.uv[g];
                    const float q = w*A.q + u*B.q + v*C.q;
                    if (!q) return 0.f;
                    return (axis & 1 ? w*A.t+u*B.t+v*C.t : w*A.s+u*B.s+v*C.s)/q;
                };
                Pixel out{};
                if (passthrough) {
                    for (unsigned k = 0; k < 4; ++k)
                        out[k] = unsigned(w*a.color[k] + u*b.color[k] + v*c.color[k] + .5f);
                } else if (constantBase || texturedBase || square) {
                    auto sampleStage = [&](unsigned i) {
                        const unsigned axis = ((order(i) >> 3) & 7)*2;
                        return maps[order(i)&7].Sample(coord(axis), coord(axis+1));
                    };
                    out = texturedBase ? sampleStage(0) : base;
                    const auto sample = sampleStage(square ? 0 : 1);
                    for (unsigned k = 0; k < 3; ++k) {
                        const unsigned value = sample[(highlightMap >> (2*k)) & 3];
                        out[k] = std::min(255u, out[k] + (value*value+127)/255);
                    }
                } else {
                    Pixel color{};
                    if (usesRaster)
                        for (unsigned k = 0; k < 4; ++k)
                            color[k] = unsigned(w*a.color[k] + u*b.color[k] + v*c.color[k] + .5f);
                    out = Shade(bp_, konst_, maps, stages, true, coord, channel, color);
                }
                if (!AlphaPass(bp_[0xF3], out[3])) continue;
                if ((zmode & 17) == 17) prior = d;
                auto& dst = efb_[offset];
                dst = write((out[0]<<16) | (out[1]<<8) | out[2], out[3], dst);
            }
        }
    };
    auto project = [&](Vertex& v) {
        if (!(v.cw > 0)) return false;
        const float inv = 1.f / v.cw;
        v.x = v.cx*inv*xf(0x101A) + xf(0x101D)-342;
        v.y = v.cy*inv*xf(0x101B) + xf(0x101E)-342;
        v.z = v.cz*inv*xf(0x101C) + xf(0x101F);
        if (!(std::abs(v.x) < 32768 && std::abs(v.y) < 32768 && std::isfinite(v.z))) return false;
        v.inv = inv;
        for (unsigned g = 0; g < generators; ++g) {
            auto& uv = v.uv[g];
            uv.s *= inv; uv.t *= inv; uv.q *= inv;
        }
        return true;
    };
    // Clip before the perspective divide, retaining unweighted texture
    // coordinates. Clip to just outside the framebuffer so the scissor
    // and top-left rule still decide the final coverage of edge pixels.
    auto clipTriangle = [&](const Vertex& a, const Vertex& b, const Vertex& c, auto emit) {
        if (a.cw <= 0 && b.cw <= 0 && c.cw <= 0) return;
        Vertex buffers[2][8];
        auto* src = buffers[0];
        auto* dst = buffers[1];
        src[0] = a; src[1] = b; src[2] = c;
        // Visible endpoints already carry STQ/W from project(). Restore
        // STQ before clipping so project() applies the divide only once.
        for (int i = 0; i < 3; ++i) {
            if (!src[i].inv) continue;
            for (unsigned g = 0; g < generators; ++g) {
                auto& uv = src[i].uv[g];
                uv.s *= src[i].cw; uv.t *= src[i].cw; uv.q *= src[i].cw;
            }
        }
        int n = 3;
        for (int i = 0; i < n; ++i)
            if (!std::isfinite(src[i].cx) || !std::isfinite(src[i].cy) ||
                !std::isfinite(src[i].cz) || !std::isfinite(src[i].cw)) return;
        auto plane = [&](auto distance) {
            int size = 0;
            for (int i = 0; i < n; ++i) {
                const auto& p = src[i ? i-1 : n-1];
                const auto& q = src[i];
                const double dp = distance(p), dq = distance(q);
                if ((dp < 0 && dq > 0) || (dp > 0 && dq < 0)) {
                    // Always interpolate from the inside endpoint. Adjacent
                    // triangles traversing an edge in reverse must agree.
                    const auto& in = dp > 0 ? p : q;
                    const auto& out = dp > 0 ? q : p;
                    const double t = std::max(dp,dq) / std::abs(dp-dq);
                    Vertex cut{};
                    auto mix = [t](double x, double y) { return float(std::lerp(x,y,t)); };
                    cut.cx = mix(in.cx,out.cx); cut.cy = mix(in.cy,out.cy);
                    cut.cz = mix(in.cz,out.cz); cut.cw = mix(in.cw,out.cw);
                    for (unsigned g = 0; g < generators; ++g) {
                        const auto &iuv = in.uv[g], &ouv = out.uv[g];
                        cut.uv[g] = {mix(iuv.s,ouv.s), mix(iuv.t,ouv.t), mix(iuv.q,ouv.q)};
                    }
                    for (unsigned k = 0; k < 4; ++k)
                        cut.color[k] = uint8_t(mix(in.color[k],out.color[k]) + .5f);
                    dst[size++] = cut;
                }
                if (dq >= 0) dst[size++] = q;
            }
            n = size;
            std::swap(src,dst);
        };
        const double sx = xf(0x101A), sy = xf(0x101B);
        const double ox = xf(0x101D)-342, oy = xf(0x101E)-342;
        plane([&](const Vertex& v) { return sx*v.cx + (ox+1)*v.cw; });
        plane([&](const Vertex& v) { return -sx*v.cx + (Width+1-ox)*v.cw; });
        plane([&](const Vertex& v) { return sy*v.cy + (oy+1)*v.cw; });
        plane([&](const Vertex& v) { return -sy*v.cy + (Height+1-oy)*v.cw; });
        for (int i = 0; i < n; ++i)
            if (!project(src[i])) return;
        for (int i = 2; i < n; ++i) emit(src[0], src[i-1], src[i]);
    };
    // Transform once. Each worker processes a disjoint band of rows in
    // primitive order so blending and depth comparisons stay deterministic.
    std::vector<Vertex> verts(count);
    int y0 = bottom, y1 = top, x0 = right, x1 = left;
    for (unsigned i = 0; i < count; ++i) {
        auto& v = verts[i];
        if (!vertex(indices+i*stride, v)) return false;
        if (!project(v)) {
            // The new intersection points can extend past all visible vertices.
            x0 = left; x1 = right; y0 = top; y1 = bottom;
            continue;
        }
        x0 = std::min(x0, int(v.x));
        x1 = std::max(x1, int(std::ceil(v.x)));
        y0 = std::min(y0, int(v.y));
        y1 = std::max(y1, int(std::ceil(v.y)));
    }
    y0 = std::max(top, y0);
    y1 = std::min(bottom, y1);
    if (y0 >= y1) return true;
    auto raster = [&](int begin, int end) {
        Texture maps[8];
        std::copy_n(tex, 8, maps);
        auto emit = [&](const Vertex& a, const Vertex& b, const Vertex& c) {
            draw(maps, a, b, c, begin, end);
        };
        auto triangle = [&](const Vertex& a, const Vertex& b, const Vertex& c) {
            if (a.inv && b.inv && c.inv) emit(a,b,c);
            else clipTriangle(a,b,c,emit);
        };
        const unsigned primitive = opcode & 0xF8;
        if (primitive == 0x80) {
            for (unsigned i = 0; i+3 < count; i += 4) {
                triangle(verts[i], verts[i+1], verts[i+2]);
                triangle(verts[i], verts[i+2], verts[i+3]);
            }
        } else for (unsigned i = 2; i < count; i += primitive == 0x90 ? 3 : 1) {
            if (primitive == 0xA0) triangle(verts[0], verts[i-1], verts[i]);
            else if (primitive == 0x98 && (i & 1)) triangle(verts[i-1], verts[i-2], verts[i]);
            else triangle(verts[i-2], verts[i-1], verts[i]);
        }
    };
    if ((y1-y0)*(std::min(right,x1)-std::max(left,x0)) >= 16000) {
        if (!workers_) workers_ = std::make_unique<RasterWorkers>();
        workers_->Run(y0, y1, raster);
    } else raster(y0, y1);
    return true;
}

// Fixed-function path for orthographic rectangles. Position-only quads
// take the material color. Intensity textures interpolate two TEV colors
// and modulate the result with the vertex color in a second stage.
bool WiiGx::FillQuad(Bus& bus, unsigned format, const uint8_t* vertices) {
    if (cp_[0x60] == 2 && cp_[0x50] == 0x200) {
        // Expand one indexed ST array into the direct form for interpolation.
        const unsigned st = (cp_[0x70+format] >> 21) & 15;
        if (st != 1 && st != 5 && st != 7 && st != 9) return false;
        const unsigned n = st == 1 ? 2 : st == 9 ? 8 : 4;
        const unsigned pos = VertexStride(format)-1;
        uint8_t expanded[4*20];
        for (unsigned i = 0; i < 4; ++i) {
            const auto* src = vertices + i*(pos+1);
            const auto* uv = bus.GetPhysPtr((cp_[0xA4]&0x3FFFFFFF) + src[pos]*(cp_[0xB4]&255), n);
            if (!uv) return false;
            std::memcpy(expanded+i*(pos+n), src, pos);
            std::memcpy(expanded+i*(pos+n)+pos, uv, n);
        }
        cp_[0x60] = 1;
        const bool ok = FillQuad(bus, format, expanded);
        cp_[0x60] = 2;
        return ok;
    }
    if (cp_[0x60] && cp_[0x60] != 1 && cp_[0x60] != 5 && cp_[0x60] != 0x15) return false;
    const bool textured = cp_[0x60] != 0;
    const bool color = cp_[0x50] == 0x2200;
    const unsigned stride = VertexStride(format);
    const bool ortho = xf_[0x1026] != 0;
    const unsigned vat = cp_[0x70 + format];
    Texture tex[8]{};
    const unsigned stFormat = (vat >> 21) & 15;
    const bool fixedST = cp_[0x60] == 1 && (stFormat & 1) && stFormat < 9;
    const unsigned colorOffset = (vat & 1) ? 12 : 8;
    const unsigned stages = 1 + ((bp_[0] >> 10) & 15);
    const bool flat = !textured && color && (vat & 14) == 8 && ((vat >> 14) & 7) == 5;
    const unsigned sets = !textured ? 0 : cp_[0x60] == 0x15 ? 3 : cp_[0x60] == 5 ? 2 : 1;
    const bool simple = textured && SwapTable(bp_, 0) == 0xE4 && (bp_[0x28] & 0x7F) == 0x40 && bp_[0xC0] == 0x08248F && bp_[0xC1] == 0x082A70 &&
        ((!color && stages == 1) || (color && stages == 2 &&
          bp_[0xC2] == 0x08F0AF && bp_[0xC3] == 0x08E2F0));
    auto order = [&](unsigned i) { return bp_[0x28 + i/2] >> (12 * (i & 1)); };
    if (textured) {
        if ((!color && cp_[0x50] != 0x200) || (color && ((vat >> 14) & 7) != 5) ||
            ((vat & 14) != 8 || (!fixedST && stFormat != 9))) return false;
        for (unsigned i = 0; i < stages; ++i) {
            if (!simple && !(order(i) & 64)) continue;
            const unsigned j = simple ? 0 : order(i) & 7;
            if (!tex[j].data && !tex[j].Init(bus, bp_, j, palette_)) return false;
        }
    } else if (!flat && (cp_[0x50] != 0x200 || (vat & 14) != 8)) return false;
    const PixelWrite write{bp_[0x41], bp_[0x42], (bp_[0x43] & 7) == 1};
    const unsigned test = bp_[0xF3];
    const bool always = (test & 0xBF0000) == 0x3F0000;
    const unsigned matrix = (cp_[0x30] & 63) * 4;
    int xy[4][2];
    for (int i = 0; i < 4; ++i) {
        const auto* v = vertices + stride * i;
        auto transform = [&](unsigned axis) {
            const auto* row = xf_.data() + matrix + 4 * axis;
            float pos = Float(row[3]);
            for (unsigned j = 0; j < ((vat & 1) ? 3 : 2); ++j) pos += Float(row[j]) * Float(Word(v + 4*j));
            return pos;
        };
        const float z = ortho ? 1.f : transform(2);
        if (!ortho && !(z < 0)) return true;
        for (unsigned axis = 0; axis < 2; ++axis) {
            const float clip = (transform(axis) * Float(xf_[0x1020 + 2*axis]) +
                                z * Float(xf_[0x1021 + 2*axis])) / (ortho ? 1.f : -z);
            const float screen = clip * Float(xf_[0x101A + axis]) + Float(xf_[0x101D + axis]) - 342;
            // Layout engines park hidden widgets far outside the viewport.
            // Saturate before integer conversion. The scissor below rejects
            // off-screen rectangles without interrupting the command stream.
            if (!std::isfinite(screen)) return true;
            xy[i][axis] = int(std::lround(std::clamp(screen, -16777216.f, 16777216.f)));
        }
    }
    const float ux = xy[1][0] - xy[0][0], uy = xy[1][1] - xy[0][1];
    const float vx = xy[3][0] - xy[0][0], vy = xy[3][1] - xy[0][1];
    const float det = ux * vy - uy * vx;
    if (!det) return true;

    int x0 = Width, y0 = Height, x1 = 0, y1 = 0;
    for (const auto& pt : xy) {
        x0 = std::min(x0, pt[0]);
        x1 = std::max(x1, pt[0]);
        y0 = std::min(y0, pt[1]);
        y1 = std::max(y1, pt[1]);
    }
    x0 = std::max({0, x0, int((bp_[0x20] >> 12) & 2047) - 342});
    y0 = std::max({0, y0, int(bp_[0x20] & 2047) - 342});
    x1 = std::min({int(Width), x1, int((bp_[0x21] >> 12) & 2047) - 341});
    y1 = std::min({int(Height), y1, int(bp_[0x21] & 2047) - 341});
    if (efb_.empty()) efb_.resize(Width * Height);
    if (x0 >= x1 || y0 >= y1 || !(bp_[0x41] & (write.hasAlpha ? 24 : 8))) return true;
    auto channel = [&](int reg, int k) {
        return (tev_[reg * 2 + (k == 1 || k == 2)] >> (k & 1 ? 12 : 0)) & 255;
    };
    const bool vertexColor = color && UsesRaster(bp_, stages);
    bool gradient = false;
    if (vertexColor)
        for (unsigned i = 1; i < 4; ++i)
            gradient |= Word(vertices + colorOffset) != Word(vertices + i*stride + colorOffset);
    const bool rectangle = !uy && !vx && xy[2][0] == xy[1][0] && xy[2][1] == xy[3][1];
    // A transformed layer can cover the scissor even when none of its
    // edges is horizontal. A linear coordinate attains its extrema at
    // corners, so test the four outer pixel centers before caching.
    bool covered = rectangle;
    if (!rectangle && (x1-x0)*(y1-y0) >= 1024) {
        covered = true;
        for (int y : {y0, y1-1}) for (int x : {x0, x1-1}) {
            const float dx = x + 0.5f - xy[0][0], dy = y + 0.5f - xy[0][1];
            const float u = (dx*vy - dy*vx)/det, v = (dy*ux - dx*uy)/det;
            covered &= u >= 0 && u < 1 && v >= 0 && v < 1;
        }
    }
    // A solid overlay has no varying TEV inputs. Evaluate both color
    // and alpha once, even if they come from different registers.
    if (covered && !textured && !gradient) {
        const unsigned rgba = color ? Word(vertices + colorOffset) : xf_[0x100C];
        const Pixel raster{rgba >> 24, (rgba >> 16) & 255, (rgba >> 8) & 255, rgba & 255};
        const Pixel out = Shade(bp_, konst_, tex, stages, false,
                                [](unsigned) { return 0.f; }, channel, raster);
        const unsigned alpha = out[3];
        if (!always && !AlphaPass(test, alpha)) return true;
        const unsigned rgb = (out[0] << 16) | (out[1] << 8) | out[2];
        const bool standard = !write.hasAlpha && (write.mode & 0xFE9) == 0x4A9;
        if ((write.mode & 0xFE9) == 0x4A9 && !alpha &&
            !(write.hasAlpha && (write.mode & 16) && (write.constant & 256))) return true;
        for (int y = y0; y < y1; ++y) {
            auto* row = efb_.data() + y * Width;
            if (standard) {
                for (int x = x0; x < x1; ++x) row[x] = Blend(rgb, row[x], alpha);
            } else {
                for (int x = x0; x < x1; ++x) row[x] = write(rgb, alpha, row[x]);
            }
        }
        return true;
    }
    // Invert the two screen-space edges to interpolate a transformed rectangle.
    struct Gradient { float start, du, dv; };
    Gradient st[6];
    for (unsigned axis = 0; axis < sets * 2; ++axis) {
        auto read = [&](unsigned i) {
            const auto* end = vertices + stride * (i + 1);
            if (!fixedST) return Float(Word(end - stride + colorOffset + (color ? 4 : 0) + axis * 4));
            const auto* p = end - (stFormat < 5 ? 2-axis : 4-2*axis);
            int value = stFormat < 5 ? p[0] : (p[0] << 8) | p[1];
            if (stFormat == 3) value = int8_t(value);
            if (stFormat == 7) value = int16_t(value);
            return float(value) / float(1u << ((vat >> 25) & 31));
        };
        const float origin = read(0);
        st[axis] = {origin, read(1) - origin, read(3) - origin};
    }
    // Multiple texgens can transform the same ST input, e.g. a color
    // texture and its separate alpha mask. Matrix index 60 is identity.
    Gradient generated[16]{};
    for (unsigned i = 0; i < 8; ++i) {
        const unsigned row = (xf_[0x1040+i] >> 7) & 31;
        const unsigned src = row >= 5 && row < 13 ? row - 5 : i;
        if (src >= sets) continue;
        const unsigned matrixIndex = ((i < 4 ? cp_[0x30] : cp_[0x40]) >>
                                      (i < 4 ? 6*(i+1) : 6*(i-4))) & 63;
        for (unsigned axis = 0; axis < 2; ++axis) {
            auto& g = generated[2*i+axis];
            if (matrixIndex == 60 || !xf_[0x1040+i]) {
                g = st[2*src+axis];
                continue;
            }
            const auto* r = xf_.data() + 4*(matrixIndex + axis);
            const auto& a = st[2*src];
            const auto& b = st[2*src+1];
            const float s = Float(r[0]), t = Float(r[1]);
            g = {s*a.start + t*b.start + Float(r[3]), s*a.du + t*b.du, s*a.dv + t*b.dv};
        }
    }
    // Select the base-level filter from the affine screen-space derivatives.
    for (unsigned i = 0; i < stages; ++i) {
        if (!simple && !(order(i) & 64)) continue;
        auto& texture = tex[simple ? 0 : order(i) & 7];
        const unsigned uv = simple ? 0 : (order(i) >> 3) & 7;
        const auto& s = generated[2*uv];
        const auto& t = generated[2*uv+1];
        auto footprint = [&](float a, float b) {
            const float ds = (a*s.du + b*s.dv)*texture.w/det;
            const float dt = (a*t.du + b*t.dv)*texture.h/det;
            return ds*ds + dt*dt;
        };
        const bool minify = std::max(footprint(vy,-uy),footprint(-vx,ux)) > 1.f;
        texture.linear = (texture.wrap & (minify ? 128 : 16)) != 0;
        if (simple) break;
    }
    // Cache the first stage of uniformly tinted sprites. Their second
    // stage can change every frame during a fade, even for static artwork.
    const bool tint = simple && color && !gradient;
    const unsigned rgba = tint ? Word(vertices + colorOffset) : 0xFFFFFFFF;
    const bool standardBlend = (write.mode & 0xFE9) == 0x4A9;
    // Alpha-zero modulation cannot affect either plane under source
    // alpha blending unless the PE forces a destination alpha.
    if (!(rgba & 255) && standardBlend &&
        !(write.hasAlpha && (write.mode & 16) && (write.constant & 256))) return true;
    auto applyTint = [rgba](uint32_t c) {
        if ((rgba >> 8) == 0xFFFFFF)
            return (c & 0xFFFFFF) | ((((c >> 24) * (rgba & 255) + 127) / 255) << 24);
        unsigned result = 0;
        for (unsigned k = 0; k < 4; ++k) {
            const unsigned shift = (16 - 8*k) & 31;
            const unsigned scale = (rgba >> (24-8*k)) & 255;
            result |= ((((c >> shift) & 255) * scale + 127) / 255) << shift;
        }
        return result;
    };
    // Reuse only fully covered rectangles. Include every input to the
    // fragment calculation, including the current texture and palette bytes.
    // Blend with the live destination on every hit, even for static artwork.
    const int area = (x1-x0)*(y1-y0);
    uint32_t* cacheOut = nullptr;
    if (area >= 1024 && covered) {
        size_t bytes = 0;
        for (const auto& t : tex) bytes += t.length + t.lutBytes;
        if (bytes <= 2*1024*1024) {
            std::vector<uint8_t> key;
            key.reserve(1024);
            auto append = [&](const void* p, size_t n) {
                const auto* first = static_cast<const uint8_t*>(p);
                key.insert(key.end(), first, first+n);
            };
            // Translation leaves interpolants unchanged. Key the clipped
            // origin relative to vertex zero and retain both signed edges.
            const int bounds[] = {x0-xy[0][0], y0-xy[0][1], x1-x0, y1-y0,
                                  int(ux), int(uy), int(vx), int(vy), int(sets), int(simple), int(color),
                                  int(colorOffset), int(tint)};
            append(bounds, sizeof bounds);
            append(generated, sizeof generated);
            if (vertexColor && !tint)
                for (unsigned i = 0; i < 4; ++i) append(vertices + i*stride + colorOffset, 4);
            if (!color) append(&xf_[0x100C], 4);
            append(bp_.data(), 4);
            for (unsigned i = 0; i < 8; ++i) {
                if (!tex[i].data) continue;
                // The byte comparison below covers relocated identical images.
                append(&i, sizeof i);
                append(&bp_[0x80+TextureSlot(i)], 4);
                append(&bp_[0x88+TextureSlot(i)], 4);
                append(&tex[i].lutFormat, sizeof tex[i].lutFormat);
                append(&tex[i].linear, sizeof tex[i].linear);
            }
            if (simple) {
                append(tev_.data()+2, 4*4);
            } else {
                for (unsigned i = 0; i < stages; ++i) {
                    const unsigned route = order(i) & 0xFFF;
                    append(&route, sizeof route);
                }
                append(bp_.data()+0xC0, stages*8);
                append(bp_.data()+0xF6, 8*4);
                append(tev_.data(), sizeof tev_);
                append(konst_.data(), sizeof konst_);
            }
            for (auto it = layers_.begin(); it != layers_.end(); ++it) {
                if (it->key != key || it->textures.size() != bytes) continue;
                size_t offset = 0;
                bool same = true;
                for (const auto& t : tex) {
                    if (!t.data) continue;
                    if (std::memcmp(it->textures.data()+offset, t.data, t.length) ||
                        (t.lut && std::memcmp(it->textures.data()+offset+t.length, t.lut, t.lutBytes))) {
                        same = false;
                        break;
                    }
                    offset += t.length + t.lutBytes;
                }
                if (!same) continue;
                layers_.splice(layers_.begin(), layers_, it);
                const uint32_t* src = it->pixels.data();
                // Keep the common RGB path independent of the general blend
                // equation so the compiler can vectorize consecutive pixels.
                // Rows are independent: a large layer is blended by all workers.
                auto replay = [&](const auto& rows) {
                    if (area >= 32768 && y1-y0 >= 16) {
                        if (!workers_) workers_ = std::make_unique<RasterWorkers>();
                        workers_->Run(y0, y1, rows);
                    } else rows(y0, y1);
                };
                if (rgba == 0xFFFFFFFF && !write.hasAlpha && standardBlend && always) {
                    replay([&](int begin, int end) {
                        auto* pixel = src + (begin-y0)*(x1-x0);
                        for (int y = begin; y < end; ++y) {
                            auto* row = efb_.data() + y*Width;
                            for (int x = x0; x < x1; ++x) {
                                const unsigned c = *pixel++;
                                row[x] = Blend(c & 0xFFFFFF, row[x], c >> 24);
                            }
                        }
                    });
                    return true;
                }
                if (write.hasAlpha && (write.mode & 16) && !(write.constant & 256) &&
                    standardBlend && always && (rgba >> 8) == 0xFFFFFF) {
                    const unsigned opacity = rgba & 255;
                    replay([&](int begin, int end) {
                        auto* pixel = src + (begin-y0)*(x1-x0);
                        for (int y = begin; y < end; ++y) {
                            auto* row = efb_.data() + y*Width;
                            for (int x = x0; x < x1; ++x) {
                                const auto c = *pixel++;
                                row[x] = BlendRgba(opacity == 255 ? c : applyTint(c), row[x]);
                            }
                        }
                    });
                    return true;
                }
                auto composite = [&](int begin, int end) {
                    auto* pixel = src + (begin-y0)*(x1-x0);
                    for (int y = begin; y < end; ++y) {
                        auto* row = efb_.data() + y*Width;
                        for (int x = x0; x < x1; ++x) {
                            unsigned c = *pixel++;
                            if (rgba != 0xFFFFFFFF) c = applyTint(c);
                            if (!always && !AlphaPass(test, c >> 24)) continue;
                            row[x] = write(c & 0xFFFFFF, c >> 24, row[x]);
                        }
                    }
                };
                replay(composite);
                return true;
            }
            while (!layers_.empty() && (layers_.size() >= 384 ||
                   layerBytes_ + bytes + 4*area + key.size() > 64*1024*1024)) {
                layerBytes_ -= layers_.back().Bytes();
                layers_.pop_back();
            }
            auto& entry = layers_.emplace_front();
            entry.key = std::move(key);
            entry.textures.reserve(bytes);
            for (const auto& t : tex) {
                if (!t.data) continue;
                entry.textures.insert(entry.textures.end(), t.data, t.data+t.length);
                if (t.lut) entry.textures.insert(entry.textures.end(), t.lut, t.lut+t.lutBytes);
            }
            entry.pixels.resize(area);
            cacheOut = entry.pixels.data();
            layerBytes_ += entry.Bytes();
        }
    }
    // Scaling and rotating a layer defeats the screen-space cache.
    // Decode its tiles once for the four reads per bilinear sample.
    // Keep at least one slot per unit so no pointer expires during a draw.
    if (area >= 1024) for (unsigned i = 0; i < 8; ++i) {
        auto& t = tex[i];
        if (!t.data || !t.linear || (area < 12288 && t.w*t.h > 16384)) continue;
        const auto image = bp_[0x88+TextureSlot(i)];
        for (auto it = images_.begin(); it != images_.end(); ++it) {
            if (it->image != image || it->paletteFormat != t.lutFormat ||
                std::memcmp(it->bytes.data(), t.data, t.length) ||
                (t.lut && std::memcmp(it->bytes.data()+t.length, t.lut, t.lutBytes))) continue;
            images_.splice(images_.begin(), images_, it);
            t.decoded = it->pixels.data();
            break;
        }
        if (t.decoded) continue;
        // Small animated sprites should not evict a full-screen atlas
        // on every frame. Bound storage and retain the last eight units.
        size_t bytes = t.length + t.lutBytes + 4*t.w*t.h;
        for (const auto& image : images_) bytes += image.bytes.size() + 4*image.pixels.size();
        while (images_.size() >= 8 && (images_.size() >= 64 || bytes > 16*1024*1024)) {
            bytes -= images_.back().bytes.size() + 4*images_.back().pixels.size();
            images_.pop_back();
        }
        auto& entry = images_.emplace_front();
        entry.image = image;
        entry.paletteFormat = t.lutFormat;
        entry.bytes.assign(t.data, t.data+t.length);
        if (t.lut) entry.bytes.insert(entry.bytes.end(), t.lut, t.lut+t.lutBytes);
        entry.pixels.resize(t.w*t.h);
        auto decode = [&](unsigned first, unsigned last) {
            for (unsigned y = first; y < last; ++y) for (unsigned x = 0; x < t.w; ++x) {
                const auto pixel = t.Texel(x,y);
                for (unsigned k = 0; k < 4; ++k) entry.pixels[y*t.w+x][k] = uint8_t(pixel[k]);
            }
        };
        if (workers_ && t.w*t.h >= 65536) workers_->Run(0, t.h, decode);
        else decode(0, t.h);
        t.decoded = entry.pixels.data();
    }
    // One-stage TEV multiply is common during full-screen fades. Its
    // inputs are just the raster color and one constant register.
    unsigned modulate = 0;
    if (flat && stages == 1 && SwapTable(bp_, 0) == 0xE4) {
        for (unsigned j = 1; j <= 3; ++j) {
            if (bp_[0xC0] == (0x08F0AF | (j << 9)) &&
                bp_[0xC1] == (0x08E2F0 | (j << 10))) modulate = j;
        }
    }
    // Common TEV equations use a texture as a weight between two
    // registers. Alpha can be constant, interpolated, or supplied by
    // a second texture. Match the entire operation before specializing.
    const bool identity = textured && SwapTable(bp_, 0) == 0xE4 && (order(0) & 64);
    const bool interpolate = identity && bp_[0xC0] == 0x08248F && bp_[0xC1] == 0x08FFA0;
    const bool single = interpolate && stages == 1;
    const bool additive = interpolate && stages == 3 && (order(1) & 64) && (order(2) & 64) &&
        bp_[0xC2] == 0x08F680 && bp_[0xC3] == 0x08FF80 &&
        bp_[0xC4] == 0x08FE80 && bp_[0xC5] == 0x08FF80;
    const bool masked = identity && stages == 2 && (order(1) & 64) &&
        bp_[0xC0] == 0x08FFFF && bp_[0xC1] == 0x08FFC0 &&
        bp_[0xC2] == 0x08248F && bp_[0xC3] == 0x08FF80;
    const bool alphaMask = identity && stages == 1 && bp_[0xC0] == 0x00FFF4 && bp_[0xC1] == 0x002A70;
    const bool crossfade = identity && stages == 2 && (order(1) & 64) &&
        bp_[0xC0] == 0xC0F8CF && bp_[0xC1] == 0x002A70 &&
        bp_[0xC2] == 0x0868EF && bp_[0xC3] == 0x08E2F0;
    const bool multiply = identity && stages == 1 && bp_[0xC0] == 0x08F28F && bp_[0xC1] == 0x08E670;
    const bool reverseAdd = identity && stages == 2 && (order(1) & 64) &&
        bp_[0xC0] == 0x08428F && bp_[0xC1] == 0x08BFF0 &&
        bp_[0xC2] == 0x08F680 && bp_[0xC3] == 0x08BFF0;
    // A comparison and two selects compute the absolute difference
    // from a constant. The next stages square its complement and use
    // that weight to mix another constant with the final sample.
    const bool difference = identity && stages == 6 && (order(5) & 64) &&
        (order(0) & 127) == (order(1) & 127) && (order(0) & 127) == (order(2) & 127) &&
        ((bp_[0xF6] >> 4) & 31) == ((bp_[0xF6] >> 14) & 31) &&
        ((bp_[0xF6] >> 4) & 31) == ((bp_[0xF7] >> 4) & 31) &&
        bp_[0xC0] == 0xB38ECF && bp_[0xC1] == 0x002A70 &&
        bp_[0xC2] == 0xC8E84F && bp_[0xC3] == 0x081FF0 &&
        bp_[0xC4] == 0x888E4F && bp_[0xC5] == 0x081FF0 &&
        bp_[0xC6] == 0x88CF64 && bp_[0xC7] == 0x081FF0 &&
        bp_[0xC8] == 0x9AF44F && bp_[0xC9] == 0x081FF0 &&
        bp_[0xCA] == 0x08E84F && bp_[0xCB] == 0x081FF0;
    const bool weighted = single || additive || masked || alphaMask || crossfade ||
                          multiply || reverseAdd || difference;
    Pixel low{}, high{}, add{}, konst{};
    if (weighted) {
        for (unsigned k = 0; k < 4; ++k) {
            low[k] = channel(1,k);
            high[k] = channel(2,k);
            add[k] = difference ? TevConstant(konst_, (bp_[0xF8] >> 14) & 31, k) : channel(3,k);
            const unsigned sel = crossfade ? bp_[0xF6] >> 14 : bp_[0xF7] >> 4;
            konst[k] = TevConstant(konst_, sel & 31, k);
        }
    }
    // For axis-aligned sprites without a texture rotation, each column
    // has one horizontal sample footprint and each row one vertical one.
    // Keep the same edge and weight rounding as the general path.
    struct Footprint {
        bool ready;
        std::array<Texture::Pair, Width> columns;
        std::array<Texture::Pair, Height> rows;
    };
    Footprint footprint[3];
    const unsigned footprints = simple ? 1 : difference ? 2 : weighted ? stages : 0;
    auto sampleRoute = [&](unsigned i) { return order(difference && i == 1 ? 5 : i); };
    for (unsigned i = 0; i < footprints; ++i) {
        const unsigned route = sampleRoute(i), uv = (route >> 3) & 7;
        const auto& texture = tex[route & 7];
        const auto& s = generated[2*uv];
        const auto& t = generated[2*uv+1];
        auto& f = footprint[i];
        f.ready = rectangle && texture.linear && area >= 1024 && s.dv == 0 && t.du == 0;
        if (!f.ready) continue;
        for (int x = x0; x < x1; ++x) {
            const float u = (x + 0.5f - xy[0][0])*vy/det;
            f.columns[x] = Texture::Neighbors(s.start + u*s.du, texture.w, texture.wrap);
        }
        for (int y = y0; y < y1; ++y) {
            const float v = (y + 0.5f - xy[0][1])*ux/det;
            f.rows[y] = Texture::Neighbors(t.start + v*t.dv, texture.h, texture.wrap >> 2);
        }
    }
    // Interpolation from transparent black to opaque white reproduces
    // the texture exactly. Resolve the register pair once per primitive.
    bool directSample = simple;
    for (unsigned k = 0; k < 4 && directSample; ++k)
        directSample = channel(1,k) == 0 && channel(2,k) == 255;
    auto drawRows = [&](int begin, int end) {
        for (int y = begin; y < end; ++y) {
            for (int x = x0; x < x1; ++x) {
                const float dx = x + 0.5f - xy[0][0], dy = y + 0.5f - xy[0][1];
                const float u = (dx * vy - dy * vx) / det, v = (dy * ux - dx * uy) / det;
                if (!covered && (u < 0 || u >= 1 || v < 0 || v >= 1)) continue;
                auto coord = [&](unsigned axis) {
                    const auto& g = generated[axis];
                    return g.start + u * g.du + v * g.dv;
                };
                auto sampleStage = [&](unsigned i) {
                    const auto route = sampleRoute(i), uv = (route >> 3) & 7;
                    const auto& texture = tex[route & 7];
                    const auto& f = footprint[i];
                    return f.ready ? texture.Filter(f.columns[x], f.rows[y])
                                   : texture.Sample(coord(2*uv), coord(2*uv+1));
                };
                Pixel raster{255,255,255,255};
                if (!color && !textured) {
                    for (unsigned k = 0; k < 4; ++k)
                        raster[k] = (xf_[0x100C] >> (24-8*k)) & 255;
                }
                if (vertexColor) {
                    for (unsigned k = 0; k < 4; ++k) {
                        const auto* c = vertices + colorOffset + k;
                        raster[k] = *c;
                        if (gradient) {
                            // GX quads split along diagonal 0-2.
                            const float value = u >= v
                                ? (1-u)*c[0] + (u-v)*c[stride] + v*c[2*stride]
                                : (1-v)*c[0] + (v-u)*c[3*stride] + u*c[2*stride];
                            raster[k] = unsigned(value + 0.5f);
                        }
                    }
                }
                Pixel out{};
                if (modulate) {
                    for (unsigned k = 0; k < 4; ++k)
                        out[k] = (channel(modulate, k) * raster[k] + 127) / 255;
                } else if (weighted) {
                    const auto first = sampleStage(0);
                    const auto weights = masked ? sampleStage(1) : first;
                    out = high;
                    if (multiply) {
                        for (unsigned k = 0; k < 4; ++k)
                            out[k] = (low[k]*first[k]+127)/255;
                    } else if (alphaMask || crossfade || difference) {
                        out[3] = (low[3]*(255-first[3]) + high[3]*first[3] + 127)/255;
                        if (difference) {
                            const auto second = sampleStage(1);
                            for (unsigned k = 0; k < 3; ++k) {
                                const int c = 255 - std::abs(int(first[k])-int(konst[k]));
                                const unsigned w = std::clamp(2*((c*c+127)/255-128), 0, 255);
                                out[k] = (add[k]*(255-w) + second[k]*w + 127)/255;
                            }
                        } else if (crossfade) {
                            const auto second = sampleStage(1);
                            for (unsigned k = 0; k < 3; ++k)
                                out[k] = (first[k]*(255-konst[k]) + second[k]*konst[k] + 127)/255;
                            out[3] = (out[3]*raster[3] + 127)/255;
                        }
                    } else {
                        for (unsigned k = 0; k < 3; ++k)
                            out[k] = (low[k]*(255-weights[k]) + high[k]*weights[k] + 127)/255;
                        if (masked) out[3] = first[3];
                        if (reverseAdd) {
                            const auto second = sampleStage(1);
                            out[3] = raster[3];
                            for (unsigned k = 0; k < 3; ++k)
                                out[k] = std::min(255u, (high[k]*(255-first[k]) + low[k]*first[k]+127)/255 +
                                                        (add[k]*second[k]+127)/255);
                        } else if (additive) {
                            const auto second = sampleStage(1), third = sampleStage(2);
                            for (unsigned k = 0; k < 3; ++k)
                                out[k] = std::min(255u, out[k] + (add[k]*second[k]+127)/255 +
                                                         (konst[k]*third[k]+127)/255);
                        }
                    }
                } else if (simple) {
                    const auto sample = sampleStage(0);
                    for (unsigned k = 0; k < 4; ++k) {
                        const unsigned c = directSample ? sample[k] : (channel(1,k) * (255-sample[k]) + channel(2,k) * sample[k] + 127) / 255;
                        out[k] = gradient ? (c * raster[k] + 127) / 255 : c;
                    }
                } else {
                    out = Shade(bp_, konst_, tex, stages, sets, coord, channel, raster);
                }
                auto& dst = efb_[y * Width + x];
                const unsigned rgb = (out[0] << 16) | (out[1] << 8) | out[2];
                if (cacheOut) cacheOut[(y-y0)*(x1-x0) + (x-x0)] = rgb | (out[3] << 24);
                if (rgba != 0xFFFFFFFF) {
                    const unsigned c = applyTint(rgb | (out[3] << 24));
                    if (always || AlphaPass(test, c >> 24)) dst = write(c & 0xFFFFFF, c >> 24, dst);
                } else if (always || AlphaPass(test, out[3])) {
                    dst = write(rgb, out[3], dst);
                }
            }
        }
    };
    if (area >= 12288 && y1-y0 >= 16) {
        if (!workers_) workers_ = std::make_unique<RasterWorkers>();
        workers_->Run(y0, y1, drawRows);
    } else drawRows(y0, y1);
    return true;
}

void WiiGx::Copy(Bus& bus, uint32_t control) {
    const unsigned left = bp_[0x49] & 1023, top = (bp_[0x49] >> 10) & 1023;
    const unsigned width = 1 + (bp_[0x4A] & 1023), height = 1 + ((bp_[0x4A] >> 10) & 1023);
    if (left + width > Width || top + height > Height) return;
    if (efb_.empty()) efb_.resize(Width * Height);
    const unsigned stride = (bp_[0x4D] & 1023) * 32;
    const uint32_t clear = ((bp_[0x4F] & 65535) << 16) | (bp_[0x50] & 0xFFFF);
    uint8_t* dst = nullptr;
    if ((control & 0x4000) && stride >= width * 2 && !(width & 1))
        dst = bus.GetPhysPtr((bp_[0x4B] & 0xFFFFFF) << 5, stride * (height - 1) + width * 2);
    // A texture copy stores complete 4x4 tiles, not linear XFB rows.
    // RGBA8 uses two planes within each tile. RGB5A3 switches encoding
    // according to each individual pixel's opacity.
    const unsigned fmt = ((control >> 4) & 7) | (control & 8);
    if (!(control & 0x4000) && fmt >= 4 && fmt <= 6) {
        const unsigned scale = (control & 512) ? 2 : 1;
        const unsigned tiles = (width/scale + 3)/4, rows = (height/scale + 3)/4;
        const unsigned bytes = fmt == 6 ? 64 : 32;
        auto* image = tiles && rows && stride >= tiles*bytes ?
            bus.GetPhysPtr(bp_[0x4B] << 5, (rows-1)*stride + tiles*bytes) : nullptr;
        if (image) {
            for (unsigned y = 0; y < rows*4; ++y) for (unsigned x = 0; x < tiles*4; ++x) {
                const unsigned sx = left + std::min(x*scale,width-scale);
                const unsigned sy = top + std::min(y*scale,height-scale);
                const auto* p = efb_.data() + sy*Width + sx;
                auto component = [&](unsigned shift) {
                    auto get = [shift](unsigned c) { return (c >> shift) & 255; };
                    if (scale == 1) return get(*p);
                    return (get(p[0]) + get(p[1]) + get(p[Width]) + get(p[Width+1]) + 2)/4;
                };
                const unsigned a = (bp_[0x43]&7) == 1 ? component(24) : 255;
                const unsigned r = component(16), g = component(8), b = component(0);
                auto* out = image + (y/4)*stride + (x/4)*bytes + 2*(4*(y&3) + (x&3));
                if (fmt == 6) {
                    out[0] = uint8_t(a);
                    out[1] = uint8_t(r);
                    out[32] = uint8_t(g);
                    out[33] = uint8_t(b);
                } else {
                    const unsigned value = fmt == 4 ? ((r>>3)<<11 | (g>>2)<<5 | (b>>3))
                        : a >= 224 ? (0x8000 | (r>>3)<<10 | (g>>3)<<5 | (b>>3))
                        : ((a>>5)<<12 | (r>>4)<<8 | (g>>4)<<4 | (b>>4));
                    out[0] = uint8_t(value >> 8);
                    out[1] = uint8_t(value);
                }
            }
        }
    }
    if (dst) ++copies_;
    if (!dst && !(control & 0x800)) return;
    // Non-AA EFB samples coincide within each row. Combine the seven
    // 6-bit taps into the preceding, current and following row weights.
    const unsigned lo = bp_[0x53], hi = bp_[0x54];
    const unsigned prev = (lo & 63) + ((lo >> 6) & 63);
    const unsigned center = ((lo >> 12) & 63) + ((lo >> 18) & 63) + (hi & 63);
    const unsigned next = ((hi >> 6) & 63) + ((hi >> 12) & 63);
    const bool filtered = prev || next || center != 64;
    auto copyRows = [&](unsigned first, unsigned last) {
        for (unsigned row = first; row < last; ++row) {
            auto* src = efb_.data() + (top + row) * Width + left;
            const auto* above = row || (top && !(control & 1)) ? src-Width : src;
            const auto* below = row+1 < height || (top+height < Height && !(control & 2)) ? src+Width : src;
            auto* out = dst + row * stride;
            for (unsigned x = 0; x < width; x += 2) {
                int u = 0, v = 0;
                for (unsigned k = 0; k < 2; ++k) {
                    const unsigned i = x+k;
                    auto component = [&](unsigned shift) -> int {
                        const unsigned v = (src[i] >> shift) & 255;
                        if (!filtered) return v;
                        const unsigned a = (above[i] >> shift) & 255, b = (below[i] >> shift) & 255;
                        return std::min(255u, (prev*a + center*v + next*b) >> 6);
                    };
                    const int r = component(16), g = component(8), b = component(0);
                    out[2*k] = 16 + ((66*r + 129*g + 25*b + 128) >> 8);
                    u += -38*r - 74*g + 112*b;
                    v += 112*r - 94*g - 18*b;
                }
                out[1] = 128 + ((u + 256) >> 9);
                out[3] = 128 + ((v + 256) >> 9);
                out += 4;
            }
        }
    };
    auto clearRows = [&](unsigned first, unsigned last) {
        for (unsigned row = first; row < last; ++row) {
            auto* src = efb_.data() + (top + row) * Width + left;
            // Color and alpha update enables also gate the copy clear.
            const uint32_t mask = ((bp_[0x41] & 8) ? 0x00FFFFFFu : 0) |
                ((bp_[0x41] & 16) ? 0xFF000000u : 0);
            if (mask == 0xFFFFFFFFu) std::fill_n(src, width, clear);
            else if (mask) {
                for (unsigned i = 0; i < width; ++i)
                    src[i] = (src[i] & ~mask) | (clear & mask);
            }
            if ((bp_[0x40] & 16) && !depth_.empty())
                std::fill_n(depth_.data() + (top+row)*Width + left, width, bp_[0x51]);
        }
    };
    // Filtered rows can read across worker boundaries. Wait for all
    // reads before clearing any of the source color or depth samples.
    auto run = [&](auto& work) {
        if (width*height >= 65536 && workers_) workers_->Run(0, height, work);
        else work(0, height);
    };
    if (dst) run(copyRows);
    if (control & 0x800) run(clearRows);
}
} // namespace console
