#!/bin/sh
# Copy a system tree into a release's runtime folder.   usage: tools/copy-runtime.sh <sysroot> <destination, must not exist>
# Links to files are followed (they point into development trees), so only the parts named below are copied, and a link to a folder
# stops the copy: a used tree has dosdevices/z: -> / (the host's whole disk), and following it would put the host's files in the
# release. Also left out: registry.journal, which records what was done in this tree.
set -eu
[ $# = 2 ] || { sed -n 2p "$0" >&2; exit 2; }
src=$1 dst=$2
[ -d "$src/c" ] || { echo "copy-runtime: no system tree in $src" >&2; exit 1; }
[ ! -e "$dst" ] || { echo "copy-runtime: $dst already exists" >&2; exit 1; }
parts='c hives dxvk registry.d registry.db win32k.syms .nekont-image'
for p in $parts; do
    [ -e "$src/$p" ] || [ -L "$src/$p" ] || continue
    linked=$(find "$src/$p" -type l -xtype d)
    if [ -n "$linked" ]; then
        printf 'copy-runtime: links to folders would be followed out of the system tree:\n%s\n' "$linked" >&2
        exit 1
    fi
done
mkdir -p "$dst"
for p in $parts; do
    [ -e "$src/$p" ] || continue
    cp -aL --reflink=auto "$src/$p" "$dst/$p"
done
