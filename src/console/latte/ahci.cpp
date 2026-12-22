#include <algorithm>
#include "console/latte/ahci.h"
#include "console/disc_drive.h"
#include "console/memory.h"
#include "debug/switches.h"
#include <cstdio>

namespace console {

uint32_t Ahci::Read32(uint32_t off) {
    if (off == 0x00) return 0x40000000u; // CAP: 1 port
    if (off == 0x0C) return 0x00000001u; // PI: port 0 implemented
    if (off == 0x10) return 0x00010200u; // VS: AHCI 1.2
    if (off == 0x118) { // PxCMD: FR(bit14) mirrors FRE(bit4), CR(bit15) mirrors ST(bit0)
        uint32_t v = regs_[off] & ~0xC000u;
        if (v & 0x10u) v |= 0x4000u;
        if (v & 0x01u) v |= 0x8000u;
        return v;
    }
    if (off == 0x120) return tfd_;        // PxTFD: the status and error of the last command
    if (off == 0x124) return 0xEB140101u; // PxSIG: ATAPI Optical Disc Drive
    if (off == 0x128) return 0x00000113u; // PxSSTS: IPM=1 (active), SPD=1 (Gen1), DET=3 (link up)
    auto it = regs_.find(off);
    return (it != regs_.end()) ? it->second : 0u;
}

void Ahci::Write32(uint32_t off, uint32_t val) {
    if (off == 0x04) val &= ~0x00000001u; // GHC: auto-clear HR (HBA Reset)
    if (off == 0x08 || off == 0x110) { regs_[off] &= ~val; return; } // IS / PxIS: W1C
    regs_[off] = val;
    if (off == 0x138 && val != 0) { // PxCI: Port 0 Command Issue (slots 0..31)
        static const bool trace = debug::Value("odd.trace") != nullptr;
        uint32_t clb = regs_[0x100];
        uint32_t fb  = regs_[0x108];
        auto rdLE32 = [&](uint32_t a) -> uint32_t {
            return uint32_t(bus_.Read8(a)) | (uint32_t(bus_.Read8(a+1)) << 8) |
                   (uint32_t(bus_.Read8(a+2)) << 16) | (uint32_t(bus_.Read8(a+3)) << 24);
        };
        auto wrLE32 = [&](uint32_t a, uint32_t v) {
            bus_.Write8(a, uint8_t(v)); bus_.Write8(a+1, uint8_t(v >> 8));
            bus_.Write8(a+2, uint8_t(v >> 16)); bus_.Write8(a+3, uint8_t(v >> 24));
        };
        for (int slot = 0; slot < 32; slot++) {
            if (!(val & (1u << slot))) continue;
            // The command header: word 0 has the FIS length, the ATAPI and write bits and the number of
            // entries in the table of memory regions; word 2 is where the command table is.
            const uint32_t hdr = clb + uint32_t(slot) * 32;
            const uint32_t flags = rdLE32(hdr);
            const bool write = (flags & 0x40u) != 0;
            const uint32_t regions = flags >> 16;
            const uint32_t ctba = rdLE32(hdr + 8);
            DiscDrive::Request rq;
            rq.ata = bus_.Read8(ctba + 2);
            for (int i = 0; i < 16; i++) rq.cdb[i] = bus_.Read8(ctba + 0x40 + uint32_t(i));
            rq.room = 0;
            for (uint32_t r = 0; r < regions; r++) rq.room += (rdLE32(ctba + 0x80 + r * 16 + 12) & 0x003FFFFFu) + 1u;
            if (write) {
                rq.out.reserve(rq.room);
                for (uint32_t r = 0; r < regions; r++) {
                    const uint32_t dba = rdLE32(ctba + 0x80 + r * 16), n = (rdLE32(ctba + 0x80 + r * 16 + 12) & 0x003FFFFFu) + 1u;
                    const size_t at = rq.out.size();
                    rq.out.resize(at + n);
                    bus_.DmaRead(dba, rq.out.data() + at, n);
                }
                rq.room = 0;
            }
            const DiscDrive::Answer answer = drive_.Command(rq);
            uint32_t done = 0;
            for (uint32_t r = 0; r < regions && done < answer.data.size(); r++) {
                const uint32_t dba = rdLE32(ctba + 0x80 + r * 16), n = (rdLE32(ctba + 0x80 + r * 16 + 12) & 0x003FFFFFu) + 1u;
                const uint32_t k = std::min<uint32_t>(n, uint32_t(answer.data.size()) - done);
                bus_.DmaWrite(dba, answer.data.data() + done, k); // a block at a time, as the DMA engine moves it
                done += k;
            }
            if (write) done = uint32_t(rq.out.size());
            if (trace) {
                std::printf("[ODD] ata %02x packet", rq.ata);
                for (int i = 0; i < 12; i++) std::printf(" %02x", rq.cdb[i]);
                std::printf(" | %s %u bytes -> status %02x error %02x", write ? "out" : "in", write ? uint32_t(rq.out.size()) : done, answer.status, answer.error);
                const std::vector<uint8_t>& shown = write ? rq.out : answer.data;
                if (!shown.empty()) { std::printf(" |"); for (size_t i = 0; i < shown.size() && i < 48; i++) std::printf(" %02x", shown[i]); }
                std::printf("\n");
            }
            wrLE32(hdr + 4, done); // PRDBC
            if (fb != 0) {
                bus_.Write8(fb + 0x40, 0x34); // D2H Register FIS
                bus_.Write8(fb + 0x41, 0x40); // Interrupt bit
                bus_.Write8(fb + 0x42, answer.status);
                bus_.Write8(fb + 0x43, answer.error);
            }
            tfd_ = uint32_t(answer.status) | uint32_t(answer.error) << 8;
        }
        regs_[0x138] = 0;       // Clear PxCI (all slots complete)
        regs_[0x110] |= 0x01u;  // PxIS: D2H Register FIS Interrupt
        regs_[0x08] |= 0x01u;   // IS: Port 0 Interrupt
    }
}

bool Ahci::Interrupt() const {
    auto get = [&](uint32_t o) { auto it = regs_.find(o); return it == regs_.end() ? 0u : it->second; };
    return (get(0x08) & 1u) && (get(0x04) & 2u);
}

} // namespace console
