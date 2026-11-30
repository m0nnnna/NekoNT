#!/bin/sh
# Test for manager/tools/package-release.sh on a copy of the scripts with fake binaries, a fake cached image and a stand-in cmake:
# the release holds a tree made fresh from the image, nothing from the developer's own used sysroot/, apps/ or seed/.
cd "$(dirname "$0")/.." || exit 1
R=$(pwd)
T=$(mktemp -d) || exit 1
trap 'rm -rf "${T:?}"' EXIT
fails=0
ok()  { echo "PASS $1"; }
bad() { echo "FAIL $1"; tail -6 "$T/log" 2>/dev/null | sed 's/^/    /'; fails=1; }

C="$T/repo copy"
mkdir -p "$C/manager/tools" "$C/third_party" "$C/tools" "$C/tests" "$C/apps/devapp" "$C/seed/c" "$C/gpu/out" \
         "$C/sysroot/c/Users/Default/AppData" "$C/sysroot/registry.d" "$T/bin"
cp "$R/mksysroot.py" "$R/LICENSE" "$C/"
cp "$R/manager/tools/package-release.sh" "$R/manager/tools/nekont" "$C/manager/tools/"
cp "$R/manager/CMakeLists.txt" "$R/manager/catalog.json" "$C/manager/"
cp "$R/third_party/libernt.lock" "$R/third_party/sysroot-required.txt" "$C/third_party/"
cp "$R"/tools/*.sh "$R"/tools/*.py "$C/tools/"
for b in ntlayer ntview-wl ntgpu; do printf '#!/bin/sh\n' > "$C/$b"; chmod +x "$C/$b"; done
printf '#!/bin/sh\nif [ "$1" = --build ]; then mkdir -p "$2"; : > "$2/nekont-manager"; fi\n' > "$T/bin/cmake"; chmod +x "$T/bin/cmake"
# a stand-in patched-DLL archive, already "downloaded" in the cache, so nothing is fetched
sed -i "s|^OVERLAY_URL=.*|OVERLAY_URL='file:///nonexistent/overlay.zip'|; s|^OVERLAY_SHA256=.*|OVERLAY_SHA256='fakeoverlay'|" "$C/third_party/libernt.lock"
mkdir -p "$C/.cache/libernt/fakeoverlay/fs/Windows/system32"; echo 'patched ntdll' > "$C/.cache/libernt/fakeoverlay/fs/Windows/system32/ntdll.dll"
. "$C/third_party/libernt.lock"
python3 - "$R" "$C/.cache/libernt/$LIBERNT_SHA256/fs" <<'PY' || exit 1
import os, sys
R, fs = sys.argv[1:]
sys.path.insert(0, os.path.join(R, 'tests'))
from win32k_syms_test import FAKE_NET_INF, GOOD, make_pe
def put(rel, data):
    p = os.path.join(fs, rel); os.makedirs(os.path.dirname(p), exist_ok=True); open(p, 'wb').write(data)
for l in open(os.path.join(R, 'third_party', 'sysroot-required.txt')):
    if l.startswith('c/'): put(l.strip()[2:], b'stock')
for h in ('system', 'software', 'default', 'sam', 'security'): put('Windows/system32/config/' + h, b'hive')
put('Windows/system32/win32k.sys', make_pe(GOOD))
put('Windows/inf/nettcpip.inf', FAKE_NET_INF)
PY
echo 'PRIVATE browser cookie' > "$C/sysroot/c/Users/Default/AppData/cookies"
echo 'PRIVATE app' > "$C/apps/devapp/app.txt"
echo 'PRIVATE seed' > "$C/seed/c/seed.txt"
echo 'PRIVATE test program' > "$C/tests/dev.exe"
echo 'com registrations' > "$C/sysroot/registry.d/regsvr.db"

if (PATH="$T/bin:$PATH" "$C/manager/tools/package-release.sh" 9.9) > "$T/log" 2>&1; then ok package-made; else bad package-made; fi
mkdir "$T/x"; tar -C "$T/x" -xzf "$C/dist/nekont-9.9-linux-x86_64.tar.gz" 2>> "$T/log"
RT="$T/x/nekont-9.9/share/nekont/runtime"
if [ -f "$RT/c/Windows/system32/ntdll.dll" ] && [ -z "$(grep -rl PRIVATE "$T/x")" ]; then ok nothing-from-the-developers-trees; else bad nothing-from-the-developers-trees; fi
if [ "$(cat "$RT/c/Windows/system32/ntdll.dll" 2>/dev/null)" = 'patched ntdll' ]; then ok release-carries-the-patched-dlls; else bad release-carries-the-patched-dlls; fi
if [ -f "$RT/registry.d/regsvr.db" ] && [ -f "$RT/win32k.syms" ] && [ -f "$RT/hives/system" ]; then ok runtime-complete; else bad runtime-complete; fi
if [ "$(cat "$C/sysroot/c/Users/Default/AppData/cookies")" = 'PRIVATE browser cookie' ] && [ -z "$(ls -d "$C"/dist/tree* 2>/dev/null)" ]; then ok developers-tree-untouched-no-leftovers; else bad developers-tree-untouched-no-leftovers; fi
exit $fails
