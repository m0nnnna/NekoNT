#!/usr/bin/env python3
# usage: mon.py "cmd" ...  -- send HMP monitor commands to the VM
import socket,sys,time,os
s=socket.socket(socket.AF_UNIX); s.connect(os.path.join(os.path.dirname(os.path.abspath(__file__)),'mon.sock')); time.sleep(.3); s.recv(65536)
for c in sys.argv[1:]:
    s.send((c+'\n').encode()); time.sleep(.5)
