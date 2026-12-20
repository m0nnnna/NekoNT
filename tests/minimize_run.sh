#!/bin/sh
# A minimized window stays in the viewer's window list, flagged WS_MINIMIZE, and is listed normally again once restored. Needs win32k.
# usage: tests/minimize_run.sh <ntlayer> <sysroot>
[ $# = 2 ] || { sed -n 2,3p "$0"; exit 2; }
NT=$1; ROOT=$2
src=$(cd "$(dirname "$0")" && pwd)/minimize.c
d=$(mktemp -d) || exit 1
x86_64-w64-mingw32-gcc -O1 -o "$d/minimize.exe" "$src" || exit 1
cp "$d/minimize.exe" "$ROOT/c/" || exit 1
NT_WINLOG=1 NT_WIN32K=1 NT_W32K_SESSION=1 NT_QUIET=1 NT_WATCHDOG=40 timeout 60 "$NT" "$ROOT" 'C:\minimize.exe' > "$d/log" 2>&1
rm -f "$ROOT/c/minimize.exe"
# the window's entries in order: shown, minimized (style has 0x20000000), shown again
seq=$(grep -a "\[winlist\]   .* 'minitest'" "$d/log" | sed -E 's/.*style=0x([0-9a-f]+).*/\1/' | while read s; do
    [ $(( 0x$s & 0x20000000 )) -ne 0 ] && echo min || echo shown; done | uniq | tr '\n' ' ')
rm -r "$d"
if [ "$seq" = "shown min shown " ]; then echo "PASS minimize"; else echo "FAIL minimize: listed as: ${seq:-nothing}"; exit 1; fi
