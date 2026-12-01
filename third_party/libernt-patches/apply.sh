#!/bin/sh
# Apply NekoNT's patches on top of an upstream LiberNT checkout. Usage: apply.sh [/path/to/LiberNT]  (default ../LiberNT)
# Idempotent: a patch that is already applied is skipped.
set -e
L=${1:-$(dirname "$0")/../../../LiberNT}; L=$(cd "$L" && pwd)
D=$(cd "$(dirname "$0")" && pwd)
# Never let git take a repository around $L for the one to patch: from a folder inside another repository (an unpacked source archive
# under NekoNT's .cache/) git apply skips every file and still succeeds.
GIT_CEILING_DIRECTORIES=$(dirname "$L"); export GIT_CEILING_DIRECTORIES
# 0: every change of patch $2 fits exactly at its stated lines ($1 = -R: is already in). git apply moves a change to any other place with
# the same surrounding lines and calls that success; LiberNT repeats such lines often enough that it lands in another function.
fits() {
    out=$(LC_ALL=C git -C "$L" apply --check -v $1 "$2" 2>&1) || return 1
    case $out in *'offset '*|*'Skipped patch'*) return 1 ;; esac
}
# check them all before changing anything
todo=
for p in "$D"/*.patch; do
    if fits -R "$p"; then echo "already applied $(basename "$p")"
    elif fits '' "$p"; then todo="$todo $(basename "$p")"
    else
        echo "CANNOT apply $(basename "$p"): it does not fit at its stated lines (LiberNT's source differs from the pinned commit?)." >&2
        LC_ALL=C git -C "$L" apply --check -v "$p" 2>&1 | sed 's/^/  /' >&2
        echo "  Nothing was changed. Rebase the patch on this source and check where each change lands." >&2
        exit 1
    fi
done
for n in $todo; do git -C "$L" apply "$D/$n"; echo "applied $n"; done
