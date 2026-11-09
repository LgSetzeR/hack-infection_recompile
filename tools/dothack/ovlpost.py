#!/usr/bin/env python3
"""Keep only an overlay's functions from a combined (main+overlay) recompilation, give them a per-overlay
prefix so overlays sharing the 0x400800 load address can link together, and emit a registration function.
Usage: ovlpost.py <ovl_out_dir> <name> <lo> <hi> <dest_dir>"""
import os,re,sys
src,name,lo,hi,dst=sys.argv[1],sys.argv[2],int(sys.argv[3],0),int(sys.argv[4],0),sys.argv[5]
pre=f'ovl_{name}_'
reg=open(os.path.join(src,'register_functions.cpp')).read()
entries=[(int(a,16),f) for f,a in re.findall(r'= (\w+); // 0x([0-9a-f]+)',reg)]
entries=[(a,f) for a,f in entries if lo<=a<hi]
names=sorted({f for _,f in entries})
want=set(names); files=[]; found=set()
for fn in os.listdir(src):
    m=re.search(r'_0x([0-9a-f]+)\.cpp$',fn)
    if not m or not lo<=int(m.group(1),16)<hi: continue
    d=set(re.findall(r'^void (\w+)\(uint8_t\* rdram',open(os.path.join(src,fn)).read(),re.M))&want
    if d: files.append(fn); found|=d
missing=sorted(want-found)
os.makedirs(dst,exist_ok=True)
pat=re.compile(r'\b('+'|'.join(map(re.escape,names))+r')\b') if names else None
hdr=f'ovl_{name}_functions.h'
for fn in files:
    s=open(os.path.join(src,fn)).read()
    s=pat.sub(lambda m: pre+m.group(1),s)
    s=s.replace('#include <ps2_recompiled_functions.h>','#include <ps2_recompiled_functions.h>\n#include "'+hdr+'"',1)
    open(os.path.join(dst,pre+fn),'w').write(s)
with open(os.path.join(dst,hdr),'w') as h:
    h.write('#pragma once\n#include <cstdint>\nstruct R5900Context; class PS2Runtime;\n')
    for n in names: h.write(f'void {pre}{n}(uint8_t* rdram, R5900Context* ctx, PS2Runtime *runtime);\n')
with open(os.path.join(dst,f'ovl_{name}_register.cpp'),'w') as r:
    r.write('#include "ps2_runtime.h"\n#include "'+hdr+'"\n\n')
    r.write(f'void ps2xRegisterOverlay_{name}(PS2Runtime &runtime)\n{{\n')
    for a,f in entries: r.write(f'    runtime.registerFunction(0x{a:x}u, &{pre}{f});\n')
    r.write('}\n')
print(name,len(names),'functions',len(entries),'entries',len(missing),'missing',missing[:5])
