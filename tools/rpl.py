#!/usr/bin/env python3
"""Minimal Cafe OS RPL/RPX reader: decompresses zlib sections and exposes them by address.

  python3 tools/rpl.py <file.rpl> sections
  python3 tools/rpl.py <file.rpl> strings <substr>          # find string + code xrefs (lis/addi|ori pairs)
  python3 tools/rpl.py <file.rpl> dis <addr> [len]
"""
import re, struct, subprocess, sys, tempfile, zlib

SHF_RPL_ZLIB = 0x08000000


class Rpl:
    def __init__(self, path):
        data = open(path, "rb").read()
        assert data[:4] == b"\x7fELF"
        (self.shoff,) = struct.unpack(">I", data[0x20:0x24])
        shentsize, shnum, shstrndx = struct.unpack(">HHH", data[0x2E:0x34])
        self.secs = []
        for i in range(shnum):
            name, typ, flags, addr, off, size, link, info, align, entsize = struct.unpack(
                ">10I", data[self.shoff + i * shentsize:self.shoff + i * shentsize + 40])
            raw = data[off:off + size] if typ != 8 else b""
            if flags & SHF_RPL_ZLIB and raw:
                raw = zlib.decompress(raw[4:])
            self.secs.append(dict(name=name, type=typ, flags=flags, addr=addr, size=len(raw), data=raw))
        strtab = self.secs[shstrndx]["data"]
        for s in self.secs:
            s["sname"] = strtab[s["name"]:strtab.index(b"\0", s["name"])].decode()

    def read(self, addr, n):
        for s in self.secs:
            if s["addr"] and s["addr"] <= addr < s["addr"] + len(s["data"]):
                o = addr - s["addr"]
                return s["data"][o:o + n]
        return None

    def text(self):
        return [s for s in self.secs if s["sname"] == ".text"][0]

    def find_string_xrefs(self, needle):
        hits = []
        for s in self.secs:
            if not s["addr"] or s["type"] != 1:
                continue
            p = 0
            while (p := s["data"].find(needle, p)) >= 0:
                hits.append(s["addr"] + p)
                p += 1
        t = self.text()
        code = t["data"]
        xrefs = {}
        for h in hits:
            # back up to string start
            hi = (h + 0x8000) >> 16
            lo = h & 0xFFFF
            for i in range(0, len(code) - 4, 4):
                w = struct.unpack(">I", code[i:i + 4])[0]
                if (w >> 26) == 15 and (w & 0xFFFF) == hi and ((w >> 16) & 0x1F) == 0:  # lis rD, hi
                    rd = (w >> 21) & 0x1F
                    for j in range(i + 4, min(i + 64, len(code) - 4), 4):
                        w2 = struct.unpack(">I", code[j:j + 4])[0]
                        if (w2 >> 26) in (14, 24) and ((w2 >> 16) & 0x1F) == rd and (w2 & 0xFFFF) == lo:
                            xrefs.setdefault(h, []).append(t["addr"] + j)
        return hits, xrefs


def disasm(code, base):
    with tempfile.NamedTemporaryFile(suffix=".bin") as f, tempfile.NamedTemporaryFile(suffix=".elf") as e:
        f.write(code)
        f.flush()
        subprocess.run(["llvm-objcopy", "-I", "binary", "-O", "elf32-powerpc", f.name, e.name], check=True)
        out = subprocess.run(["llvm-objdump", "-D", "--triple=powerpc-unknown-unknown", "--adjust-vma=" + hex(base), e.name],
                             capture_output=True, text=True).stdout
    return "\n".join(l for l in out.splitlines() if re.match(r"^\s*[0-9a-f]+:\s", l))


def main():
    r = Rpl(sys.argv[1])
    cmd = sys.argv[2]
    if cmd == "sections":
        for s in r.secs:
            print(f"{s['sname']:24s} type={s['type']:2d} flags={s['flags']:08x} addr={s['addr']:08x} size={s['size']:x}")
    elif cmd == "strings":
        hits, xrefs = r.find_string_xrefs(sys.argv[3].encode())
        for h in hits:
            s = r.read(h, 80).split(b"\0")[0]
            print(f"{h:08x} {s!r} xrefs={[hex(x) for x in xrefs.get(h, [])]}")
    elif cmd == "dis":
        a = int(sys.argv[3], 16)
        n = int(sys.argv[4], 0) if len(sys.argv) > 4 else 0x100
        print(disasm(r.read(a, n), a))


if __name__ == "__main__":
    main()
