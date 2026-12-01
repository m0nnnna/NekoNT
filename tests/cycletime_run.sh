#!/bin/sh
# QueryProcessCycleTime on the caller (pseudo and real handle), 64- and 32-bit.
# Needs MinGW-w64.
# usage: tests/cycletime_run.sh <ntlayer> <sysroot>
[ $# = 2 ] || { sed -n 2,4p "$0"; exit 2; }
NT=$1; ROOT=$2; fail=0
src=$(cd "$(dirname "$0")" && pwd)/cycletime.c
d=$(mktemp -d) || exit 1
x86_64-w64-mingw32-gcc -O1 -o "$d/cycletime.exe" "$src" && i686-w64-mingw32-gcc -O1 -o "$d/cycletime32.exe" "$src" || exit 1
cp "$d/cycletime.exe" "$d/cycletime32.exe" "$ROOT/c/" || exit 1   # not system32: a 32-bit program is redirected from there, and runs itself again
for t in cycletime cycletime32; do
    rm -f "$ROOT/c/$t.txt"
    NT_QUIET=1 NT_WATCHDOG=30 timeout 45 "$NT" "$ROOT" "C:\\$t.exe" "C:\\$t.txt" > "$d/$t.log" 2>&1
    if grep -q 'CYCLETIME OK' "$ROOT/c/$t.txt" 2>/dev/null; then echo "PASS $t"
    else echo "FAIL $t: $(tr -d '\r' < "$ROOT/c/$t.txt" 2>/dev/null | tr '\n' '|')"; fail=1; fi
    rm -f "$ROOT/c/$t.txt"
done
rm -f "$ROOT/c/cycletime.exe" "$ROOT/c/cycletime32.exe"
rm -r "$d"
exit $fail
