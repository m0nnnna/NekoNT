#!/bin/sh
# Host test for tools/check-deps.sh and build.sh (no compile, no download). The system tree cases run a copy of the scripts under a
# folder whose name has spaces, with NEKONT_ONLY=sysroot (only build.sh's system tree step).
cd "$(dirname "$0")/.." || exit 1
R=$(pwd)
T=$(mktemp -d) || exit 1
trap 'rm -rf "${T:?}"' EXIT
fails=0
ok()  { echo "PASS $1"; }
bad() { echo "FAIL $1"; sed 's/^/    /' "$T/out" 2>/dev/null | tail -6; fails=1; }

# a PATH with the basic tools only: no gcc, no 7z
mkdir "$T/bin"
for t in sh dash bash dirname basename sed awk sort tr cat mktemp rm grep head printf env python3 git curl pkg-config wayland-scanner; do
    p=$(command -v "$t") && ln -s "$p" "$T/bin/$t"
done
PATH="$T/bin" sh "$R/tools/check-deps.sh" > "$T/out" 2>&1; st=$?
if [ $st = 1 ] && grep -q '7zip' "$T/out" && grep -q 'build-essential' "$T/out" && grep -q 'sudo apt install' "$T/out"; then ok missing-all-listed; else bad missing-all-listed; fi
PATH="$T/bin" sh "$R/tools/check-deps.sh" --tests > "$T/out" 2>&1
if grep -q 'g++-mingw-w64-x86-64' "$T/out" && ! grep -q 'glslang-tools\|qt6-base-dev' "$T/out"; then ok flags-add-requirements; else bad flags-add-requirements; fi

"$R/build.sh" --bogus > "$T/out" 2>&1; st=$?
if [ $st = 2 ] && grep -q -- '--bogus' "$T/out"; then ok unknown-flag; else bad unknown-flag; fi

C="$T/neko nt"
mkdir -p "$C/third_party" "$C/tools" "$C/tests" "$C/sysroot/c/Windows/system32"
cp "$R/build.sh" "$R/mksysroot.py" "$C/"
cp "$R/third_party/libernt.lock" "$R/third_party/sysroot-required.txt" "$C/third_party/"
cp "$R"/tools/*.sh "$R"/tools/*.py "$C/tools/"
# the copy names no patched-DLL archive, so nothing is ever downloaded (the cases below that need one set their own)
sed -i "s|^OVERLAY_URL=.*|OVERLAY_URL=''|; s|^OVERLAY_SHA256=.*|OVERLAY_SHA256=''|" "$C/third_party/libernt.lock"
. "$R/third_party/libernt.lock"
echo "$LIBERNT_SHA256 none tree3" > "$C/sysroot/.nekont-image"
echo installed > "$C/sysroot/c/keep.txt"
echo new-test > "$C/tests/added.exe"
only() { NEKONT_ONLY=sysroot "$C/build.sh" "$@" > "$T/out" 2>&1; }

if only && [ "$(cat "$C/sysroot/c/keep.txt")" = installed ] && [ ! -e "$C/sysroot/c/Windows/system32/added.exe" ]; then ok matching-tree-kept; else bad matching-tree-kept; fi
if only --tests && [ -f "$C/sysroot/c/Windows/system32/added.exe" ] && [ -f "$C/sysroot/c/keep.txt" ]; then ok tests-copied-into-kept-tree; else bad tests-copied-into-kept-tree; fi

echo "0000 none" > "$C/sysroot/.nekont-image"
if ! only && grep -q -- '--fresh-sysroot' "$T/out" && [ -f "$C/sysroot/c/keep.txt" ]; then ok other-image-stops; else bad other-image-stops; fi
rm "$C/sysroot/.nekont-image"
if ! only && grep -q -- '--fresh-sysroot' "$T/out" && [ -f "$C/sysroot/c/keep.txt" ]; then ok unstamped-tree-stops; else bad unstamped-tree-stops; fi

# --fresh-sysroot: what programs wrote to the registry belongs to the old tree and is set aside (kept), not replayed onto the new one
echo "$LIBERNT_SHA256 none tree3" > "$C/sysroot/.nekont-image"
echo 'old registry writes' > "$C/sysroot/registry.journal"
if only && [ -f "$C/sysroot/registry.journal" ]; then ok kept-tree-keeps-registry; else bad kept-tree-keeps-registry; fi
python3 - "$R" "$C/.cache/libernt/$LIBERNT_SHA256/fs" <<'PY'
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
if only --fresh-sysroot && [ ! -e "$C/sysroot/registry.journal" ] && [ ! -e "$C/sysroot/c/keep.txt" ] &&
   [ "$(cat "$C"/sysroot/registry.journal.old-*)" = 'old registry writes' ] && grep -q 'registry.journal.old' "$T/out"; then ok fresh-tree-sets-registry-aside; else bad fresh-tree-sets-registry-aside; fi

# a kept tree gets its address list rewritten (a newer NekoNT may need more names), but only while win32k.sys is the file it came from
echo "$LIBERNT_SHA256 none tree3" > "$C/sysroot/.nekont-image"
W="$C/sysroot/c/Windows/system32/win32k.sys"; L="$C/sysroot/win32k.syms"
[ "$(wc -l < "$L")" = 8 ] || bad address-list-setup
grep -v co_IntGraphicsCheck "$L" > "$L.old" && mv "$L.old" "$L"
if only && grep -q co_IntGraphicsCheck "$L"; then ok kept-tree-address-list-updated; else bad kept-tree-address-list-updated; fi
printf x >> "$W"; cp "$L" "$T/list.before"
if only && cmp -s "$L" "$T/list.before"; then ok replaced-win32k-not-accepted; else bad replaced-win32k-not-accepted; fi

# a tree an older build.sh made (no network entries; programs may have saved an empty provider list over it) is not kept
echo "$LIBERNT_SHA256 none" > "$C/sysroot/.nekont-image"
if ! only && grep -q -- '--fresh-sysroot' "$T/out" && grep -qi 'older' "$T/out"; then ok older-tree-format-stops; else bad older-tree-format-stops; fi

# a tree made without the patched DLLs is not quietly kept once the lock file names an archive of them
echo "$LIBERNT_SHA256 none tree3" > "$C/sysroot/.nekont-image"
sed -i "s|^OVERLAY_URL=.*|OVERLAY_URL='file:///nonexistent'|; s|^OVERLAY_SHA256=.*|OVERLAY_SHA256='abc123'|" "$C/third_party/libernt.lock"
if ! only && grep -q -- '--fresh-sysroot' "$T/out" && [ -f "$C/sysroot/c/Windows/system32/win32k.sys" ]; then ok tree-without-the-patched-dlls-stops; else bad tree-without-the-patched-dlls-stops; fi

exit $fails
