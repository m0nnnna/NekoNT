#!/bin/sh
# A camera through Media Foundation (enumerate, open, read 10 frames), against nekoNT's test camera (NT_CAMERA=pattern), 64- and 32-bit.
# Needs MinGW-w64 and a prefix with LiberNT's mf.dll (its kernel-streaming camera source).
# usage: tests/camcap_run.sh <ntlayer> <sysroot>
[ $# = 2 ] || { sed -n 2,4p "$0"; exit 2; }
NT=$1; ROOT=$2; src=$(cd "$(dirname "$0")" && pwd)/camcap.c; d=$(mktemp -d) || exit 1; fail=0
x86_64-w64-mingw32-gcc -O1 -o "$d/camcap.exe" "$src" -lmfplat -lmf -lmfreadwrite -lmfuuid -lole32 || exit 1
i686-w64-mingw32-gcc -O1 -o "$d/camcap32.exe" "$src" -lmfplat -lmf -lmfreadwrite -lmfuuid -lole32 || exit 1
for e in camcap camcap32; do
    cp "$d/$e.exe" "$ROOT/c/$e.exe"; NT_CAMERA=pattern NT_QUIET=1 NT_WATCHDOG=40 timeout 60 "$NT" "$ROOT" "C:\\$e.exe" > "$d/$e.log" 2>&1; rm -f "$ROOT/c/$e.exe"
    grep -a -E '^(PASS|FAIL|camera:)' "$d/$e.log" | sed "s/^/$e: /"; grep -q 'SUMMARY OK' "$d/$e.log" || { fail=1; [ -n "$CAMCAP_LOG" ] && cp "$d/$e.log" "$CAMCAP_LOG.$e"; }
done
rm -r "$d"; exit $fail
