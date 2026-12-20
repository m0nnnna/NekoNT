#!/bin/sh
# Placeholders (VirtualAlloc2 / VirtualFree placeholder flags) keep their address space reserved, and unplaced reservations and views start
# on 64 KB. 64-bit only (VirtualAlloc2 is a 64-bit Chromium path). Needs MinGW-w64.
# usage: tests/placeholder_run.sh <ntlayer> <sysroot>
[ $# = 2 ] || { sed -n 2,4p "$0"; exit 2; }
NT=$1; ROOT=$2; fail=0
src=$(cd "$(dirname "$0")" && pwd)/placeholder.c
d=$(mktemp -d) || exit 1
x86_64-w64-mingw32-gcc -O1 -o "$d/placeholder.exe" "$src" || exit 1
cp "$d/placeholder.exe" "$ROOT/c/" || exit 1
rm -f "$ROOT/c/placeholder.txt"
NT_QUIET=1 NT_WATCHDOG=40 timeout 60 "$NT" "$ROOT" 'C:\placeholder.exe' 'C:\placeholder.txt' > "$d/placeholder.log" 2>&1
if grep -q 'PLACEHOLDER OK' "$ROOT/c/placeholder.txt" 2>/dev/null; then echo "PASS placeholder"
else echo "FAIL placeholder: $(tr -d '\r' < "$ROOT/c/placeholder.txt" 2>/dev/null | head -8 | tr '\n' '|')"; tail -3 "$d/placeholder.log"; fail=1; fi
rm -f "$ROOT/c/placeholder.txt" "$ROOT/c/placeholder.exe"
rm -r "$d"
exit $fail
