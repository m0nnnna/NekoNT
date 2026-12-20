#!/bin/sh
# Keyboard input reaches a WebView2 page: the browser's window is a child window of the host's, in another process. Needs the
# WebView2 runtime in the prefix and MinGW-w64; runs through the nekont launcher (one shared session, NT_SESSION=1).
# Before win32k let the session's first process attach input queues and kept each attached thread to its own keys, the typed
# text never arrived (Teams' sign-in window took no keyboard input).
# usage: tests/wv2kbd_run.sh <nekont launcher> <prefix>
[ $# = 2 ] || { sed -n 2,6p "$0"; exit 2; }
NEKONT=$1; ROOT=$2
src=$(cd "$(dirname "$0")" && pwd)/wv2kbd.c
d=$(mktemp -d) || exit 1
x86_64-w64-mingw32-gcc -O1 -o "$d/wv2kbd.exe" "$src" -lole32 -luser32 -luuid || exit 1
cp "$d/wv2kbd.exe" "$ROOT/c/" || exit 1
timeout 100 "$NEKONT" -v 'C:\wv2kbd.exe' > "$d/run.log" 2>&1
if grep -q '^PASS' "$d/run.log"; then echo "PASS wv2kbd typed text arrived"; fail=0
else echo "FAIL wv2kbd: $(grep -a -E '^(value|FAIL|host got|controller|environment)' "$d/run.log" | head -8 | tr '\n' '|')"; fail=1; fi
rm -f "$ROOT/c/wv2kbd.exe"
rm -r "$d"
exit $fail
