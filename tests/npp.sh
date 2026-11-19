#!/bin/sh
# Real-application test 2: Notepad++ 8.9.9.1 portable (apps/npp, downloaded from the official GitHub release) under ntlayer.
# Types "hello", Ctrl+S, types C:\nppout.txt, Enter; checks the file on disk. Screenshot -> npp-saved.png. Needs apps/npp (see README) and `./regsvr.sh` once.
cd "$(dirname "$0")/.." && python3 mksysroot.py >/dev/null && rm -f sysroot/c/nppout.txt
NT_FBDUMP=$PWD/npp-saved.raw NT_INJECT_KEYS="w,w,23,12,26,26,18,+1d,1f,-1d,w,w,w,w,w,w,w,w,+1d,1e,-1d,2e,+2a,27,-2a,2b,31,19,19,18,16,14,34,14,2d,14,1c,w,w,w" NT_WIN32K=1 NT_W32K_SESSION=1 NT_QUIET=1 NT_WATCHDOG=80 timeout 95 ./ntlayer $PWD/sysroot 'C:\npp\notepad++.exe' >/dev/null 2>&1
python3 fb2png.py npp-saved.raw npp-saved.png
if [ "$(cat sysroot/c/nppout.txt 2>/dev/null)" = "hello" ]; then echo "notepad++: PASS (nppout.txt on C: contains 'hello')"; else echo "notepad++: FAIL"; exit 1; fi
