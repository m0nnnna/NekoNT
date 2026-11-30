import sys,re,collections
def samples(f):
    hdr=None;st=[]
    for l in open(f,errors='replace'):
        if not l.strip():
            if hdr: yield hdr,st
            hdr=None;st=[]
        elif l[0] in ' \t':
            m=re.match(r'\s+([0-9a-f]+)\s+(.*)\s+\(([^()]*(?:\([^()]*\))?)\)\s*$',l)
            if m: st.append((m[2],m[3].split('/')[-1]))
        else: hdr=l
allc=collections.Counter();rows=[]
for h,st in samples(sys.argv[1]):
    m=re.match(r'(.*?)\s+(\d+)/(\d+)',h)
    if not m: continue
    c,p=m[1].strip(),m[2]
    rows.append((c,p,m[3],st));allc[c,p]+=1
print(allc.most_common(8))
pid=[k for k,v in allc.most_common() if any(r[1]==k[1] and any(d=='ntlayer.prof' for s,d in r[3]) for r in rows[:200000])][0][1]
mine=[r for r in rows if r[1]==pid]
n=len(mine);print("pid",pid,"samples",n)
tids=collections.Counter((r[2],r[0]) for r in mine);print(tids.most_common(8))
busy=[t for (t,c),v in tids.most_common() if v>n*0.05]
mine=[r for r in mine if r[2] in busy];n=len(mine);print("busy threads",len(busy),n)
selfc=collections.Counter();incl=collections.Counter();cat=collections.Counter()
for c,p,t,st in mine:
    if not st: continue
    selfc[st[0]]+=1
    for s in set(st): incl[s]+=1
    names=[s for s,d in st]; j=' '.join(names)
    def has(*a): return any(x in j for x in a)
    leafdso=st[0][1]
    if has('futex'): k='lock wait/wake (futex)'
    elif has('syscall_user_dispatch','sigreturn','get_signal','arch_do_signal','setup_rt_frame','x64_setup_rt','force_sig','send_signal','restore_sigcontext','fpu__restore','copy_fpstate','__fpu'): k='trap: SUD signal delivery + return'
    elif has('vfs_read','preadv2','do_preadv','ksys_read','ksys_pread'): k='the actual Linux read (kernel)'
    elif leafdso=='[kernel.kallsyms]':
        sc=[s for s in names if s.startswith(('__x64_sys_','__do_sys_'))]
        k='other kernel: '+(sc[-1] if sc else ('page fault' if has('page_fault') else 'entry/irq/sched'))
    else: k='user: '+leafdso
    cat[k]+=1
for k,v in cat.most_common(18): print(f"{100*v/n:5.1f}% {k}")
print("-- self")
for k,v in selfc.most_common(30): print(f"{100*v/n:5.1f}% {k[0]} [{k[1][:20]}]")

print("-- linux syscalls by sample share")
sc=collections.Counter();strc=collections.Counter();ub=collections.Counter();fx=collections.Counter();oth=collections.Counter()
for c,p,t,st in mine:
    names=[s for s,d in st]
    x=[s for s in names if s.startswith('__x64_sys_')]
    if x: sc[x[-1]]+=1
    if st and st[0][1]=='ntlayer.prof': ub[st[0][0]]+=1
    if any('strcmp' in s for s,d in st[:1]):
        strc[' <- '.join(s for s,d in st[1:4] if d in('ntlayer.prof','inlined'))]+=1
    if any('futex' in s for s in names):
        fx[' <- '.join([s for s,d in st if d=='ntlayer.prof'][:5])]+=1
for T,C in (('syscalls',sc),('ntlayer self',ub),('strcmp callers',strc),('futex user stacks',fx)):
    print('--',T)
    for k,v in C.most_common(14): print(f"{100*v/n:5.1f}% {k}")
