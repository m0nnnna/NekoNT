#!/bin/sh
# For NekoNT's maintainer: build the LiberNT DLLs that third_party/libernt-patches changes, and pack them for build.sh to lay over
# LiberNT's prebuilt image. Publishing the archive and naming it in third_party/libernt.lock are separate, manual steps.
# usage: tools/build-libernt-overlay.sh <LiberNT source at LIBERNT_COMMIT> <output folder>
# It PATCHES that source folder and builds inside it. LiberNT's configure.sh wants its Clang toolchain at
# $HOME/.local/opt/rosbe/llvm (the llvm-<version> archive of LiberNT/libernt-build-toolchain); set HOME to keep a private copy.
# Building runs LiberNT's build scripts. Nothing more should need downloading; run it without network access to be sure.
set -eu
[ $# = 2 ] || { sed -n 4,7p "$0" >&2; exit 2; }
R=$(cd "$(dirname "$0")/.." && pwd)
. "$R/third_party/libernt.lock"
L=$(cd "$1" && pwd)
mkdir -p "$2"
OUT=$(cd "$2" && pwd)
say() { printf '== %s\n' "$*"; }

[ -x "$L/configure.sh" ] || { echo "overlay: $L has no configure.sh: not a LiberNT source folder" >&2; exit 1; }
if [ -e "$L/.git" ]; then
    head=$(git -C "$L" rev-parse HEAD)
    [ "$head" = "$LIBERNT_COMMIT" ] || { echo "overlay: $L is at $head; the lock file pins $LIBERNT_COMMIT" >&2; exit 1; }
else
    echo "note: $L is not a git checkout, so this cannot check it is commit $LIBERNT_COMMIT; that is up to you"
fi

# configure.sh installs missing host tools itself, with sudo; never let it get that far
missing=
for t in cmake ninja flex bison ccache wget xz tar python3 glslangValidator git; do
    command -v "$t" >/dev/null 2>&1 || missing="$missing $t"
done
if command -v python3 >/dev/null 2>&1; then
    python3 -c 'import mako, yaml, packaging' >/dev/null 2>&1 || missing="$missing python3-modules(mako,yaml,packaging)"
fi
if [ -n "$missing" ]; then
    echo "overlay: missing:$missing" >&2
    echo "  On Ubuntu: sudo apt install cmake ninja-build flex bison ccache wget xz-utils glslang-tools python3-mako python3-yaml python3-packaging git" >&2
    exit 1
fi

say "applying NekoNT's patches to $L"
sh "$R/third_party/libernt-patches/apply.sh" "$L"

B=$L/output-Clang-amd64-debug
if [ ! -f "$B/build.ninja" ]; then
    say "configuring LiberNT (amd64 Debug, as the image NekoNT uses)"
    # no source feeds, and without the parts that need them (the kernel debugger's disassembler, FFmpeg, LLVMpipe)
    (cd "$L" && ./configure.sh -a amd64 --no-feeds-update -DKDBG=OFF -DENABLE_FFMPEG=OFF -DENABLE_MESA_LLVMPIPE=OFF)
fi

# ntdll's patch changes only 64-bit code, so the 32-bit ntdll stays the image's own
both='kernel32 wininet msafd iphlpapi comdlg32 cfgmgr32 dnsapi'
targets=dll/ntdll/ntdll.dll
for n in $both; do targets="$targets dll/win32/$n/$n.dll _wow64_i386/dll/win32/$n/$n.dll"; done
say "building the patched DLLs"
if [ -d "$HOME/.local/opt/rosbe/llvm/bin" ]; then PATH="$HOME/.local/opt/rosbe/llvm/bin:$PATH"; export PATH; fi
# shellcheck disable=SC2086
ninja -C "$B" $targets

say "packing"
name=nekont-libernt-overlay-$(printf '%s' "$LIBERNT_COMMIT" | cut -c1-7).zip
nekont=$(git -C "$R" rev-parse HEAD 2>/dev/null || echo unknown)
if [ -n "$(git -C "$R" status --porcelain -- third_party/libernt-patches 2>/dev/null)" ]; then nekont="$nekont, with uncommitted patch changes"; fi
python3 - "$B" "$R/third_party/libernt-patches" "$OUT/$name" "$LIBERNT_COMMIT" "$nekont" $both <<'PY'
import glob, os, sys, zipfile
build, patches, out, commit, nekont, *both = sys.argv[1:]
dlls = {'Windows/system32/ntdll.dll': 'dll/ntdll/ntdll.dll'}
for n in both:
    dlls[f'Windows/system32/{n}.dll'] = f'dll/win32/{n}/{n}.dll'
    dlls[f'Windows/SysWOW64/{n}.dll'] = f'_wow64_i386/dll/win32/{n}/{n}.dll'
names = sorted(os.path.basename(p) for p in glob.glob(os.path.join(patches, '*.patch')))
source = f'''These DLLs are LiberNT's, rebuilt by NekoNT with the patches in patches/.

Corresponding source:
  upstream: https://github.com/LiberNT/LiberNT
  commit:   {commit}
  archive:  https://github.com/LiberNT/LiberNT/archive/{commit}.tar.gz
  patches:  {", ".join(names)}
  packed by tools/build-libernt-overlay.sh of NekoNT, commit {nekont}

Build: amd64 Debug with LiberNT's Clang toolchain; configure.sh -a amd64 --no-feeds-update -DKDBG=OFF -DENABLE_FFMPEG=OFF
-DENABLE_MESA_LLVMPIPE=OFF. Each file keeps LiberNT's licence terms.
'''
with zipfile.ZipFile(out + '.part', 'w', zipfile.ZIP_DEFLATED) as z:
    for name, built in sorted(dlls.items()):
        z.write(os.path.join(build, built), name)
    for p in names:
        z.write(os.path.join(patches, p), 'patches/' + p)
    z.writestr('SOURCE.txt', source)
os.replace(out + '.part', out)
PY
say "wrote $OUT/$name"
sha256sum "$OUT/$name"
