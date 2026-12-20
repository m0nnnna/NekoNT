#!/bin/sh
# Networking in a system tree, 64- and 32-bit, over loopback only. With --patched also what needs the patched DLLs: the msafd fix, and
# name lookup (tests/dns_run.sh, in a private network).
# Needs MinGW-w64.   usage: tests/net_run.sh [--patched] <ntlayer> <sysroot>
patched=; if [ "${1:-}" = --patched ]; then patched=1; shift; fi
[ $# = 2 ] || { sed -n 2,4p "$0"; exit 2; }
NT=$1; ROOT=$2; fail=0
here=$(cd "$(dirname "$0")" && pwd)
d=$(mktemp -d) || exit 1
s32=$(ls -d "$ROOT"/c/[Ww]indows/system32 | head -n 1)
progs="netloop evsrv"; [ -n "$patched" ] && progs="netloop evsrv wsaaddr"
for p in $progs; do
    x86_64-w64-mingw32-gcc -O1 -o "$d/$p.exe" "$here/$p.c" -lws2_32 -liphlpapi && i686-w64-mingw32-gcc -O1 -o "$d/${p}32.exe" "$here/$p.c" -lws2_32 -liphlpapi || exit 1
    for t in $p ${p}32; do
        cp "$d/$t.exe" "$s32/" || exit 1; rm -f "$ROOT/c/$t.txt"
        NT_QUIET=1 timeout 60 "$NT" "$ROOT" "C:\\windows\\system32\\$t.exe" "C:\\$t.txt" > "$d/$t.log" 2>&1; status=$?
        if [ $status = 0 ]; then echo "PASS $t"; else echo "FAIL $t (exit $status): $(tr -d '\r' < "$ROOT/c/$t.txt" 2>/dev/null | grep -v ' ok$' | tr '\n' '|' | head -c 250)"; fail=1; fi
        rm -f "$s32/$t.exe" "$ROOT/c/$t.txt"
    done
done
rm -r "$d"
if [ -n "$patched" ]; then sh "$here/dns_run.sh" "$NT" "$ROOT" || fail=1; fi
exit $fail
