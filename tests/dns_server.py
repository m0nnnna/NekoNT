#!/usr/bin/env python3
"""A DNS server for tests/dns_run.sh, on 127.0.0.1:53 of a private network: neko.test has the address 10.11.12.13, every other name
does not exist. Each name asked for is appended to the log given as the argument."""
import socket, struct, sys

s = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
s.bind(('127.0.0.1', 53))
open(sys.argv[1] + '.ready', 'w').close()
while True:
    q, who = s.recvfrom(4096)
    if len(q) < 17:
        continue
    labels, i = [], 12
    while q[i]:
        labels.append(q[i + 1:i + 1 + q[i]].decode('latin-1'))
        i += 1 + q[i]
    name, qtype = '.'.join(labels).lower(), struct.unpack_from('>H', q, i + 1)[0]
    with open(sys.argv[1], 'a') as log:
        log.write(f'{name} {qtype}\n')
    known = name == 'neko.test'
    answer = struct.pack('>HHHIH4B', 0xC00C, 1, 1, 60, 4, 10, 11, 12, 13) if known and qtype == 1 else b''
    flags = 0x8180 if known else 0x8183   # a reply; 3 = no such name
    s.sendto(q[:2] + struct.pack('>HHHHH', flags, 1, 1 if answer else 0, 0, 0) + q[12:i + 5] + answer, who)
