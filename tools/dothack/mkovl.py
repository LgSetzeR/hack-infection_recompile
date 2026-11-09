#!/usr/bin/env python3
"""Build analysis ELFs for .hack MWo3 overlays: main image + one overlay at its load address,
with the main ELF's symbols for main and that overlay. Usage: mkovl.py SLUS out.elf [ovl_section PRG]"""
import struct,sys
src=open(sys.argv[1],'rb').read(); out=sys.argv[2]
ovsec=sys.argv[3] if len(sys.argv)>3 else None
prg=open(sys.argv[4],'rb').read() if ovsec else None
e_shoff,=struct.unpack_from('<I',src,0x20); e_shnum,e_shstrndx=struct.unpack_from('<HH',src,0x30)
sh=[struct.unpack_from('<10I',src,e_shoff+i*40) for i in range(e_shnum)]
shstr=src[sh[e_shstrndx][4]:]
nm=lambda i: shstr[sh[i][0]:shstr.index(b'\0',sh[i][0])].decode()
idx={nm(i):i for i in range(e_shnum)}
mainsh=sh[idx['main']]; symsh=sh[idx['.symtab']]; strsh=sh[idx['.strtab']]
mainimg=src[mainsh[4]:mainsh[4]+mainsh[5]]
keep={idx['main']:1}
segs=[(0x100000,mainimg,0x300800)]
if ovsec:
    assert prg[:4]==b'MWo3'
    kind,load,tsz,dsz,bss=struct.unpack_from('<5I',prg,4)
    body=prg  # the MWo3 header is part of the image: the file loads whole at its load address
    segs.append((load,body,len(body)+bss))
    keep[idx[ovsec]]=2
# symbols
strtab=src[strsh[4]:strsh[4]+strsh[5]]
syms=[b'\0'*16]
for o in range(symsh[4]+16,symsh[4]+symsh[5],16):
    n,v,s,inf,oth,shn=struct.unpack_from('<IIIBBH',src,o)
    if shn in keep and (inf&0xf) in (0,1,2) and n:
        if v==0x100008 and s==0: s,inf=0xac,(inf&0xf0)|2   # _start: make it a function for the bootstrap entry
        syms.append(struct.pack('<IIIBBH',n,v,s,inf,oth,keep[shn]))
shs=b'\0.text\0.ovl\0.symtab\0.strtab\0.shstrtab\0'
# layout
data=bytearray(52+32*len(segs)); offs=[]
for va,img,ms in segs:
    while len(data)%0x80: data+=b'\0'
    offs.append(len(data)); data+=img
symoff=len(data); data+=b''.join(syms)
stroff=len(data); data+=strtab
shsoff=len(data); data+=shs
while len(data)%4: data+=b'\0'
shoff=len(data)
def S(name,typ,flags,addr,off,size,link=0,info=0,al=1,es=0): return struct.pack('<10I',name,typ,flags,addr,off,size,link,info,al,es)
hdrs=[S(0,0,0,0,0,0),S(1,1,7,segs[0][0],offs[0],len(segs[0][1]),al=128)]
hdrs.append(S(7,1,7,segs[1][0],offs[1],len(segs[1][1]),al=128) if ovsec else S(7,1,7,0x400800,shsoff,0))
hdrs+= [S(12,2,0,0,symoff,len(syms)*16,link=4,info=1,es=16),S(20,3,0,0,stroff,len(strtab)),S(28,3,0,0,shsoff,len(shs))]
data+=b''.join(hdrs)
eh=bytearray(src[:52]); struct.pack_into('<IIIIHHHHHH',eh,0x18,0x100008,52,shoff,struct.unpack_from('<I',src,0x24)[0],52,32,len(segs),40,len(hdrs),5)
data[:52]=eh
for i,(va,img,ms) in enumerate(segs):
    data[52+32*i:84+32*i]=struct.pack('<8I',1,offs[i],va,va,len(img),ms,7,0x80)
open(out,'wb').write(data); print(out,len(syms),'syms')
