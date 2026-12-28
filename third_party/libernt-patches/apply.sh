#!/bin/sh
# Preflight the ordered series in a temporary copy of just the affected files.
# Later patches may modify lines introduced by earlier ones.
set -eu
L=${1:-$(dirname "$0")/../../../LiberNT}
L=$(cd "$L" && pwd)
D=$(cd "$(dirname "$0")" && pwd)
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT
export LC_ALL=C
export GIT_CEILING_DIRECTORIES="$(dirname "$L"):$(dirname "$tmp")"
sed -n 's|^--- a/||p;s|^+++ b/||p' "$D"/*.patch | sort -u |
while IFS= read -r file; do
    if [ -f "$L/$file" ]; then
        mkdir -p "$tmp/$(dirname "$file")"
        cp "$L/$file" "$tmp/$file"
    fi
done

# Undo applied patches in reverse order in the copy, then verify forward
# application at exact line numbers. Repeated code can accept a wrong offset.
fits() {
    out=$(git -C "$tmp" apply --check -v $1 "$2" 2>&1) || return 1
    case $out in *'offset '*|*'Skipped patch'*) return 1 ;; esac
}
reverse=
for p in "$D"/*.patch; do reverse="$(basename "$p") $reverse"; done
for n in $reverse; do
    if fits -R "$D/$n"; then
        git -C "$tmp" apply -R "$D/$n"
        touch "$tmp/.applied-$n"
    fi
done
for p in "$D"/*.patch; do
    if ! fits '' "$p"; then
        echo "CANNOT apply $(basename "$p") at its stated lines. Nothing was changed." >&2
        git -C "$tmp" apply --check -v "$p" >&2 || true
        exit 1
    fi
    git -C "$tmp" apply "$p"
done
for p in "$D"/*.patch; do
    n=$(basename "$p")
    if [ -f "$tmp/.applied-$n" ]; then echo "already applied $n"
    else git -C "$L" apply "$p"; echo "applied $n"; fi
done
