#!/bin/sh
# Name lookup in a system tree, 64- and 32-bit, in a private network with no way out: lookups go to tests/dns_server.py on loopback.
# Needs the patched DLLs, MinGW-w64 and unprivileged user namespaces.   usage: tests/dns_run.sh <ntlayer> <sysroot>
[ $# = 2 ] || { sed -n 2,3p "$0"; exit 2; }
if [ -z "${DNS_RUN_INSIDE:-}" ]; then   # again, as root of a new user and network namespace (so port 53 can be bound)
    DNS_RUN_INSIDE=1 exec unshare --map-root-user --net -- sh "$0" "$@"
fi
NT=$1; ROOT=$2; fail=0
here=$(cd "$(dirname "$0")" && pwd)
PATH=$PATH:/usr/sbin:/sbin; ip link set lo up || exit 1
d=$(mktemp -d) || exit 1
s32=$(ls -d "$ROOT"/c/[Ww]indows/system32 | head -n 1)
x86_64-w64-mingw32-gcc -O1 -o "$d/dnsprobe.exe" "$here/dnsprobe.c" -lws2_32 && i686-w64-mingw32-gcc -O1 -o "$d/dnsprobe32.exe" "$here/dnsprobe.c" -lws2_32 || exit 1
python3 -I "$here/dns_server.py" "$d/queries" & server=$!
for i in 1 2 3 4 5 6 7 8 9 10; do [ -f "$d/queries.ready" ] && break; sleep 0.2; done
[ -f "$d/queries.ready" ] || { echo "FAIL the test DNS server did not start"; kill $server; exit 1; }
for t in dnsprobe dnsprobe32; do
    cp "$d/$t.exe" "$s32/" || exit 1; rm -f "$ROOT/c/$t.txt"; : > "$d/queries"
    NT_DNS=127.0.0.1 NT_QUIET=1 timeout 90 "$NT" "$ROOT" "C:\\windows\\system32\\$t.exe" "C:\\$t.txt" > "$d/$t.log" 2>&1; status=$?
    if [ $status = 0 ]; then echo "PASS $t"; else echo "FAIL $t (exit $status): $(tr -d '\r' < "$ROOT/c/$t.txt" 2>/dev/null | grep -v ' ok$' | tr '\n' '|' | head -c 300)"; fail=1; fi
    if grep -q '^neko\.test ' "$d/queries" && ! grep -qi '^localhost' "$d/queries"; then echo "PASS $t asks the server for names, never for localhost"
    else echo "FAIL $t server saw: $(sort -u "$d/queries" | tr '\n' ' ' | head -c 200)"; fail=1; fi
    rm -f "$s32/$t.exe" "$ROOT/c/$t.txt"
done
kill $server 2>/dev/null
rm -r "$d"
exit $fail
