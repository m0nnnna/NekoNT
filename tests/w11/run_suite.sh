#!/bin/sh
# run one comparison test under ntlayer -> tests/w11/results/<name>_ntlayer.txt   usage: run_suite.sh fileops|hooks|shellpaths|rawin
n=$1; cd "$(dirname "$0")/../.." || exit 1
x86_64-w64-mingw32-gcc -O1 -mwindows -o tests/w11/$n.exe tests/w11/$n.c -luser32 -lgdi32 -lshell32 -lkernel32 -lole32 -luuid -ldxguid 2>/dev/null || x86_64-w64-mingw32-gcc -O1 -mconsole -o tests/w11/$n.exe tests/w11/$n.c -luser32 -lkernel32 || exit 1
cp tests/w11/$n.exe tests/$n.exe; python3 mksysroot.py >/dev/null
rm -f sysroot/c/${n}_out.txt; NT_QUIET=1 NT_WATCHDOG=60 NT_WIN32K=1 NT_W32K_SESSION=1 timeout 90 ./ntlayer $PWD/sysroot "C:\\windows\\system32\\$n.exe" "C:\\${n}_out.txt" >/dev/null 2>&1
cp sysroot/c/${n}_out.txt tests/w11/results/${n}_ntlayer.txt; echo "$n: pass $(grep -c ' PASS ' tests/w11/results/${n}_ntlayer.txt)"; grep "FAIL\|SUMMARY\|note" tests/w11/results/${n}_ntlayer.txt
