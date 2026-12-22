#!/usr/bin/env python3
"""Scan a state dump (<data folder>/statedump, after the control command `dump`) for GX2Surface records that
have mip levels and print their layout: size, format, tile mode, pitch, alignment and the per-level
offsets the real GX2 library computed. Feed the output to tools/mip_layout_check.py.

  python3 tools/gx2_surface_scan.py > surfaces.txt
"""
import mmap, struct, sys, collections
import os
DUMP=os.environ.get('STATEDUMP', os.path.join(os.path.dirname(os.path.abspath(__file__)),'..','..','dumps','statedump'))
f=open(os.path.join(DUMP,'mem2.bin'),'rb'); m=mmap.mmap(f.fileno(),0,access=mmap.ACCESS_READ)
base=0x10000000
seen=set(); out=[]
lo=0x50000000-base; hi=min(len(m), 0x90000000-base)
pat=b'\x00\x00\x00\x01'
pos=lo
while True:
    pos=m.find(pat,pos,hi)
    if pos<0: break
    if pos%4==0 and pos+0x74<=hi:
        dim,w,h,d,mips,fmt,aa,use,isz,img,msz,mip,tm,swirl,align,pitch=struct.unpack('>16I',m[pos:pos+0x40])
        if 1<=w<=8192 and 1<=h<=8192 and d==1 and 2<=mips<=13 and aa==0 and 0<fmt<0x1000 and tm<=16 and 0x10000000<=img<0x50000000 and 0x10000000<=mip<0x50000000 and 0<isz<0x4000000 and 0<msz<0x4000000 and 0<align<=0x10000 and 0<pitch<=8192:
            offs=struct.unpack('>13I',m[pos+0x40:pos+0x74])
            key=(w,h,mips,fmt,tm,isz,msz,align,pitch,offs)
            if key not in seen:
                seen.add(key); out.append(key)
    pos+=4
out.sort(key=lambda k:(k[3],k[4],k[0],k[1]))
for w,h,mips,fmt,tm,isz,msz,align,pitch,offs in out:
    print(f'{w}x{h} mips={mips} fmt={fmt:#x} tm={tm} imageSize={isz:#x} mipSize={msz:#x} align={align:#x} pitch={pitch} offs=' + ' '.join(f'{o:x}' for o in offs[:mips-1]))
print(len(out),'distinct')
