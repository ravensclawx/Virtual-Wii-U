#pragma once
#include <array>
#include <atomic>
#include <condition_variable>
#include <mutex>
#include <thread>
#include <cstddef>
#include <cstdint>
#include <vector>
#include <list>
#include <memory>

namespace console {
class Bus;
struct PolygonLayout;

// Hollywood PI write gatherer, command processor and pixel engine.
class WiiGx {
public:
    WiiGx();
    ~WiiGx();
    uint64_t DisplayCopies() const { return copies_; }
    void ResetFifo();
    // On: the FIFO is read and the picture drawn on a thread of this chip's own (wii_gx.cpp says how).
    void SetThreaded(bool on);
    void Gather(Bus& bus, unsigned bytes, uint32_t value);
    void Write(uint32_t address, uint32_t value);
    uint32_t Read(uint32_t address) const;
    uint32_t Interrupts() const {
        return ((peControl_ & 2) && finish_ ? 0x400u : 0u) |
               ((peControl_ & 1) && token_ ? 0x200u : 0u);
    }
private:
    size_t Decode(Bus& bus, const uint8_t* data, size_t size, bool list);
    void LoadBp(Bus& bus, uint32_t word);
    void Copy(Bus& bus, uint32_t control);
    std::array<uint8_t, 32> gather_{};
    std::atomic<uint64_t> copies_{0};
    unsigned used_ = 0;
    uint32_t base_ = 0, end_ = 0, write_ = 0;
    uint32_t cpControl_ = 0, peControl_ = 0;
    std::atomic<bool> finish_{false}, token_{false}, blocked_{false};
    std::atomic<uint32_t> tokenValue_{0};
    bool abort_ = false;
    // The FIFO's reader thread: bytes gathered and not yet read.
    void Submit(Bus& bus);
    void ReadFifo();
    void WaitIdle(bool discard);
    bool threaded_ = false, reading_ = false, quit_ = false;
    std::thread reader_;
    std::mutex queueMutex_;
    std::condition_variable queueReady_, queueIdle_;
    std::vector<uint8_t> queue_;
    Bus* bus_ = nullptr;
    std::vector<uint8_t> stream_;
    std::array<uint32_t, 256> bp_{}, cp_{};
    std::array<uint32_t, 0x1100> xf_{};
    uint32_t mask_ = 0xFFFFFF;
    std::array<uint32_t, 8> tev_{}, konst_{};
    unsigned VertexStride(unsigned format) const;
    bool Triangles(Bus& bus, unsigned opcode, unsigned count, const uint8_t* indices, const PolygonLayout& layout);
    bool FillQuad(Bus& bus, unsigned format, const uint8_t* vertices);
    static constexpr unsigned Width = 640, Height = 528;
    std::vector<uint32_t> efb_, depth_;
    std::vector<uint8_t> palette_;
    // Unblended fragments of frequently repeated rectangles. No guest pointers survive a draw.
    struct Layer {
        std::vector<uint8_t> key, textures;
        std::vector<uint32_t> pixels;
        std::size_t Bytes() const { return key.size() + textures.size() + 4*pixels.size(); }
    };
    struct DecodedImage {
        uint32_t image, paletteFormat;
        std::vector<uint8_t> bytes;
        std::vector<std::array<uint8_t,4>> pixels;
    };
    std::list<DecodedImage> images_;
    class RasterWorkers;
    std::unique_ptr<RasterWorkers> workers_;
    std::list<Layer> layers_;
    std::size_t layerBytes_ = 0;
};
} // namespace console
