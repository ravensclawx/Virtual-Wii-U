#pragma once
// What the GamePad's system chip offers the blocks in it and the chips around it: a place in its address
// space, its interrupt lines, its clock and its memory.
#include <cstdint>
#include <functional>
#include <vector>

namespace gamepad {

class Services {
public:
    // A register access: `offset` from the block's base, `size` 1, 2 or 4 bytes.
    using ReadFn = std::function<uint32_t(uint32_t offset, int size)>;
    using WriteFn = std::function<void(uint32_t offset, uint32_t value, int size)>;

    virtual ~Services() = default;
    // Puts a block's registers into the address space. A block mapped later covers one mapped earlier.
    virtual void Map(uint32_t base, uint32_t size, const char* name, ReadFn read, WriteFn write) = 0;
    virtual void Raise(int line) = 0;                  // an edge on a line of the interrupt controller
    virtual uint64_t Now() const = 0;                  // periods of the chip's 108 MHz clock since power-on
    virtual uint32_t Microseconds() const = 0;         // the timer block's free-running counter
    virtual uint8_t* Memory(uint32_t address) = 0;     // RAM at a physical address, or null
    virtual void ReadMemory(uint32_t address, uint8_t* out, uint32_t length) = 0;
    virtual void WriteMemory(uint32_t address, const uint8_t* in, uint32_t length) = 0;

    // Debug only, for messages: where the processor is, and a word of its (virtual) memory.
    virtual uint32_t Pc() const = 0;
    virtual uint32_t Lr() const = 0;
    virtual uint32_t Sp() const = 0;
    virtual uint32_t Peek32(uint32_t address) = 0;
};

inline constexpr double kClockHz = 108000000.0;

// Registers that are only kept: a read gives back what was written. Debug only: with pad.debug the first
// access to each is printed.
class RegisterFile {
public:
    RegisterFile(Services& soc, const char* name, uint32_t base, uint32_t size) : regs(size / 4), soc_(soc), name_(name), base_(base) {}
    uint32_t Read(uint32_t offset, int size);
    void Write(uint32_t offset, uint32_t value, int size);
    uint32_t& operator[](uint32_t offset) { return regs[offset / 4]; }

    std::vector<uint32_t> regs;

private:
    Services& soc_;
    const char* name_;
    uint32_t base_;
};

} // namespace gamepad
