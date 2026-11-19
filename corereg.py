import struct,sys,glob,os
f=max(glob.glob('core.*'),key=os.path.getmtime)
d=open(f,'rb').read()
phoff,=struct.unpack_from('<Q',d,32); phentsize,phnum=struct.unpack_from('<HH',d,54)
names="r15 r14 r13 r12 rbp rbx r11 r10 r9 r8 rax rcx rdx rsi rdi orig_rax rip cs eflags rsp ss".split()
segs=[]
for i in range(phnum):
    t,fl,off,va,pa,fsz,msz,al=struct.unpack_from('<IIQQQQQQ',d,phoff+i*phentsize)
    segs.append((t,off,va,fsz))
    if t==4:
        p=off
        while p<off+fsz:
            nsz,dsz,ty=struct.unpack_from('<III',d,p); p+=12
            nm=d[p:p+nsz];p+=(nsz+3)&~3
            if ty==1:
                regs=struct.unpack_from('<27Q',d,p+112)
                r=dict(zip(names,regs)); print({k:hex(v) for k,v in r.items() if k in('rip','rsp','rax','rcx','rdx')})
                rip=r['rip']
            p+=(dsz+3)&~3
for t,off,va,fsz in segs:
    if t==1 and va<=rip<va+fsz: print('rip bytes',d[off+rip-va:off+rip-va+8].hex())
print(f)
