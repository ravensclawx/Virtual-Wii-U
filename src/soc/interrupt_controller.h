#pragma once
// The chip family's interrupt controller, the same block in the DRH and in the GamePad's system chip (at
// 0xF0001200-0xF0001A00 in both; the DRH firmware's code for it is at 0x358d2-0x359c8, the GamePad firmware's
// handler at 0x53488-0x534dc). It has 40 lines. Offsets are from the block's base:
//   0x000, 0x004  write 1 bits: clear lines 0-31 and 32-39 (ASSUMPTION: the GamePad's firmware writes 0xFFFF
//             to both once, before it switches any line on)
//   0x008+4n  line n: bit 6 masks it, low 4 bits priority, bit 8 reads as "pending" (used at 0x35a9c)
//   0x220+4n  write 1: clear line n
//   0x1F0     number of the line being served; bit 7 = none
//   0x1F8     priority threshold; 0x7F8 priority of the served line; 0x7FC threshold before it was served
//   0x1FC     reads as 0x7FC does (the GamePad's loader, 0x3f00c4-0x3f0104, serves a line by reading 0x1F0,
//             reads this, and writes what it read to 0x1F8 on the way out)
// INFERRED, not seen directly: serving a line (reading 0x1F0) takes it and raises the threshold to its
// priority (the timer's handler never clears its line and only writes 0x1F8 on the way out).
//
// Every other register of the block is only kept: a read gives back what was written.
#include <cstdint>

namespace soc {

class InterruptController {
public:
    static constexpr uint32_t kSize = 0x800u;
    static constexpr int kLines = 40;

    InterruptController() { Reset(); }
    void Reset();

    // `offset` is word-aligned, `value` the whole word.
    uint32_t Read(uint32_t offset);
    void Write(uint32_t offset, uint32_t value);
    // The word a narrower write is merged into. False where the block takes a value as it is written.
    bool Kept(uint32_t offset, uint32_t& word) const;
    // True where an access does no more than keep the value or give it back (the chip model lists those).
    static bool Plain(uint32_t offset, bool write, uint32_t value);

    // A source raises line `line`: an edge, taken at once.
    void Raise(int line) { pending_ |= 1ull << line; }
    // A source that holds a level. The lines latch edges: the line is raised when the level is found high after
    // having been low. Seen from the DRH's SD host: its handler (0x2cee6) neither masks the line nor quiets the
    // host, so a level-sensitive line would interrupt without end; the driver's task later drops and raises the
    // host's card-interrupt enable (0x267d2-0x267e0), which gives a fresh edge if a frame still waits.
    void Level(int line, bool level) {
        const uint64_t bit = 1ull << line;
        if (level && !(was_ & bit)) pending_ |= bit;
        was_ = level ? (was_ | bit) : (was_ & ~bit);
    }
    // The line's level is sampled afresh: if it is high at the next Level(), that is an edge.
    void Rearm(int line) { was_ &= ~(1ull << line); }

    // The request to the processor: an unmasked pending line with a priority under the threshold.
    bool Asserted() const { return Current() >= 0; }
    uint64_t Pending() const { return pending_; }    // debug only

    uint64_t served = 0;     // lines taken by reading 0x1F0, since reset

private:
    static uint32_t Prio(uint32_t ctl) { return ctl & 15u; }
    int Current() const;

    uint32_t lineCtl_[kLines];
    uint64_t pending_ = 0;
    uint32_t threshold_ = 0, servedPrio_ = 0, prevThreshold_ = 0;
    uint64_t was_ = 0;                   // the level last seen on each line that is driven through Level()
    uint32_t kept_[kSize / 4];
};

} // namespace soc
