#!/bin/sh
# An unmap with an address inside a view must not unmap the view (only its base does). Needs MinGW-w64.
# usage: tests/unmap_inner_run.sh <ntlayer> <sysroot>
[ $# = 2 ] || { sed -n 2,3p "$0"; exit 2; }
NT=$1; ROOT=$2; fail=0
src=$(cd "$(dirname "$0")" && pwd)/unmap_inner.c
d=$(mktemp -d) || exit 1
x86_64-w64-mingw32-gcc -O1 -o "$d/unmap_inner.exe" "$src" || exit 1
cp "$d/unmap_inner.exe" "$ROOT/c/" || exit 1
rm -f "$ROOT/c/unmap_inner.txt"
NT_QUIET=1 NT_WATCHDOG=40 timeout 60 "$NT" "$ROOT" 'C:\unmap_inner.exe' 'C:\unmap_inner.txt' > "$d/run.log" 2>&1
if grep -q 'UNMAP_INNER OK' "$ROOT/c/unmap_inner.txt" 2>/dev/null; then echo "PASS unmap_inner"
else echo "FAIL unmap_inner: $(tr -d '\r' < "$ROOT/c/unmap_inner.txt" 2>/dev/null | tr '\n' '|')"; fail=1; fi
rm -f "$ROOT/c/unmap_inner.txt" "$ROOT/c/unmap_inner.exe"
rm -r "$d"
exit $fail
