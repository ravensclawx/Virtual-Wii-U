#include "host/statedump.h"
#include "console/latte/starbuck.h"
#include "console/memory.h"
#include "cpu/powerpc/cpu.h"
#include <cstdio>
#include <filesystem>
#include <fstream>

namespace host {

void WriteStateDump(const std::string& dir, console::Bus& bus, console::Starbuck& arm,
                           espresso::EspressoCore* const* ppc, double secs) {
    std::filesystem::create_directories(dir);
    auto writeRegion = [&](const char* name, const uint8_t* p, size_t n) {
        if (!p) return;
        std::ofstream f(dir + "/" + name, std::ios::binary);
        f.write(reinterpret_cast<const char*>(p), std::streamsize(n));
    };
    {
        std::ofstream mem1(dir + "/mem1.bin", std::ios::binary);
        constexpr uint32_t bank = 0x00800000u;
        for (uint32_t at = 0; at < console::Bus::MEM1_SIZE; at += bank)
            mem1.write(reinterpret_cast<const char*>(bus.GetPhysPtr(at, bank)), bank);
    }
    writeRegion("mem0.bin", bus.GetPhysPtr(console::Bus::MEM0_BASE, console::Bus::MEM0_SIZE), console::Bus::MEM0_SIZE);
    writeRegion("mem2.bin", bus.GetPhysPtr(console::Bus::MEM2_BASE, console::Bus::MEM2_SIZE), console::Bus::MEM2_SIZE);
    writeRegion("ppcksram.bin", bus.GetPpcKernelSramPtr(0, 2u * 1024u * 1024u), 2u * 1024u * 1024u);
    writeRegion("sram0.bin", bus.GetPhysPtr(console::Bus::SRAM0_BASE, console::Bus::SRAM0_SIZE), console::Bus::SRAM0_SIZE);
    std::ofstream t(dir + "/regs.txt");
    char line[256];
    std::snprintf(line, sizeof line, "time %.3f\narm.cpsr %08x\narm.ttb %08x\narm.dacr %08x\n", secs, arm.cpsr,
                  arm.ReadCP15(2, 0, 0, 0), arm.ReadCP15(3, 0, 0, 0));
    t << line;
    for (int k = 0; k < 16; k++) { std::snprintf(line, sizeof line, "arm.r%d %08x\n", k, arm.r[k]); t << line; }
    for (int c = 0; c < 3; c++) {
        const auto* p = ppc[c];
        std::snprintf(line, sizeof line, "ppc%d.pc %08x\nppc%d.lr %08x\nppc%d.ctr %08x\nppc%d.msr %08x\nppc%d.srr0 %08x\nppc%d.srr1 %08x\nppc%d.sdr1 %08x\nppc%d.halted %d\nppc%d.dec %08x\n",
                      c, p->pc, c, p->lr, c, p->ctr, c, p->msr, c, p->srr0, c, p->srr1, c, p->sdr1, c, int(p->halted), c, p->dec);
        t << line;
        for (int k = 0; k < 32; k++) { std::snprintf(line, sizeof line, "ppc%d.r%d %08x\n", c, k, p->gpr[k]); t << line; }
        for (int k = 0; k < 16; k++) { std::snprintf(line, sizeof line, "ppc%d.sr%d %08x\n", c, k, p->sr[k]); t << line; }
        for (int k = 0; k < 8; k++) {
            std::snprintf(line, sizeof line, "ppc%d.ibat%d %08x %08x\nppc%d.dbat%d %08x %08x\n",
                          c, k, p->ibatU[k], p->ibatL[k], c, k, p->dbatU[k], p->dbatL[k]);
            t << line;
        }
        for (int k = 0; k < 4; k++) { std::snprintf(line, sizeof line, "ppc%d.sprg%d %08x\n", c, k, p->sprg[k]); t << line; }
    }
    std::printf("[STATEDUMP] Wrote %s at %.1fs\n", dir.c_str(), secs);
    std::fflush(stdout);
}

}
