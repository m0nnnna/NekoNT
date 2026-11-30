#!/bin/sh
# Host test for tools/copy-runtime.sh: a release's runtime holds only the system tree, never the host files a used tree links to
# (ntlayer makes sysroot/dosdevices/z: -> / on its first run) or what running it left behind.
cd "$(dirname "$0")/.." || exit 1
R=$(pwd)
T=$(mktemp -d) || exit 1
trap 'rm -rf "${T:?}"' EXIT
fails=0
ok()  { echo "PASS $1"; }
bad() { echo "FAIL $1"; sed 's/^/    /' "$T/err" 2>/dev/null | tail -5; fails=1; }

S="$T/sys root"
mkdir -p "$T/host-home" "$T/dev-tree" "$S/c/Windows/system32" "$S/hives" "$S/dxvk/x64" "$S/dosdevices" "$S/registry.d"
echo 'host secret' > "$T/host-home/secret.txt"
echo dll > "$T/dev-tree/d3d9.dll"
echo ntdll > "$S/c/Windows/system32/ntdll.dll"
echo hive > "$S/hives/system"
echo syms > "$S/win32k.syms"
echo stamp > "$S/.nekont-image"
echo reg > "$S/registry.d/a.db"
echo 'what this user did' > "$S/registry.journal"
ln -s "$T/dev-tree/d3d9.dll" "$S/dxvk/x64/d3d9.dll"          # a link to a file in a development tree: shipped as the file
ln -s "$T/host-home" "$S/dosdevices/z:"                      # stands in for z: -> /
copy() { sh "$R/tools/copy-runtime.sh" "$S" "$1" 2> "$T/err"; }

O="$T/out runtime"
if copy "$O" && [ -z "$(grep -rl 'host secret' "$O")" ] && [ ! -e "$O/dosdevices" ]; then ok no-host-files; else bad no-host-files; fi
if [ ! -e "$O/registry.journal" ]; then ok no-user-registry-changes; else bad no-user-registry-changes; fi
if [ "$(cat "$O/c/Windows/system32/ntdll.dll")" = ntdll ] && [ -f "$O/hives/system" ] && [ -f "$O/win32k.syms" ] && [ -f "$O/registry.d/a.db" ] &&
   [ -f "$O/.nekont-image" ] && [ -f "$O/dxvk/x64/d3d9.dll" ] && [ ! -L "$O/dxvk/x64/d3d9.dll" ]; then ok system-tree-shipped; else bad system-tree-shipped; fi

ln -s "$T/host-home" "$S/c/Windows/linked-folder"            # any link to a folder could reach anywhere: refuse
if ! copy "$T/out2" && grep -q 'linked-folder' "$T/err" && [ ! -e "$T/out2" ]; then ok folder-link-in-tree-stops; else bad folder-link-in-tree-stops; fi

exit $fails
