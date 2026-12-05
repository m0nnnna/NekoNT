#!/bin/sh
# Build NekoNT: check requirements, fetch LiberNT's prebuilt image (third_party/libernt.lock), compile, make the system tree, verify it.
# usage: ./build.sh [--manager] [--direct] [--tests] [--fresh-sysroot]
#   --manager        also build the Qt app manager
#   --direct         also build the direct Vulkan driver variant
#   --tests          also build the Windows test programs
#   --fresh-sysroot  make sysroot/ again. This ERASES sysroot/c: installed programs and their files are lost.
set -eu
ROOT=$(cd "$(dirname "$0")" && pwd)
usage() { sed -n 3,7p "$ROOT/build.sh" | sed 's/^# //'; }

manager= direct= tests= fresh= flags=
for a in "$@"; do
    case $a in
    --manager) manager=1; flags="$flags $a" ;;
    --direct)  direct=1;  flags="$flags $a" ;;
    --tests)   tests=1;   flags="$flags $a" ;;
    --fresh-sysroot) fresh=1 ;;
    -h|--help) usage; exit 0 ;;
    *) echo "build.sh: unknown option $a" >&2; usage >&2; exit 2 ;;
    esac
done
cd "$ROOT"
. ./third_party/libernt.lock
# the last word changes when the tree itself needs something new (tree3: the network entries and TCP/IP settings in registry.db)
STAMP="$LIBERNT_SHA256 ${OVERLAY_SHA256:-none} tree3"
say() { printf '== %s\n' "$*"; }   # not echo: sh's echo would cut a Windows path at \c

fetch() {
    IMAGE=$("$ROOT/tools/fetch-libernt.sh" "$ROOT/third_party/libernt.lock" "$ROOT/.cache/libernt")
    OVERLAY=$("$ROOT/tools/fetch-libernt.sh" --overlay "$ROOT/third_party/libernt.lock" "$ROOT/.cache/libernt")
}

# An existing tree holds whatever was installed into it, so it is kept unless --fresh-sysroot says otherwise.
tree_matches() { [ -f sysroot/.nekont-image ] && [ "$(cat sysroot/.nekont-image)" = "$STAMP" ]; }
check_tree() {
    if [ -d sysroot/c ] && [ -z "$fresh" ] && ! tree_matches; then
        echo "build.sh: sysroot/ was not made from the image in third_party/libernt.lock, an older build.sh made it, or its making did not finish." >&2
        echo "  Run ./build.sh --fresh-sysroot to make it again. That ERASES sysroot/c, with any programs installed there:" >&2
        echo "  copy what you want to keep first." >&2
        exit 1
    fi
}
system_tree() {
    check_tree
    if [ -d sysroot/c ] && [ -z "$fresh" ]; then
        say "keeping the existing system tree (sysroot/)"
        # a newer NekoNT may need more names from win32k.sys: rewrite the list, only while that is still the file it was read from
        w=sysroot/c/Windows/system32/win32k.sys; l=sysroot/win32k.syms
        if [ -f "$w" ] && [ -f "$l" ] && [ "$(head -n 1 "$l")" = "sha256 $(sha256sum "$w" | cut -d' ' -f1)" ]; then
            python3 "$ROOT/tools/win32k_syms.py" "$w" "$l"
        fi
        if [ -n "$tests" ]; then
            s32=sysroot/c/Windows/system32
            for f in tests/*.exe; do if [ -f "$f" ]; then cp "$f" "$s32/"; fi; done
        fi
    else
        say "making the system tree"
        fetch
        # registry changes programs made belong to the tree being replaced: replaying them onto the new one would report programs
        # installed whose files are gone. Set aside, not deleted.
        if [ -f sysroot/registry.journal ]; then
            old=sysroot/registry.journal.old-$(date +%Y%m%d-%H%M%S)
            mv sysroot/registry.journal "$old"
            say "set the old tree's registry changes aside in $old"
        fi
        set -- --image "$IMAGE" --out "$ROOT/sysroot" --stamp "$STAMP"
        if [ -n "$OVERLAY" ]; then set -- "$@" --overlay "$OVERLAY"; fi
        python3 "$ROOT/mksysroot.py" "$@"
    fi
}
if [ "${NEKONT_ONLY:-}" = sysroot ]; then system_tree; exit 0; fi   # tests/build_sh_test.sh

say "checking requirements"
# shellcheck disable=SC2086
"$ROOT/tools/check-deps.sh" $flags
check_tree          # before any long work

say "fetching LiberNT's image"
fetch
if [ -z "${OVERLAY_URL:-}" ]; then
    echo "note: NekoNT's patched LiberNT DLLs are not published yet; wininet, msafd, iphlpapi, comdlg32, kernel32, ntdll, cfgmgr32,"
    echo "      dnsapi, mswsock, user32 and win32k are LiberNT's own, without the fixes in third_party/libernt-patches. Without them NAME LOOKUP DOES NOT"
    echo "      WORK, and other programs that need those fixes may fail."
fi

say "compiling the core"
./third_party/libernt-cmlib/build.sh "$ROOT/cmlib.o"
# written under another name and renamed: a running ntlayer keeps its file
gcc -O1 -g -w -static -no-pie -Wl,-Ttext-segment=0x7b000000 -o ntlayer.tmp ntlayer.c cmlib.o
mv ntlayer.tmp ntlayer

say "compiling the window viewer"
P=$(pkg-config --variable=pkgdatadir wayland-protocols)
update() { if cmp -s "$1.tmp" "$1"; then rm -f "$1.tmp"; else mv "$1.tmp" "$1"; fi; }   # unchanged files (some are tracked) stay as they are
for spec in \
  stable/xdg-shell/xdg-shell:xdg-shell \
  stable/viewporter/viewporter:viewporter \
  stable/presentation-time/presentation-time:presentation-time \
  stable/linux-dmabuf/linux-dmabuf-v1:linux-dmabuf-v1 \
  unstable/xdg-decoration/xdg-decoration-unstable-v1:xdg-decoration \
  staging/xdg-activation/xdg-activation-v1:xdg-activation-v1 \
  unstable/relative-pointer/relative-pointer-unstable-v1:relative-pointer \
  unstable/pointer-constraints/pointer-constraints-unstable-v1:pointer-constraints
do
    xml="$P/${spec%%:*}.xml"; name=${spec##*:}
    wayland-scanner client-header "$xml" "$name-client.h.tmp"; update "$name-client.h"
    wayland-scanner private-code "$xml" "$name-code.c.tmp";    update "$name-code.c"
done
gcc -O2 -w -Wno-incompatible-pointer-types -o ntview-wl.tmp ntview-wl.c ./*-code.c -lwayland-client -lpthread
mv ntview-wl.tmp ntview-wl

say "compiling the GPU parts"
if [ -n "$tests" ]; then NEKONT_TESTS=1; export NEKONT_TESTS; fi
./gpu/build.sh

if [ -n "$direct" ]; then
    say "compiling the direct Vulkan driver variant (tools/wowbench/build/)"
    ./tools/wowbench/build-nekont.sh
    ./gpu/build-nekovk.sh
fi
if [ -n "$manager" ]; then
    say "compiling the app manager (manager/build/)"
    cmake -S manager -B manager/build -DCMAKE_BUILD_TYPE=Release
    cmake --build manager/build -j"$(nproc)"
fi

system_tree

say "checking the system tree"
python3 "$ROOT/mksysroot.py" --verify --out "$ROOT/sysroot"
say "done. Try:  NT_QUIET=1 ./ntlayer \"\$PWD/sysroot\" 'C:\\windows\\system32\\cmd.exe' /c ver"
