#!/bin/sh
# Hooks (global DLL hook, WinEvent, low-level keyboard) and DDE between two processes with NT_SESSION=1. Needs MinGW-w64.
# usage: tests/xhook_run.sh <ntlayer> <sysroot>
[ $# = 2 ] || { sed -n 2,3p "$0"; exit 2; }
NT=$1; ROOT=$2; fail=0
src=$(cd "$(dirname "$0")" && pwd)/xhook.c
d=$(mktemp -d) || exit 1
x86_64-w64-mingw32-gcc -O1 -o "$d/xhook.exe" "$src" -luser32 || exit 1
x86_64-w64-mingw32-gcc -O1 -shared -DHOOKDLL -o "$d/xhook.dll" "$src" -luser32 || exit 1
cp "$d/xhook.exe" "$d/xhook.dll" "$ROOT/c/" || exit 1
rm -f "$ROOT"/c/xh_*.txt
NT_SESSION=1 NT_QUIET=1 NT_WIN32K=1 NT_W32K_SESSION=1 NT_WATCHDOG=80 timeout 90 "$NT" "$ROOT" 'C:\xhook.exe' > "$d/run.log" 2>&1
a=$(tr -d '\r' < "$ROOT/c/xh_a.txt" 2>/dev/null); b=$(tr -d '\r' < "$ROOT/c/xh_b.txt" 2>/dev/null); h=$(tr -d '\r' < "$ROOT/c/xh_hook.txt" 2>/dev/null)
bpid=$(echo "$b" | sed -n 's/^B pid=//p')
chk() { if echo "$2" | grep -q "$3"; then echo "PASS xhook $1"; else echo "FAIL xhook $1: $2" | tr '\n' '|'; echo; fail=1; fi; }
chk "hooks installed" "$a" 'set getmsg=1 ll=1 winevent=1'
chk "global DLL hook runs in the other process" "$h" "pid=${bpid:-none}\$"
chk "WinEvent from the other process" "$a" '^events=[1-9]'
chk "low-level keyboard hook sees its input" "$a" '^keys=[1-9]'
chk "DDE connect" "$b" 'DdeConnect=1'
chk "DDE request" "$b" 'DdeRequest=dde-reply'
chk "DDE execute" "$a" 'got execute \[run\]'
rm -f "$ROOT"/c/xh_*.txt "$ROOT/c/xhook.exe" "$ROOT/c/xhook.dll"
rm -r "$d"
exit $fail
