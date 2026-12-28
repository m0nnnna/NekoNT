#!/bin/bash
# Build Media Foundation against the stock pinned image's SDK, separately from the published overlay.
set -euo pipefail
repo=$(cd "$(dirname "$0")/.." && pwd)
. "$repo/third_party/libernt.lock"
archive=${1:-"$repo/dist/LiberNT-$LIBERNT_COMMIT.tar.gz"}
work=$(mktemp -d)
trap 'rm -rf "$work"' EXIT
tar -xf "$archive" --strip-components=1 -C "$work"
cd "$work"
export GIT_CEILING_DIRECTORIES=$(dirname "$work")
git apply "$repo/third_party/libernt-patches/0023-mf-camera.patch"
export PATH="$HOME/.local/opt/rosbe/llvm/bin:$PATH"
./configure.sh -a amd64 --no-feeds-update -DKDBG=OFF -DENABLE_FFMPEG=OFF -DENABLE_MESA_LLVMPIPE=OFF
build=output-Clang-amd64-debug
dll=dll/win32/mf/mf.dll
ninja -C "$build" "$dll" "_wow64_i386/$dll"
out=$repo/manager/build/camera
install -Dm644 "$build/$dll" "$out/system32/mf.dll"
install -Dm644 "$build/_wow64_i386/$dll" "$out/SysWOW64/mf.dll"
