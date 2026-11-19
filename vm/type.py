#!/usr/bin/env python3
# usage: type.py "text"  -- types text into the VM through the monitor (US layout, the characters needed for commands)
import sys, subprocess, os
m = {' ':'spc','\\':'backslash','.':'dot',':':'shift-semicolon','/':'slash','-':'minus','_':'shift-minus','>':'shift-dot'}
here = os.path.dirname(os.path.abspath(__file__))
cmds = []
for ch in sys.argv[1]:
    if ch in m: k = m[ch]
    elif ch.isupper(): k = 'shift-' + ch.lower()
    else: k = ch
    cmds.append('sendkey ' + k)
subprocess.run([os.path.join(here, 'mon.py')] + cmds)
