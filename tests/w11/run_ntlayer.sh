#!/bin/sh
# runs the comparison test under ntlayer; results go to results/ntlayer.txt (overwritten in place)
cd "$(dirname "$0")/../.." && ./tests/w11/build.sh && python3 mksysroot.py >/dev/null && mkdir -p tests/w11/results &&
NT_QUIET=1 NT_WATCHDOG=40 NT_WIN32K=1 NT_W32K_SESSION=1 timeout 60 ./ntlayer $PWD/sysroot "C:\\windows\\system32\\w11_api.exe" "C:\\w11_out.txt" >/dev/null 2>&1 && cp sysroot/c/w11_out.txt tests/w11/results/ntlayer.txt
cat tests/w11/results/ntlayer.txt | grep -c "PASS" | sed 's/^/pass: /'; grep "FAIL\|SUMMARY\|note" tests/w11/results/ntlayer.txt
