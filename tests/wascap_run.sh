#!/bin/sh
# WASAPI microphone capture, 64- and 32-bit, from a test tone (NT_AUDIO_IN=tone) in place of the host microphone. Needs MinGW-w64.
# usage: tests/wascap_run.sh <ntlayer> <sysroot>
[ $# = 2 ] || { sed -n 2,3p "$0"; exit 2; }
NT=$1; ROOT=$2; src=$(cd "$(dirname "$0")" && pwd)/wascap.c; d=$(mktemp -d) || exit 1; fail=0
x86_64-w64-mingw32-gcc -O1 -o "$d/wascap.exe" "$src" -lole32 -lm || exit 1
i686-w64-mingw32-gcc -O1 -o "$d/wascap32.exe" "$src" -lole32 -lm || exit 1
for e in wascap wascap32; do
    cp "$d/$e.exe" "$ROOT/c/$e.exe"
    NT_AUDIO_IN=tone NT_AUDIO=none NT_QUIET=1 NT_WATCHDOG=40 timeout 60 "$NT" "$ROOT" "C:\\$e.exe" > "$d/$e.log" 2>&1
    rm -f "$ROOT/c/$e.exe"
    if grep -q 'SUMMARY [0-9]* pass 0 fail' "$d/$e.log"; then echo "PASS $e ($(grep -a 'captured .* frames' "$d/$e.log" | sed 's/^ *//'))"
    else echo "FAIL $e:"; grep -a -E 'FAIL|captured|endpoints' "$d/$e.log" | head -5; fail=1; fi
done
rm -r "$d"; exit $fail
