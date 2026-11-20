#!/usr/bin/env python3
import struct,zlib,sys
src,dst=sys.argv[1],sys.argv[2]; W,H=(map(int,sys.argv[3].split('x')) if len(sys.argv)>3 else (1024,768))
d=open(src,'rb').read()
rows=b''.join(b'\x00'+bytes(sum(([d[(y*W+x)*4+2],d[(y*W+x)*4+1],d[(y*W+x)*4]] for x in range(W)),[])) for y in range(H))
def ch(t,b): c=struct.pack('>I',len(b))+t+b; return c+struct.pack('>I',zlib.crc32(t+b)&0xffffffff)
open(dst,'wb').write(b'\x89PNG\r\n\x1a\n'+ch(b'IHDR',struct.pack('>IIBBBBB',W,H,8,2,0,0,0))+ch(b'IDAT',zlib.compress(rows,6))+ch(b'IEND',b''))
