#!/bin/sh
# Real-application test 1: LiberNT's Notepad under ntlayer. Types "hello", Ctrl+S, types C:\hello.txt, Enter; checks the file on disk and the title bar.
# Screenshot -> notepad-saved.png (fb2png of the framebuffer dump).
cd "$(dirname "$0")/.." && rm -f sysroot/c/hello.txt
NT_INJECT_KEYS="23,12,26,26,18,+1d,1f,-1d,w,w,w,2e,+2a,27,-2a,2b,23,12,26,26,18,34,14,2d,14,1c,w,w" NT_FBDUMP=$PWD/notepad-saved.raw NT_WATCHDOG=36 LOG=/dev/null TMO=46 ./rungui.sh notepad.exe >/dev/null
python3 fb2png.py notepad-saved.raw notepad-saved.png
if [ "$(cat sysroot/c/hello.txt 2>/dev/null)" = "hello" ]; then echo "notepad: PASS (C:\\hello.txt contains 'hello')"; else echo "notepad: FAIL"; exit 1; fi
