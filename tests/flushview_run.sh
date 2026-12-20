#!/bin/sh
# A read-write file view: FlushViewOfFile succeeds, view and file writes see each other (SQLite memory-mapped I/O), 64- and 32-bit.
# Needs MinGW-w64.
# usage: tests/flushview_run.sh <ntlayer> <sysroot>
[ $# = 2 ] || { sed -n 2,4p "$0"; exit 2; }
NT=$1; ROOT=$2; fail=0
src=$(cd "$(dirname "$0")" && pwd)/flushview.c
d=$(mktemp -d) || exit 1
x86_64-w64-mingw32-gcc -O1 -municode -o "$d/flushview.exe" "$src" && i686-w64-mingw32-gcc -O1 -municode -o "$d/flushview32.exe" "$src" || exit 1
cp "$d/flushview.exe" "$d/flushview32.exe" "$ROOT/c/" || exit 1   # not system32: a 32-bit program is redirected from there, and runs itself again
for t in flushview flushview32; do
    rm -f "$ROOT/c/$t.txt"
    NT_QUIET=1 NT_WATCHDOG=40 timeout 60 "$NT" "$ROOT" "C:\\$t.exe" "C:\\$t.txt" > "$d/$t.log" 2>&1
    if grep -q 'FLUSHVIEW OK' "$ROOT/c/$t.txt" 2>/dev/null; then echo "PASS $t"
    else echo "FAIL $t: $(tr -d '\r' < "$ROOT/c/$t.txt" 2>/dev/null | tr '\n' '|')"; fail=1; fi
    rm -f "$ROOT/c/$t.txt"
done
rm -f "$ROOT/c/flushview.exe" "$ROOT/c/flushview32.exe"
rm -r "$d"
exit $fail
