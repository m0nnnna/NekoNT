#!/bin/sh
# kernel32's app-package functions (WebView2 imports them), 64- and 32-bit, in a program with no package identity.
# Needs MinGW-w64.
# usage: tests/pkgname_run.sh <ntlayer> <sysroot>
[ $# = 2 ] || { sed -n 2,4p "$0"; exit 2; }
NT=$1; ROOT=$2; fail=0
src=$(cd "$(dirname "$0")" && pwd)/pkgname.c
d=$(mktemp -d) || exit 1
s32=$(ls -d "$ROOT"/c/[Ww]indows/system32 | head -n 1)
x86_64-w64-mingw32-gcc -O1 -o "$d/pkgname.exe" "$src" && i686-w64-mingw32-gcc -O1 -o "$d/pkgname32.exe" "$src" || exit 1
cp "$d/pkgname.exe" "$d/pkgname32.exe" "$s32/" || exit 1
for t in pkgname pkgname32; do
    rm -f "$ROOT/c/$t.txt"
    NT_QUIET=1 NT_WATCHDOG=20 timeout 40 "$NT" "$ROOT" "C:\\windows\\system32\\$t.exe" "C:\\$t.txt" > "$d/$t.log" 2>&1
    if grep -q 'PKGNAME OK' "$ROOT/c/$t.txt" 2>/dev/null; then echo "PASS $t"
    else echo "FAIL $t: $(tr -d '\r' < "$ROOT/c/$t.txt" 2>/dev/null | tr '\n' '|')"; fail=1; fi
    rm -f "$ROOT/c/$t.txt"
done
rm -f "$s32/pkgname.exe" "$s32/pkgname32.exe"
rm -r "$d"
exit $fail
