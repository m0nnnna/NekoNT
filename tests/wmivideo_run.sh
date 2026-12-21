#!/bin/sh
# WMI Win32_VideoController lists the display adapter (Teams' calling engine asks before it sets up devices). Needs MinGW-w64 and a
# prefix with the cfgmgr32 from LiberNT 88dc2c41f6b (third_party/libernt-patches 0007).
# usage: tests/wmivideo_run.sh <ntlayer> <sysroot>
[ $# = 2 ] || { sed -n 2,4p "$0"; exit 2; }
NT=$1; ROOT=$2; src=$(cd "$(dirname "$0")" && pwd)/wmivideo.c; d=$(mktemp -d) || exit 1
x86_64-w64-mingw32-gcc -O1 -municode -o "$d/wmivideo.exe" "$src" -lole32 -loleaut32 -lwbemuuid -luuid || exit 1
cp "$d/wmivideo.exe" "$ROOT/c/wmivideo.exe"; NT_QUIET=1 NT_WATCHDOG=40 timeout 60 "$NT" "$ROOT" 'C:\wmivideo.exe' > "$d/out.log" 2>&1; rm -f "$ROOT/c/wmivideo.exe"
grep -a '^WMIVIDEO' "$d/out.log"; grep -q 'WMIVIDEO OK' "$d/out.log"; r=$?; rm -r "$d"; exit $r
