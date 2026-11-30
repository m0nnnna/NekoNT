#!/bin/sh
# Copy newly built Windows test programs (tests/*.exe) into the existing system tree, without remaking it (which erases sysroot/c).
cd "$(dirname "$0")/.." || exit 1
s32=$(ls -d sysroot/c/[Ww]indows/system32 2>/dev/null | head -n 1)
[ -n "$s32" ] || { echo "add_to_tree: no system tree in sysroot/: run ./build.sh --tests first" >&2; exit 1; }
for f in tests/*.exe; do if [ -f "$f" ]; then cp "$f" "$s32/" || exit 1; fi; done
