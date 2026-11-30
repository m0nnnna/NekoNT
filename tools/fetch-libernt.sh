#!/bin/sh
# Download LiberNT's prebuilt image named in the lock file, check it and unpack it.
# usage: tools/fetch-libernt.sh [--overlay] <lock file> <cache dir>
# With --overlay it does the same for NekoNT's patched-DLL archive, and prints nothing if the lock file names none.
# Prints the unpacked filesystem's folder (<cache>/<sha256>/fs) and nothing else on stdout. A later run reuses it. Anything with a
# .part name is unfinished work from an interrupted run: it is thrown away and redone, never used.
set -eu
overlay=
if [ "${1:-}" = --overlay ]; then overlay=1; shift; fi
[ $# = 2 ] || { sed -n 3,4p "$0" >&2; exit 2; }
case $1 in */*) lock=$1 ;; *) lock=./$1 ;; esac
. "$lock"
need=${NEKONT_MIN_FREE_KB:-3145728}
if [ -n "$overlay" ]; then   # a plain zip: same download and checks, nothing to unpack below it
    [ -n "${OVERLAY_URL:-}" ] || exit 0
    LIBERNT_URL=$OVERLAY_URL LIBERNT_SHA256=${OVERLAY_SHA256:-} LIBERNT_ASSET=${OVERLAY_URL##*/}
    need=${NEKONT_MIN_FREE_KB:-102400}
fi
dir=$2/${LIBERNT_SHA256:?no LIBERNT_SHA256 in the lock file}
zip=$dir/${LIBERNT_ASSET:?no LIBERNT_ASSET in the lock file}
fs=$dir/fs
if [ -d "$fs" ]; then echo "$fs"; exit 0; fi
mkdir -p "$dir"

matches() { echo "$LIBERNT_SHA256  $1" | sha256sum -c --status; }

if [ -f "$zip" ] && ! matches "$zip"; then
    echo "fetch: the cached $LIBERNT_ASSET is damaged; downloading it again" >&2
    rm -f "${zip:?}"
fi
if [ ! -f "$zip" ]; then
    rm -f "${zip:?}.part"
    echo "fetch: downloading $LIBERNT_ASSET" >&2
    curl -fL --retry 3 -o "$zip.part" "${LIBERNT_URL:?no LIBERNT_URL in the lock file}" >&2 ||
        { rm -f "${zip:?}.part"; echo "fetch: could not download $LIBERNT_URL" >&2; exit 1; }
    if ! matches "$zip.part"; then
        rm -f "${zip:?}.part"
        echo "fetch: checksum of the download does not match the lock file; nothing was kept" >&2
        exit 1
    fi
    mv "$zip.part" "$zip"
fi

free=$(df -Pk "$dir" | awk 'NR == 2 { print $4 }')
if [ "$free" -lt "$need" ]; then
    echo "fetch: unpacking needs $need KB free in $dir, only $free KB are" >&2
    exit 1
fi

rm -rf "${dir:?}/fs.part" "${dir:?}/unpack.part"
mkdir -p "$dir/unpack.part"
echo "fetch: unpacking $LIBERNT_ASSET" >&2
7z x -y "-o$dir/unpack.part/zip" "$zip" >/dev/null
if [ -n "$overlay${NEKONT_SKIP_PARTITIONS:-}" ]; then
    mv "$dir/unpack.part/zip" "$dir/fs.part"
else
    # zip -> one disk image -> its partitions -> the NTFS system partition's files (no root, nothing is mounted)
    img=$(find "$dir/unpack.part/zip" -maxdepth 1 -type f -name '*.img' | head -n 1)
    [ -n "$img" ] || { echo "fetch: no disk image inside $LIBERNT_ASSET" >&2; exit 1; }
    7z x -y "-o$dir/unpack.part/disk" "$img" >/dev/null
    [ -f "$dir/unpack.part/disk/1.ntfs" ] || { echo "fetch: no NTFS system partition in the disk image" >&2; exit 1; }
    rm -f "${img:?}"
    7z x -y -snld "-o$dir/fs.part" "$dir/unpack.part/disk/1.ntfs" >/dev/null
    [ -d "$dir/fs.part/Windows/system32" ] || { echo "fetch: the system partition has no Windows/system32" >&2; exit 1; }
fi
rm -rf "${dir:?}/unpack.part"
mv "$dir/fs.part" "$fs"
echo "$fs"
