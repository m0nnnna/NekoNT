#!/bin/sh
# Host test for the patched-DLL overlay: fetch-libernt.sh --overlay and mksysroot.py --overlay, with a fake image and overlay.
cd "$(dirname "$0")/.." || exit 1
R=$(pwd)
T=$(mktemp -d) || exit 1
trap 'rm -rf "${T:?}"' EXIT
fails=0
ok()  { echo "PASS $1"; }
bad() { echo "FAIL $1"; sed 's/^/    /' "$T/err" 2>/dev/null | tail -5; fails=1; }

# fake image (the same shape tests/mksysroot_test.py uses) and a fake overlay archive
python3 - "$R" "$T" <<'EOF' || exit 1
import os, sys, zipfile
R, T = sys.argv[1:]
sys.path.insert(0, os.path.join(R, 'tests'))
from win32k_syms_test import FAKE_NET_INF, GOOD, make_pe
def put(rel, data):
    p = os.path.join(T, 'image', rel)
    os.makedirs(os.path.dirname(p), exist_ok=True)
    open(p, 'wb').write(data)
for l in open(os.path.join(R, 'third_party', 'sysroot-required.txt')):
    if l.startswith('c/'): put(l.strip()[2:], b'stock')
for h in ('system', 'software', 'default', 'sam', 'security'): put('Windows/system32/config/' + h, b'hive')
put('Windows/system32/win32k.sys', make_pe(GOOD))
put('Windows/inf/nettcpip.inf', FAKE_NET_INF)
with zipfile.ZipFile(os.path.join(T, 'overlay.zip'), 'w') as z:
    z.writestr('Windows/system32/ntdll.dll', 'patched 64')
    z.writestr('Windows/SysWOW64/kernel32.dll', 'patched 32')
    z.writestr('Windows/system32/combase.dll', 'com')
    put('Windows/system32/combase.dll', b'stock')
    for arch in ('system32', 'SysWOW64'):
        z.writestr('Windows/' + arch + '/windows.security.authorization.appcapabilityaccess.dll', 'appcap')
    z.writestr('SOURCE.txt', 'where it came from')
EOF
SHA=$(sha256sum "$T/overlay.zip" | cut -d' ' -f1)
lock() {   # overlay url, overlay sha
    printf "LIBERNT_URL='x'\nLIBERNT_ASSET='x'\nLIBERNT_SHA256='x'\nLIBERNT_COMMIT='x'\nOVERLAY_URL='%s'\nOVERLAY_SHA256='%s'\n" "$1" "$2" > "$T/lock"
}
fetch() { sh "$R/tools/fetch-libernt.sh" --overlay "$T/lock" "$1" > "$T/out" 2> "$T/err"; }

lock '' ''
if fetch "$T/c0" && [ ! -s "$T/out" ] && [ ! -e "$T/c0" ]; then ok unpublished-overlay-is-nothing; else bad unpublished-overlay-is-nothing; fi

lock "file://$T/overlay.zip" "$SHA"
if fetch "$T/c1" && O=$(cat "$T/out") && [ -f "$O/Windows/system32/ntdll.dll" ]; then ok overlay-fetched; else bad overlay-fetched; O=; fi

lock "file://$T/overlay.zip" 0000000000000000000000000000000000000000000000000000000000000000
if ! fetch "$T/c2" && grep -qi checksum "$T/err" && [ ! -s "$T/out" ]; then ok overlay-wrong-checksum-stops; else bad overlay-wrong-checksum-stops; fi

tree() { python3 "$R/mksysroot.py" --image "$T/image" --out "$T/sysroot" "$@" > "$T/out" 2> "$T/err"; }
if tree --overlay "$O" && [ "$(cat "$T/sysroot/c/Windows/system32/ntdll.dll")" = 'patched 64' ] &&
   [ "$(cat "$T/sysroot/c/Windows/SysWOW64/kernel32.dll")" = 'patched 32' ] &&
   [ "$(cat "$T/sysroot/c/Windows/SysWOW64/ntdll.dll")" = stock ] && [ ! -e "$T/sysroot/c/SOURCE.txt" ]; then ok overlay-laid-over-image; else bad overlay-laid-over-image; fi

if grep -q '00000134-' "$T/sysroot/registry.d/65-stream.db" &&
   grep -q 'Wow6432Node.*AppCapability' "$T/sysroot/registry.d/66-appcap.db" &&
   [ -s "$T/sysroot/c/Windows/SysWOW64/windows.security.authorization.appcapabilityaccess.dll" ]; then
    ok overlay-registers-streams-and-appcap
else bad overlay-registers-streams-and-appcap; fi
mkdir -p "$T/bad/Windows/system32"; echo x > "$T/bad/Windows/system32/nosuch.dll"
if ! tree --overlay "$T/bad" && grep -q 'nosuch.dll' "$T/err"; then ok unknown-overlay-file-stops; else bad unknown-overlay-file-stops; fi

mkdir -p "$T/empty"
if ! tree --overlay "$T/empty" && grep -qi 'no files' "$T/err"; then ok empty-overlay-stops; else bad empty-overlay-stops; fi

exit $fails
