#!/bin/sh
# Snapshot the uncommitted work (nothing is committed): the diff of tracked files plus a copy of every untracked source file.
# usage: tools/wowbench/checkpoint.sh <name>
set -e
R=$(cd "$(dirname "$0")/../.." && pwd)
D=$R/tools/wowbench/build/checkpoints/${1:?name}
mkdir -p "$D/untracked"
cd "$R"
git diff --binary > "$D/tracked.patch"
git ls-files --others --exclude-standard -- . ":(exclude)tools/wowbench/build" | while IFS= read -r f; do mkdir -p "$D/untracked/$(dirname "$f")"; cp -p "$f" "$D/untracked/$f"; done
echo "checkpoint $D: $(wc -l < "$D/tracked.patch") patch lines, $(find "$D/untracked" -type f | wc -l) new files"
