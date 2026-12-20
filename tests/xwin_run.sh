#!/bin/sh
# Two processes share one window station with NT_SESSION=1: the child process finds the first process's window (IsWindow, owner pid/tid),
# makes it its parent, posts and sends it messages. Needs MinGW-w64.
# usage: tests/xwin_run.sh <ntlayer> <sysroot>
[ $# = 2 ] || { sed -n 2,4p "$0"; exit 2; }
NT=$1; ROOT=$2; fail=0
src=$(cd "$(dirname "$0")" && pwd)/xwin.c
d=$(mktemp -d) || exit 1
x86_64-w64-mingw32-gcc -O1 -o "$d/xw.exe" "$src" -luser32 || exit 1
cp "$d/xw.exe" "$ROOT/c/xw.exe" || exit 1
rm -f "$ROOT"/c/xw_a.txt "$ROOT"/c/xw_b.txt "$ROOT"/c/xw.txt
NT_SESSION=1 NT_QUIET=1 NT_WIN32K=1 NT_W32K_SESSION=1 NT_WATCHDOG=80 timeout 90 "$NT" "$ROOT" 'C:\xw.exe' > "$d/run.log" 2>&1
b=$(tr -d '\r' < "$ROOT/c/xw_b.txt" 2>/dev/null); a=$(tr -d '\r' < "$ROOT/c/xw_a.txt" 2>/dev/null)
chk() { if echo "$2" | grep -q "$3"; then echo "PASS xwin $1"; else echo "FAIL xwin $1: $2" | tr '\n' '|'; echo; fail=1; fi; }
chk "IsWindow of another process's window" "$b" 'IsWindow=1'
chk "SetParent onto it" "$b" 'ancestor=\(.*\) want=\1'
chk "SendMessageTimeout result" "$b" 'result=99'
chk "sent message arrived" "$a" 'sent WM_USER+8 wparam=43'
chk "posted message arrived" "$a" 'posted WM_USER+7 wparam=42'
chk "WM_COPYDATA result" "$b" 'CopyData result=55'
chk "WM_COPYDATA contents" "$a" 'copydata id=7 len=11 text=hello-copy'
chk "GetWindowText" "$b" '^GetWindowText=a$'
chk "WM_GETTEXT" "$b" '^WM_GETTEXT=a$'
chk "WM_SETTEXT" "$b" 'after WM_SETTEXT=renamed'
chk "WM_WINDOWPOSCHANGING from another process" "$a" 'windowposchanging x=5 y=6 cx=321 cy=234'
chk "its change comes back" "$b" 'after SetWindowPos width=333 height=234'
chk "window property" "$b" 'prop=1234'
chk "registered message" "$a" 'got registered message'
chk "clipboard" "$a" 'clipboard=clip-from-b'
rm -f "$ROOT"/c/xw_a.txt "$ROOT"/c/xw_b.txt "$ROOT"/c/xw.txt "$ROOT/c/xw.exe"
rm -r "$d"
exit $fail
