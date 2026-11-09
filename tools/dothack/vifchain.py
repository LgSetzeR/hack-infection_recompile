import struct,sys
from collections import Counter
ram=open(sys.argv[1],'rb').read()
tadr=int(sys.argv[2],16)
def q(a): return ram[a&0x1ffffff:(a&0x1ffffff)+16]
data=bytearray(); stack=[]; n=0; tags=Counter()
a=tadr
while n<5000:
    n+=1
    tag=q(a); lo,hi=struct.unpack_from('<II',tag,0)
    qwc=lo&0xffff; idt=(lo>>28)&7; addr=hi&0x7ffffff0
    tags[idt]+=1
    # TTE: transfer tag's upper 64 bits as VIF codes (DMA tte enabled in VIF1 for chain? assume yes)
    vifcodes=tag[8:16]
    data+=vifcodes
    if idt==0: data+=ram[addr:addr+qwc*16]; break       # refe
    elif idt==1: data+=ram[a+16:a+16+qwc*16]; a=a+16+qwc*16  # cnt
    elif idt==2: data+=ram[a+16:a+16+qwc*16]; a=addr        # next
    elif idt==3: data+=ram[addr:addr+qwc*16]; a=a+16           # ref
    elif idt==4: data+=ram[addr:addr+qwc*16]; a=a+16
    elif idt==5: data+=ram[a+16:a+16+qwc*16]; stack.append(a+16+qwc*16); a=addr  # call
    elif idt==6:
        data+=ram[a+16:a+16+qwc*16]
        if not stack: break
        a=stack.pop()
    elif idt==7: data+=ram[a+16:a+16+qwc*16]; break
print('tags',dict(tags),'bytes',len(data))
# parse VIF codes
i=0; cmds=Counter(); names={0:'NOP',1:'STCYCL',2:'OFFSET',3:'BASE',4:'ITOP',5:'STMOD',6:'MSKPATH3',7:'MARK',0x10:'FLUSHE',0x11:'FLUSH',0x13:'FLUSHA',0x14:'MSCAL',0x15:'MSCALF',0x17:'MSCNT',0x20:'STMASK',0x30:'STROW',0x31:'STCOL',0x4a:'MPG',0x50:'DIRECT',0x51:'DIRECTHL'}
cl=1;wl=1
while i+4<=len(data):
    c=struct.unpack_from('<I',data,i)[0]; i+=4
    cmd=(c>>24)&0x7f; imm=c&0xffff; num=(c>>16)&0xff
    if cmd>=0x60:
        vn=(cmd>>2)&3; vl=cmd&3; size=((32>>vl)*(vn+1)+31)//32*4
        n2=num if num else 256
        cnt=n2 if wl<=cl else n2  # approx
        nbytes=((32>>vl)*(vn+1)*cnt+31)//32*4
        cmds['UNPACK']+=1; i+=nbytes
    else:
        nm=names.get(cmd,hex(cmd)); cmds[nm]+=1
        if cmd==1: cl=imm&0xff; wl=(imm>>8)&0xff
        if cmd in(0x20,):i+=4
        if cmd in(0x30,0x31):i+=16
        if cmd==0x4a: i+=(num if num else 256)*8
        if cmd in(0x50,0x51): i+=(imm if imm else 65536)*16
        if cmd in (0x50,0x51) and i%16: pass
    # DIRECT data aligned: VIF requires alignment; approximate
print(cmds.most_common())
# second pass: dump GIF tags inside DIRECT/DIRECTHL
i=0; out=[]
while i+4<=len(data):
    c=struct.unpack_from('<I',data,i)[0]; i+=4
    cmd=(c>>24)&0x7f; imm=c&0xffff; num=(c>>16)&0xff
    if cmd>=0x60:
        vn=(cmd>>2)&3; vl=cmd&3; n2=num if num else 256
        i+=((32>>vl)*(vn+1)*n2+31)//32*4; continue
    if cmd in(0x20,):i+=4
    if cmd in(0x30,0x31):i+=16
    if cmd==0x4a: i+=(num if num else 256)*8
    if cmd in(0x50,0x51):
        size=(imm if imm else 65536)*16
        # align to 16
        pass
        pkt=data[i:i+size]; i+=size
        j=0
        while j+16<=len(pkt):
            lo,hi=struct.unpack_from('<QQ',pkt,j); j+=16
            nloop=lo&0x7fff; eop=(lo>>15)&1; pre=(lo>>46)&1; prim=(lo>>47)&0x7ff; flg=(lo>>58)&3; nreg=(lo>>60)&0xf or 16
            regs=[(hi>>(4*k))&0xf for k in range(nreg)]
            out.append(f'GIFtag nloop={nloop} eop={eop} pre={pre} prim={prim:x} flg={flg} nreg={nreg} regs={regs}')
            if flg==0:
                # packed: nloop*nreg qwords
                for k in range(min(nloop*nreg,6)):
                    if j+16*k+16>len(pkt): break
                    r=regs[k%nreg]; a,b=struct.unpack_from('<QQ',pkt,j+16*k)
                    out.append(f'   reg{r:x} {a:016x} {b:016x}')
                j+=nloop*nreg*16
            elif flg==1:
                j+= (nloop*nreg*8+15)//16*16
            else:
                j+=nloop*16
print('\n'.join(out[:80]))
