#!/usr/bin/env python3
"""Check the mip-chain layout rule used by src/host/metal/renderer.mm against surface tables taken
from guest memory by tools/gx2_surface_scan.py.

  python3 tools/mip_layout_check.py surfaces.txt
"""
import re,sys
def bpe_of(fmt):
    f=fmt&0xff
    return {0x31:8,0x34:8,0x32:16,0x33:16,0x35:16,0x1:1,0x1a:4,0x7:2,0x8:2,0xa:2,0x19:4,0x1f:16,0x1e:8}.get(f)
def is_bc(fmt): return (fmt&0xff) in (0x31,0x32,0x33,0x34,0x35)
def np2(x):
    p=1
    while p<x: p*=2
    return p
def al(x,a): return (x+a-1)//a*a
def level(W,H,fmt,tm,L):
    bpe=bpe_of(fmt); bc=is_bc(fmt)
    w=max(1,W>>L); h=max(1,H>>L)
    if L>0: w=np2(w); h=np2(h)
    if bc: w=(w+3)//4; h=(h+3)//4
    pa2=max(32, 32*(256//(64*bpe)) if bpe<4 else 32); ha2=16
    pa1=max(8, 256//(8*bpe)); ha1=8
    mode=tm
    if tm==4 and L>0 and (w<pa2 or h<ha2): mode=2
    if mode==4:
        p=al(w,pa2); hh=al(h,ha2); base=max(512*bpe,2048)
    else:
        p=al(w,pa1); hh=al(h,ha1); base=256
    return mode,p,hh,p*hh*bpe,base
ok=bad=0
for line in open(sys.argv[1]):
    m=re.match(r'(\d+)x(\d+) mips=(\d+) fmt=(0x[0-9a-f]+) tm=(\d+) imageSize=(0x[0-9a-f]+) mipSize=(0x[0-9a-f]+) align=(0x[0-9a-f]+) pitch=(\d+) offs=(.*)',line)
    if not m: continue
    W,H,mips=int(m[1]),int(m[2]),int(m[3]); fmt=int(m[4],16); tm=int(m[5]); isz=int(m[6],16); msz=int(m[7],16); alg=int(m[8],16); pitch=int(m[9]); offs=[int(x,16) for x in m[10].split()]
    if bpe_of(fmt) is None or tm not in (2,4): print('skip',line.strip()[:80]); continue
    mode,p,hh,size,base=level(W,H,fmt,tm,0)
    good = (size==isz and p==pitch and base==alg)
    pred=[]; off=0; first1d=None
    for L in range(1,mips):
        mode,p,hh,size,base=level(W,H,fmt,tm,L)
        if tm==4 and mode==2 and first1d is None: first1d=L
        off=al(off,base); pred.append(off); off+=size
    # levels that are no longer macro-tiled sit (swizzle << 8) further on: the address register's low bits
    shift=0
    if first1d is not None and first1d-1 < len(offs) and first1d>=2:
        shift=offs[first1d-1]-pred[first1d-1]
    predS=[x+(shift if (first1d is not None and i+1>=first1d) else 0) for i,x in enumerate(pred)]
    good = good and predS[1:]==offs[1:] and off+shift==msz and 0<=shift<=0x700 and shift%0x100==0
    if good: ok+=1
    else:
        bad+=1; print('BAD',line.strip()[:150]); print('    pred L0 size/pitch/align',hex(level(W,H,fmt,tm,0)[3]),level(W,H,fmt,tm,0)[1],hex(level(W,H,fmt,tm,0)[4]),'offs',' '.join(hex(x)[2:] for x in pred),'total',hex(off))
print('ok',ok,'bad',bad)
