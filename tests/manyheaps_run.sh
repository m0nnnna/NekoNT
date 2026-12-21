#!/bin/sh
# More than 128 private heaps work and are listed, 64- and 32-bit. Needs MinGW-w64 and a sysroot with LiberNT's ntdll.
# usage: tests/manyheaps_run.sh <ntlayer> <sysroot>
[ $# = 2 ] || { sed -n 2,3p "$0"; exit 2; }
NT=$1; ROOT=$2; src=$(cd "$(dirname "$0")" && pwd)/manyheaps.c; d=$(mktemp -d) || exit 1; fail=0
x86_64-w64-mingw32-gcc -O1 -o "$d/mheap.exe" "$src" || exit 1
i686-w64-mingw32-gcc -O1 -o "$d/mheap32.exe" "$src" || exit 1
for e in mheap mheap32; do
    cp "$d/$e.exe" "$ROOT/c/$e.exe"; NT_QUIET=1 NT_WATCHDOG=30 timeout 45 "$NT" "$ROOT" "C:\\$e.exe" > "$d/$e.log" 2>&1; rm -f "$ROOT/c/$e.exe"
    grep -a -E '^(PASS|FAIL)' "$d/$e.log" | sed "s/^/$e: /"
    grep -q 'SUMMARY OK' "$d/$e.log" || { fail=1; echo "$e: FAIL ($(grep -a -c 'Assertion failed' "$d/$e.log") assertion failures)"; }
done
rm -r "$d"; exit $fail
