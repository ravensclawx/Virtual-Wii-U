#!/usr/bin/env python3
"""TEST AID: show or change the title the console starts at power-on (default_title_id in
/sys/config/system.xml on the SLC), so a test run can go straight into a title instead of through the
Wii U Menu. The dump itself is never touched: the changed flash pages go into slc.bin.overlay, the
emulator's own record of flash writes. This is the console's own setting, rewritten the way the
console's file system would store it (same encryption, same page signatures).

  default_title.py                     show the current value
  default_title.py 0005000010144F00    start that title at power-on
  default_title.py 0005001010040100    back to the Wii U Menu (the id differs by region; the first run shows it)

Needs pycryptodome.
"""
import hashlib, hmac, os, struct, sys
from Crypto.Cipher import AES

ROOT = os.environ.get("VIRTUAL_WII_U_CONSOLE", os.path.join(os.path.dirname(os.path.abspath(__file__)), "..", "..", "dumps", "console"))
PAGE, SPARE, CL_PAGES = 2048, 64, 8
RAW = PAGE + SPARE

class Slc:
    def __init__(self):
        self.f = open(os.path.join(ROOT, "slc.bin"), "rb")
        self.ovl_path = os.path.join(ROOT, "slc.bin.overlay")
        self.ovl = {}
        if os.path.exists(self.ovl_path):
            d = open(self.ovl_path, "rb").read()
            for o in range(0, len(d) - RAW - 3, RAW + 4):
                self.ovl[struct.unpack_from("<I", d, o)[0]] = d[o + 4:o + 4 + RAW]
        otp = open(os.path.join(ROOT, "otp.bin"), "rb").read()
        self.key, self.hkey = otp[0x170:0x180], otp[0x1E0:0x1F4]
        self.changed = {}
    def page(self, i, base=False):
        if not base:
            if i in self.changed: return self.changed[i]
            if i in self.ovl: return self.ovl[i]
        self.f.seek(i * RAW); return self.f.read(RAW)
    def cluster(self, c, base=False):
        pages = [self.page(c * CL_PAGES + k, base) for k in range(CL_PAGES)]
        return b"".join(p[:PAGE] for p in pages), [p[PAGE:] for p in pages]
    def superblock(self):
        best = None
        for c in range(0x7F00, 0x8000, 16):
            head = self.page(c * CL_PAGES)[:12]
            if head[:4] in (b"SFFS", b"SFS!"):
                gen = struct.unpack(">I", head[4:8])[0]
                if best is None or gen > best[0]: best = (gen, c)
        if best is None: sys.exit("no file system superblock found")
        return b"".join(self.cluster(best[1] + k)[0] for k in range(16))
    def save(self):
        self.ovl.update(self.changed)
        with open(self.ovl_path, "wb") as f:
            for i, p in self.ovl.items(): f.write(struct.pack("<I", i) + p)

def find(sb, path):
    fst = 0xC + 0x10000
    def ent(i):
        o = fst + i * 0x20
        name = sb[o:o + 12].rstrip(b"\0").decode("latin1")
        mode, attr, sub, sib, size, uid, gid, x3 = struct.unpack_from(">BBHHIIHI", sb, o + 12)
        return dict(i=i, name=name, raw=sb[o:o + 12], mode=mode, sub=sub, sib=sib, size=size, uid=uid, x3=x3)
    cur = ent(0)
    for part in path.strip("/").split("/"):
        i = cur["sub"]
        while i != 0xFFFF:
            e = ent(i)
            if e["name"] == part: cur = e; break
            i = e["sib"]
        else: sys.exit(f"{part} not found in the SLC file system")
    return cur

def chain(sb, first):
    out, c = [], first
    while c < 0xFFF0:
        out.append(c); c = struct.unpack_from(">H", sb, 0xC + c * 2)[0]
    return out

def sign(slc, e, idx, plain):   # over the cluster before encryption
    salt = struct.pack(">I", e["uid"]) + e["raw"] + struct.pack(">III", idx, e["i"], e["x3"])
    return hmac.new(slc.hkey, salt.ljust(0x40, b"\0") + plain, hashlib.sha1).digest()

def main():
    slc = Slc()
    sb = slc.superblock()
    e = find(sb, "/sys/config/system.xml")
    clusters = chain(sb, e["sub"])
    def text(base=False):
        return b"".join(AES.new(slc.key, AES.MODE_CBC, bytes(16)).decrypt(slc.cluster(c, base)[0]) for c in clusters)[:e["size"]]
    cur = text()
    tag = b"<default_title_id"
    a = cur.find(tag)
    if a < 0: sys.exit("system.xml did not decrypt to the expected text (wrong key offsets?)")
    a = cur.find(b">", a) + 1
    old = cur[a:a + 16]
    print("power-on title:", old.decode())
    if len(sys.argv) < 2: return
    want = sys.argv[1]
    want = want.upper().encode()
    if len(want) != 16 or any(ch not in b"0123456789ABCDEF" for ch in want): sys.exit("title id: 16 hex digits")
    if old.islower(): want = want.lower()
    # the stored signature must check out before anything is rewritten
    enc0, spare0 = slc.cluster(clusters[0])
    stored = spare0[6][1:21]
    if sign(slc, e, 0, AES.new(slc.key, AES.MODE_CBC, bytes(16)).decrypt(enc0)) != stored: sys.exit("could not reproduce the stored page signature; nothing changed")
    new = cur[:a] + want + cur[a + 16:]
    for n, c in enumerate(clusters):
        plain = new[n * 0x4000:(n + 1) * 0x4000].ljust(0x4000, b"\0")
        oldenc, spare = slc.cluster(c)
        oldplain = AES.new(slc.key, AES.MODE_CBC, bytes(16)).decrypt(oldenc)
        if plain[:len(new) - n * 0x4000] == oldplain[:len(new) - n * 0x4000]: continue
        plain = plain[:max(0, len(new) - n * 0x4000)] + oldplain[max(0, len(new) - n * 0x4000):]
        enc = AES.new(slc.key, AES.MODE_CBC, bytes(16)).encrypt(plain)
        h = sign(slc, e, n, plain)
        for k in range(CL_PAGES):
            sp = bytearray(spare[k])
            if k == 6: sp[1:21] = h; sp[21:33] = h[:12]
            if k == 7: sp[1:9] = h[12:]
            slc.changed[c * CL_PAGES + k] = enc[k * PAGE:(k + 1) * PAGE] + bytes(sp)
    slc.save()
    print("power-on title now:", want.decode(), f"({len(slc.changed)} flash pages written to the overlay)")

if __name__ == "__main__":
    main()
