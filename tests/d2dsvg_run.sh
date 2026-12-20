#!/bin/sh
# Direct2D SVG documents (Teams title-bar icons) drawn into a WIC bitmap, 64-bit (the C++ SDK headers need g++; no 32-bit g++ here). Needs win32k: the WIC target makes a D3D device.
# Needs MinGW-w64 g++.
# usage: tests/d2dsvg_run.sh <ntlayer> <sysroot>
[ $# = 2 ] || { sed -n 2,4p "$0"; exit 2; }
NT=$1; ROOT=$2; fail=0
src=$(cd "$(dirname "$0")" && pwd)/d2dsvg.cpp
d=$(mktemp -d) || exit 1
x86_64-w64-mingw32-g++ -O1 -municode -static -o "$d/d2dsvg.exe" "$src" -ld2d1 -lole32 -lshlwapi -lwindowscodecs -luuid || exit 1
cp "$d/d2dsvg.exe" "$ROOT/c/" || exit 1   # not system32: a 32-bit program is redirected from there, and runs itself again
for t in d2dsvg; do
    rm -f "$ROOT/c/$t.txt"
    NT_WIN32K=1 NT_W32K_SESSION=1 NT_QUIET=1 NT_WATCHDOG=40 timeout 60 "$NT" "$ROOT" "C:\\$t.exe" "C:\\$t.txt" > "$d/$t.log" 2>&1
    if grep -q 'D2DSVG OK' "$ROOT/c/$t.txt" 2>/dev/null; then echo "PASS $t"
    else echo "FAIL $t: $(tr -d '\r' < "$ROOT/c/$t.txt" 2>/dev/null | tr '\n' '|')"; fail=1; fi
    rm -f "$ROOT/c/$t.txt"
done
rm -f "$ROOT/c/d2dsvg.exe"
rm -r "$d"
exit $fail
