#!/bin/sh
# Host test for tools/fetch-libernt.sh. Uses a tiny local archive: NEKONT_SKIP_PARTITIONS=1 treats the zip's contents as the filesystem.
cd "$(dirname "$0")/.." || exit 1
R=$(pwd)
T=$(mktemp -d) || exit 1
trap 'rm -rf "${T:?}"' EXIT
fails=0
ok()  { echo "PASS $1"; }
bad() { echo "FAIL $1"; sed 's/^/    /' "$T/err" 2>/dev/null | tail -5; fails=1; }

python3 -c 'import sys, zipfile
with zipfile.ZipFile(sys.argv[1], "w") as z: z.writestr("Windows/system32/ntdll.dll", "fixture")' "$T/src.zip"
SHA=$(sha256sum "$T/src.zip" | cut -d' ' -f1)
lock() {   # url, sha
    cat > "$T/lock" <<EOF
LIBERNT_URL='$1'
LIBERNT_ASSET='image.zip'
LIBERNT_SHA256='$2'
LIBERNT_COMMIT='0000000'
OVERLAY_URL=''
OVERLAY_SHA256=''
EOF
}
run() { NEKONT_MIN_FREE_KB=0 NEKONT_SKIP_PARTITIONS=1 sh "$R/tools/fetch-libernt.sh" "$T/lock" "$1" > "$T/out" 2> "$T/err"; }
C="$T/cache dir"

lock "file://$T/src.zip" "$SHA"
if run "$C" && fs=$(cat "$T/out") && [ "$(cat "$fs/Windows/system32/ntdll.dll")" = fixture ] && [ "$(wc -l < "$T/out")" = 1 ]; then ok first-run; else bad first-run; fi

mv "$T/src.zip" "$T/moved.zip"
if run "$C" && [ "$(cat "$T/out")" = "$fs" ]; then ok second-run-needs-no-source; else bad second-run-needs-no-source; fi
mv "$T/moved.zip" "$T/src.zip"

WRONG=0000000000000000000000000000000000000000000000000000000000000000
lock "file://$T/src.zip" "$WRONG"
if ! run "$T/c2" && [ ! -e "$T/c2/$WRONG/fs" ] && [ ! -e "$T/c2/$WRONG/image.zip" ] && grep -qi checksum "$T/err" && [ ! -s "$T/out" ]; then ok wrong-checksum-stops; else bad wrong-checksum-stops; fi

lock "file://$T/src.zip" "$SHA"
mkdir -p "$T/c3/$SHA/fs.part/junk"; echo junk > "$T/c3/$SHA/image.zip.part"
if run "$T/c3" && [ -f "$T/c3/$SHA/fs/Windows/system32/ntdll.dll" ] && [ ! -e "$T/c3/$SHA/fs/junk" ] && [ ! -e "$T/c3/$SHA/image.zip.part" ] && [ ! -e "$T/c3/$SHA/fs.part" ]; then ok partial-files-redone; else bad partial-files-redone; fi

mkdir -p "$T/c4/$SHA"; echo truncated > "$T/c4/$SHA/image.zip"
if run "$T/c4" && [ -f "$T/c4/$SHA/fs/Windows/system32/ntdll.dll" ]; then ok damaged-cached-zip-downloaded-again; else bad damaged-cached-zip-downloaded-again; fi

if ! NEKONT_MIN_FREE_KB=999999999999 NEKONT_SKIP_PARTITIONS=1 sh "$R/tools/fetch-libernt.sh" "$T/lock" "$T/c5" > "$T/out" 2> "$T/err" &&
   grep -q '999999999999' "$T/err" && [ ! -e "$T/c5/$SHA/fs" ]; then ok too-little-space-stops; else bad too-little-space-stops; fi

exit $fails
