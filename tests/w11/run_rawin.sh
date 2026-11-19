#!/bin/sh
# raw input comparison test under ntlayer -> results/rawin_ntlayer.txt  (Windows 11 side: results/rawin_win11.txt, see README)
cd "$(dirname "$0")/../.." && x86_64-w64-mingw32-gcc -O1 -mwindows -o tests/w11/rawin.exe tests/w11/rawin.c -luser32 -lgdi32 -lkernel32 && cp tests/w11/rawin.exe tests/rawin.exe &&
python3 mksysroot.py >/dev/null && NT_QUIET=1 NT_WATCHDOG=60 NT_WIN32K=1 NT_W32K_SESSION=1 timeout 90 ./ntlayer $PWD/sysroot "C:\\windows\\system32\\rawin.exe" "C:\\rawin_out.txt" >/dev/null 2>&1
cp sysroot/c/rawin_out.txt tests/w11/results/rawin_ntlayer.txt; grep -c PASS tests/w11/results/rawin_ntlayer.txt | sed 's/^/pass: /'; grep "FAIL\|SUMMARY" tests/w11/results/rawin_ntlayer.txt
