import struct,sys
d=open(sys.argv[1],'rb').read()
pe=struct.unpack_from('<I',d,0x3c)[0]
nsec,=struct.unpack_from('<H',d,pe+6); optsz,=struct.unpack_from('<H',d,pe+20)
opt=pe+24; secs=[]
for i in range(nsec):
    o=opt+optsz+i*40
    vsz,va,rsz,ro=struct.unpack_from('<IIII',d,o+8); secs.append((va,max(vsz,rsz),ro))
def r2o(rva):
    for va,sz,ro in secs:
        if va<=rva<va+sz: return rva-va+ro
imp,isz=struct.unpack_from('<II',d,opt+112+8)
o=r2o(imp); res={}
while True:
    ilt,ts,fc,name,iat=struct.unpack_from('<IIIII',d,o)
    if not name: break
    dll=d[r2o(name):d.index(b'\0',r2o(name))].decode()
    t=r2o(ilt or iat); names=[]
    while True:
        v,=struct.unpack_from('<Q',d,t)
        if not v: break
        if v>>63: names.append('#%d'%(v&0xffff))
        else:
            no=r2o(v&0x7fffffff); names.append(d[no+2:d.index(b'\0',no+2)].decode())
        t+=8
    res[dll]=names; o+=20
for k,v in res.items(): print(k,len(v))
if len(sys.argv)>2:
    for k,v in res.items(): print('==',k); print(' '.join(v))
