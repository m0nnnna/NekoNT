#!/bin/sh
# Web Account Manager: the Microsoft account provider opens its sign-in window, login.live.com answers a bad scope with an HTTP
# redirect to the broker URI (ms-appx-web://), and the error reaches the WinRT caller as a provider error. Needs the network, a
# prefix with windows.security.authentication.web.core registered and an HTML engine for the WebBrowser control, and MinGW-w64.
# Runs through the nekont launcher, which sets up the session and the viewer the window needs.
# usage: tests/wam_run.sh <nekont launcher> <prefix>
[ $# = 2 ] || { sed -n 2,6p "$0"; exit 2; }
NEKONT=$1; ROOT=$2
src=$(cd "$(dirname "$0")" && pwd)/wam.c
d=$(mktemp -d) || exit 1
x86_64-w64-mingw32-gcc -O1 -o "$d/wam.exe" "$src" || exit 1
cp "$d/wam.exe" "$ROOT/c/" || exit 1
timeout 120 "$NEKONT" -v 'C:\wam.exe' > "$d/wam.log" 2>&1
if grep -q '^PASS' "$d/wam.log" && ! grep -q '^FAIL' "$d/wam.log"; then echo "PASS wam"; fail=0
else echo "FAIL wam: $(grep -a -E '^(status|error|FAIL|async)' "$d/wam.log" | tr '\n' '|')"; fail=1; fi
# offline: a local page in the sign-in window; switching away and back, typed keys must reach the page
url="data:text/html,<title>ready</title><input id=i style='width:90%25;font-size:20px' oninput='document.title=\"ready \"%2Bthis.value'>"
NTENV_NEKONT_WAM_TEST_URL=$url timeout 120 "$NEKONT" -v 'C:\wam.exe' > "$d/wamkbd.log" 2>&1
if [ "$(grep -c '^PASS' "$d/wamkbd.log")" -ge 2 ] && ! grep -q '^FAIL' "$d/wamkbd.log"; then echo "PASS wam keyboard after switching windows"
else echo "FAIL wam keyboard: $(grep -a -E '^(status|error|FAIL|focus)' "$d/wamkbd.log" | tr '\n' '|')"; fail=1; fi
rm -f "$ROOT/c/wam.exe"
rm -r "$d"
exit $fail
