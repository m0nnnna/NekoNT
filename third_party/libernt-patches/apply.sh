#!/bin/sh
# Apply NekoNT's patches on top of an upstream LiberNT checkout. Usage: apply.sh [/path/to/LiberNT]  (default ../LiberNT)
# Idempotent: a patch that is already applied is skipped.
set -e
L=${1:-$(dirname "$0")/../../../LiberNT}; L=$(cd "$L" && pwd)
D=$(cd "$(dirname "$0")" && pwd)
for p in "$D"/*.patch; do
  if git -C "$L" apply --check "$p" 2>/dev/null; then git -C "$L" apply "$p" && echo "applied $(basename "$p")"
  elif git -C "$L" apply --check -R "$p" 2>/dev/null; then echo "already applied $(basename "$p")"
  else echo "CANNOT apply $(basename "$p") (upstream changed?)" >&2; exit 1; fi
done
