#pragma once
#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <unordered_map>
#include <vector>
#include "host/video/h264_decoder.h"

namespace console {
class Bus;

// The graphics chip's video decoder block (UVD): registers at +0xEF00..0xEFFF and +0xF400..0xF7FF
// of the GPU register aperture, its own command ring, and the decoder processor that runs the
// firmware the driver uploads.
class Uvd {
public:
    explicit Uvd(Bus& bus);
    static bool Owns(uint32_t offset) { return (offset >= 0xEF00u && offset < 0xF000u) || (offset >= 0xF400u && offset < 0xF800u); }
    uint32_t Read(uint32_t offset);
    void Write(uint32_t offset, uint32_t val);
    std::function<void()> raiseIrq;

private:
    void RunRing();
    void RingWrite(uint32_t reg, uint32_t val, bool fromIb);
    void Command(uint32_t cmd, uint64_t addr);
    void HexDump(const char* what, uint32_t addr, uint32_t n);
    void Execute();
    void DecodeH264(uint32_t msg);
    // One byte / 16-bit field of a message structure. The decoder processor is little-endian and
    // the memory interface swaps each 32-bit word, so byte k of a word sits at 3 - k in memory.
    uint8_t MsgByte(uint32_t msg, uint32_t off);

    Bus& bus_;
    std::unordered_map<uint32_t, uint32_t> regs_;
    bool trace_ = false;
    bool running_ = false;      // the decoder processor is out of reset with its clock on
    uint32_t rptr_ = 0;
    bool inIb_ = false;
    std::unique_ptr<host::H264Decoder> h264_;
    std::vector<uint8_t> sps_;
    std::map<uint32_t, std::vector<uint8_t>> pps_;
    uint64_t pictures_ = 0;
    uint32_t sessionFlags_ = 0;                      // the create message's word at +0x14
    uint32_t msgAddr_ = 0, dpbAddr_ = 0, targetAddr_ = 0, feedbackAddr_ = 0, bitstreamAddr_ = 0;
};

} // namespace console
