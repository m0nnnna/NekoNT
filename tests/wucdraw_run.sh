#!/bin/sh
# Windows.UI.Composition drawn into a layered child window (Teams caption buttons): color and mask brushes over a Direct2D drawing surface. 64-bit; needs win32k.
# Needs MinGW-w64 g++.
# usage: tests/wucdraw_run.sh <ntlayer> <sysroot>
[ $# = 2 ] || { sed -n 2,4p "$0"; exit 2; }
NT=$1; ROOT=$2; fail=0
src=$(cd "$(dirname "$0")" && pwd)/wucdraw.cpp
d=$(mktemp -d) || exit 1
x86_64-w64-mingw32-g++ -O1 -municode -static -o "$d/wucdraw.exe" "$src" -ld2d1 -ld3d11 -ldxgi -lruntimeobject -lole32 -luuid -lgdi32 || exit 1
cp "$d/wucdraw.exe" "$ROOT/c/" || exit 1   # not system32: a 32-bit program is redirected from there, and runs itself again
for t in wucdraw; do
    rm -f "$ROOT/c/$t.txt"
    NT_WIN32K=1 NT_W32K_SESSION=1 NT_QUIET=1 NT_WATCHDOG=40 timeout 60 "$NT" "$ROOT" "C:\\$t.exe" "C:\\$t.txt" > "$d/$t.log" 2>&1
    if grep -q 'WUCDRAW OK' "$ROOT/c/$t.txt" 2>/dev/null; then echo "PASS $t"
    else echo "FAIL $t: $(tr -d '\r' < "$ROOT/c/$t.txt" 2>/dev/null | tr '\n' '|')"; fail=1; fi
    rm -f "$ROOT/c/$t.txt"
done
rm -f "$ROOT/c/wucdraw.exe"
rm -r "$d"
exit $fail
