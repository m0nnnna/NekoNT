#!/bin/bash
# Provision the Microsoft Visual C++ 2015-2022 runtime (the files vc_redist installs) into a nekoNT sysroot without running the installer.
# usage: manager/tools/vcrt-provision.sh <sysroot-or-prefix dir (holds c/)> <VC_redist.x64.exe> [VC_redist.x86.exe]
#   Get the installers from https://aka.ms/vs/17/release/vc_redist.x64.exe and .../vc_redist.x86.exe (redistributable per the VC++ license).
# The installer is a WiX Burn bundle: its attached container is a cabinet of MSI/cab payloads; the runtime cabs hold "<name>.dll_amd64"
# and "<name>.dll_x86" (plus _arm64, skipped). amd64 goes to Windows/system32, x86 to Windows/SysWOW64. Existing files are not overwritten
# (LiberNT's own ucrtbase stays). The relative paths written are appended to <dir>/provisioned.txt so the manager can top up old prefixes.
# Needs: cabextract.
set -euo pipefail
[ $# -ge 2 ] || { sed -n 2,3p "$0"; exit 2; }
ROOT=$1; shift
command -v cabextract >/dev/null || { echo "cabextract is required"; exit 1; }
win=$(find "$ROOT/c" -maxdepth 1 -iname windows -type d | head -1)
[ -n "$win" ] || { echo "$ROOT/c/Windows not found"; exit 1; }
s32=$(find "$win" -maxdepth 1 -iname system32 -type d | head -1)
wow=$(find "$win" -maxdepth 1 -iname syswow64 -type d | head -1)
tmp=$(mktemp -d); trap 'rm -r "$tmp"' EXIT
man="$ROOT/provisioned.txt"; touch "$man"
n=0
for exe in "$@"; do
  d="$tmp/$(basename "$exe")"; mkdir -p "$d/outer" "$d/in"
  cabextract -q -d "$d/outer" "$exe" >/dev/null 2>&1 || true         # the Burn container; trailing data makes cabextract exit non-zero
  for cab in "$d/outer"/*; do
    cabextract -l "$cab" >/dev/null 2>&1 || continue
    cabextract -q -d "$d/in" "$cab" >/dev/null 2>&1 || true
  done
  for f in "$d/in"/*; do
    [ -f "$f" ] || continue
    b=$(basename "$f")
    case "$b" in *.dll_amd64) dst=$s32; name=${b%_amd64};; *.dll_x86) dst=$wow; name=${b%_x86};; *) continue;; esac
    [ -n "$dst" ] || continue
    if [ -n "$(find "$dst" -maxdepth 1 -iname "$name" | head -1)" ]; then continue; fi
    install -m644 "$f" "$dst/$name"
    rel=${dst#"$ROOT"/}/$name; grep -qxF "$rel" "$man" || echo "$rel" >> "$man"
    n=$((n + 1))
  done
done
echo "provisioned $n VC++ runtime files into $ROOT (list: $man)"
