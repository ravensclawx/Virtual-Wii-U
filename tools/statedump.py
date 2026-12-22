#!/usr/bin/env python3
"""Offline analysis of a state dump (<data folder>/statedump, written on SIGUSR1 or the control pipe's "dump").

Provides guest physical memory access plus Espresso (BAT + hashed page table) and Starbuck
(ARMv5 two-level page table) virtual address translation, and walks Cafe OS OSThreads.

  python3 tools/statedump.py threads          # Cafe OS threads (core 1 address space)
  python3 tools/statedump.py ppcmem <va> [n]  # hex dump via core 1 MMU
  python3 tools/statedump.py armmem <va> [n]  # hex dump via ARM MMU
"""
import mmap, os, re, struct, sys

DUMP = os.environ.get("STATEDUMP", os.path.join(os.path.dirname(os.path.abspath(__file__)), "..", "..", "dumps", "statedump"))


def _map(name):
    f = open(os.path.join(DUMP, name), "rb")
    return mmap.mmap(f.fileno(), 0, access=mmap.ACCESS_READ)


class Dump:
    def __init__(self):
        self.mem1 = _map("mem1.bin")
        self.mem0 = _map("mem0.bin")
        self.mem2 = _map("mem2.bin")
        self.ksram = _map("ppcksram.bin")
        self.sram0 = _map("sram0.bin")
        self.regs = {}
        for line in open(os.path.join(DUMP, "regs.txt")):
            k, *v = line.split()
            self.regs[k] = [int(x, 16) if k != "time" else float(x) for x in v]

    def reg(self, name, idx=0):
        return self.regs[name][idx]

    # ---- physical ----
    def phys(self, pa, n, ppc=True):
        if ppc and pa >= 0xFFE00000:
            o = pa - 0xFFE00000
            # Bus::PpcRead maps the first 0x120000 bytes to MEM0,
            # including the kernel stacks and hashed page table.
            if o < 0x120000:
                end = min(o + n, 0x120000)
                return self.mem0[o:end] + self.ksram[end:o + n]
            return self.ksram[o:o + n]
        if pa < 0x02000000:
            return self.mem1[pa:pa + n]
        if 0x08000000 <= pa < 0x08300000:
            o = pa - 0x08000000
            return self.mem0[o:o + n]
        if 0x0D400000 <= pa < 0x0D418000:
            o = pa - 0x0D400000
            return self.sram0[o:o + n]
        if 0xFFFE0000 <= pa < 0xFFFE8000:
            o = pa - 0xFFFE0000 + 0x10000
            return self.sram0[o:o + n]
        if 0xFFFF0000 <= pa:
            o = pa - 0xFFFF0000
            return self.sram0[o:o + n]
        if 0x10000000 <= pa < 0x90000000:
            o = pa - 0x10000000
            return self.mem2[o:o + n]
        return None

    def p32(self, pa, ppc=True):
        b = self.phys(pa, 4, ppc)
        return struct.unpack(">I", b)[0] if b and len(b) == 4 else None

    # ---- Espresso MMU ----
    def ppc_translate(self, core, ea, instr=False):
        kind = "ibat" if instr else "dbat"
        for i in range(8):
            u, l = self.regs[f"ppc{core}.{kind}{i}"]
            if not (u & 3):
                continue
            bl = (u >> 2) & 0x7FF
            mask = (~(bl << 17)) & 0xFFFE0000
            if (ea & mask) == (u & 0xFFFE0000):
                return (l & 0xFFFE0000) | (ea & ~mask & 0xFFFFFFFF)
        sr = self.reg(f"ppc{core}.sr{ea >> 28}")
        vsid = sr & 0xFFFFFF
        sdr1 = self.reg(f"ppc{core}.sdr1")
        htaborg = sdr1 & 0xFFFF0000
        htabmask = sdr1 & 0x1FF
        pageidx = (ea >> 12) & 0xFFFF
        api = pageidx >> 10
        for h in (0, 1):
            hash_ = (vsid & 0x7FFFF) ^ pageidx
            if h:
                hash_ = (~hash_) & 0x7FFFF
            pteg = htaborg | (((hash_ >> 10) & htabmask) << 16) | ((hash_ & 0x3FF) << 6)
            for k in range(8):
                w0 = self.p32(pteg + k * 8)
                w1 = self.p32(pteg + k * 8 + 4)
                if w0 is None:
                    break
                if (w0 & 0x80000000) and ((w0 >> 7) & 0xFFFFFF) == vsid and ((w0 >> 6) & 1) == h and (w0 & 0x3F) == api:
                    return (w1 & 0xFFFFF000) | (ea & 0xFFF)
        return None

    def ppc_read(self, core, ea, n, instr=False):
        out = b""
        while n > 0:
            pa = self.ppc_translate(core, ea, instr) or (self.ppc_translate(core, ea, not instr))
            chunk = min(n, 0x1000 - (ea & 0xFFF))
            b = self.phys(pa, chunk) if pa is not None else None
            if b is None or len(b) != chunk:
                return out if out else None
            out += b
            ea += chunk
            n -= chunk
        return out

    def ppc32(self, core, ea):
        b = self.ppc_read(core, ea, 4)
        return struct.unpack(">I", b)[0] if b and len(b) == 4 else None

    def ppc_str(self, core, ea, n=64):
        b = self.ppc_read(core, ea, n) or b""
        return b.split(b"\0")[0].decode("latin1")

    # ---- Starbuck MMU ----
    def arm_translate(self, va, ttb=None):
        ttb = (ttb if ttb is not None else self.reg("arm.ttb")) & 0xFFFFC000
        l1 = self.p32(ttb + ((va >> 20) << 2), ppc=False)
        if l1 is None:
            return None
        t = l1 & 3
        if t == 2:
            return (l1 & 0xFFF00000) | (va & 0xFFFFF)
        if t == 1:
            l2 = self.p32((l1 & 0xFFFFFC00) + (((va >> 12) & 0xFF) << 2), ppc=False)
        elif t == 3:
            l2 = self.p32((l1 & 0xFFFFF000) + (((va >> 10) & 0x3FF) << 2), ppc=False)
        else:
            return None
        if l2 is None:
            return None
        t2 = l2 & 3
        if t2 == 1:
            return (l2 & 0xFFFF0000) | (va & 0xFFFF)
        if t2 == 2:
            return (l2 & 0xFFFFF000) | (va & 0xFFF)
        if t2 == 3:
            return (l2 & 0xFFFFFC00) | (va & 0x3FF)
        return None

    def arm_read(self, va, n, ttb=None):
        out = b""
        while n > 0:
            pa = self.arm_translate(va, ttb)
            chunk = min(n, 0x400 - (va & 0x3FF))
            b = self.phys(pa, chunk, ppc=False) if pa is not None else None
            if b is None or len(b) != chunk:
                return out if out else None
            out += b
            va += chunk
            n -= chunk
        return out

    def arm32(self, va, ttb=None):
        b = self.arm_read(va, 4, ttb)
        return struct.unpack(">I", b)[0] if b and len(b) == 4 else None


def hexdump(base, b):
    for i in range(0, len(b), 16):
        row = b[i:i + 16]
        words = " ".join(row[j:j + 4].hex() for j in range(0, len(row), 4))
        asc = "".join(chr(c) if 32 <= c < 127 else "." for c in row)
        print(f"{base + i:08x}: {words:<36} {asc}")


def cafe_threads(d, core=1):
    """Scan guest-physical MEM2 + MEM1 for OSThread tags ('tHrD' at +0x320), then map back via core MMU."""
    # Build reverse map of the core's address space for the user ranges we care about.
    rev = {}
    for va in range(0x00000000, 0x20000000 if False else 0x00000000, 0x1000):
        pass
    found = []
    for region, base in ((d.mem2, 0x10000000), (d.mem1, 0x0)):
        pos = 0
        while True:
            pos = region.find(b"tHrD", pos)
            if pos < 0:
                break
            if (pos & 3) == 0 and pos >= 0x320:
                found.append(base + pos - 0x320)
            pos += 4
    return found


def main():
    d = Dump()
    cmd = sys.argv[1] if len(sys.argv) > 1 else "threads"
    if cmd == "ppcmem":
        va = int(sys.argv[2], 16)
        n = int(sys.argv[3], 0) if len(sys.argv) > 3 else 0x100
        core = int(sys.argv[4]) if len(sys.argv) > 4 else 1
        hexdump(va, d.ppc_read(core, va, n) or b"")
    elif cmd == "armmem":
        va = int(sys.argv[2], 16)
        n = int(sys.argv[3], 0) if len(sys.argv) > 3 else 0x100
        hexdump(va, d.arm_read(va, n) or b"")
    elif cmd == "phys":
        pa = int(sys.argv[2], 16)
        n = int(sys.argv[3], 0) if len(sys.argv) > 3 else 0x100
        hexdump(pa, d.phys(pa, n) or b"")
    elif cmd == "threads":
        for pa in cafe_threads(d):
            print(hex(pa))


if __name__ == "__main__":
    main()


IOS_PROC = ["KERNEL", "MCP", "BSP", "CRYPTO", "USB", "FS", "PAD", "NET", "ACP", "NSEC", "AUXIL", "NIM", "FPD", "TEST"]


def ios_threads(d, base=0xFFFF4D78, count=180):
    out = []
    for i in range(count):
        a = base + i * 0xC8
        raw = d.phys(a, 0xC8, ppc=False)
        w = struct.unpack(">50I", raw)
        t = dict(addr=a, cpsr=w[0], r=list(w[1:14]), sp=w[14], lr=w[15], pc=w[16], next=w[17],
                 minprio=w[18], prio=w[19], state=w[20], pid=w[21], id=w[22], flags=w[23],
                 exit=w[24], joinq=w[25], queue=w[26], raw=w)
        if t["state"] == 0 and t["pc"] == 0:
            continue
        out.append(t)
    return out


def ios_threads_main(d):
    for t in ios_threads(d):
        proc = IOS_PROC[t["pid"]] if t["pid"] < len(IOS_PROC) else str(t["pid"])
        print(f"tid={t['id']:3d} {proc:7s} st={t['state']} prio={t['prio']:3d} pc={t['pc']:08x} lr={t['lr']:08x} "
              f"sp={t['sp']:08x} q={t['queue']:08x} r0={t['r'][0]:08x} r1={t['r'][1]:08x} r2={t['r'][2]:08x}")


if __name__ == "__main__" and len(sys.argv) > 1 and sys.argv[1] == "ios":
    ios_threads_main(Dump())


def disasm(code, base, arch="armeb", thumb=False):
    import subprocess, tempfile
    with tempfile.NamedTemporaryFile(suffix=".bin") as f:
        f.write(code)
        f.flush()
        if arch == "ppc":
            with tempfile.NamedTemporaryFile(suffix=".elf") as e:
                subprocess.run(["llvm-objcopy", "-I", "binary", "-O", "elf32-powerpc", f.name, e.name], check=True)
                out = subprocess.run(["llvm-objdump", "-D", "-j", ".data", "--triple=powerpc-unknown-unknown",
                                      "--no-show-raw-insn", e.name], capture_output=True, text=True).stdout
                fixed = []
                for l in out.splitlines():
                    m = re.match(r"^\s*([0-9a-f]+):\s*(.*)$", l)
                    if m:
                        fixed.append(f"{(int(m.group(1), 16) + base) & 0xffffffff:08x}:\t{m.group(2)}")
                out = "\n".join(fixed)
        else:
            args = ["arm-none-eabi-objdump", "-D", "-b", "binary", "-m", "arm", "-EB", "--adjust-vma=" + hex(base)]
            if thumb:
                args += ["-M", "force-thumb"]
            out = subprocess.run(args + [f.name], capture_output=True, text=True).stdout
    return "\n".join(l for l in out.splitlines() if re.match(r"^\s*[0-9a-f]+:\s", l))


def arm_callers(code, base, target):
    """Find ARM BL/B instructions in code (bytes at base) that branch to target."""
    out = []
    for i in range(0, len(code) - 3, 4):
        w = struct.unpack(">I", code[i:i + 4])[0]
        if (w & 0x0E000000) == 0x0A000000:
            off = w & 0xFFFFFF
            if off & 0x800000:
                off -= 0x1000000
            if base + i + 8 + off * 4 == target:
                out.append(base + i)
    return out


def cafe_threads_va(d, core=1, lo=0x10000000, hi=0x50000000):
    """Find OSThreads ('tHrD' at +0x320) by scanning mapped user VA pages through the core's MMU."""
    out = []
    for va in range(lo, hi, 0x1000):
        pa = d.ppc_translate(core, va)
        if pa is None:
            continue
        b = d.phys(pa, 0x1000)
        if not b:
            continue
        p = 0
        while (p := b.find(b"tHrD", p)) >= 0:
            if (p & 3) == 0:
                out.append(va + p - 0x320)
            p += 4
    return out


def cafe_thread_info(d, t, core=1):
    rd = lambda a: d.ppc32(core, a)
    info = dict(addr=t, state=(d.ppc_read(core, t + 0x324, 1) or b"\0")[0], r1=rd(t + 0x0C), r3=rd(t + 0x14),
                lr=rd(t + 0x8C), srr0=rd(t + 0x98), queue=rd(t + 0x35C), prio=rd(t + 0x32C),
                name=d.ppc_str(core, rd(t + 0x5C0) or 0, 48) if rd(t + 0x5C0) else "")
    bt = []
    sp = info["r1"] or 0
    for _ in range(12):
        nsp, lr = rd(sp), rd(sp + 4)
        if nsp is None or lr is None:
            break
        bt.append(lr)
        if nsp <= sp:
            break
        sp = nsp
    info["bt"] = bt
    return info


if __name__ == "__main__" and len(sys.argv) > 1 and sys.argv[1] == "cthreads":
    d = Dump()
    for t in cafe_threads_va(d):
        i = cafe_thread_info(d, t)
        print(f"{t:08x} st={i['state']} prio={i['prio']} srr0={i['srr0']:08x} lr={i['lr']:08x} q={i['queue']:08x} \"{i['name']}\"")
        print("      bt: " + " ".join(f"{x:08x}" for x in i["bt"]))
