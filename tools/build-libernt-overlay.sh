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
set -- "$L"/COPYING*
[ -f "$1" ] || { echo "overlay: no COPYING license texts at the top of $L; the archive must carry them" >&2; exit 1; }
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

# 0006 changes only 64-bit ntdll; 0011 changes both
both='mf combase windows.security.authorization.appcapabilityaccess kernel32 wininet msafd iphlpapi comdlg32 cfgmgr32 dnsapi mswsock'
targets="dll/ntdll/ntdll.dll win32ss/user/user32/user32.dll"
for n in $both; do targets="$targets dll/win32/$n/$n.dll"; done
say "building the patched DLLs"
if [ -d "$HOME/.local/opt/rosbe/llvm/bin" ]; then PATH="$HOME/.local/opt/rosbe/llvm/bin:$PATH"; export PATH; fi
# AppCapabilityAccess is new and is not in the pinned image's default WoW64 list.
# Configure the nested build, then request the same DLLs from both architectures.
# shellcheck disable=SC2086
ninja -C "$B" wow64_i386_configure win32ss/win32k.sys $targets
# shellcheck disable=SC2086
ninja -C "$B/_wow64_i386" $targets

say "packing"
name=nekont-libernt-overlay-$(printf '%s' "$LIBERNT_COMMIT" | cut -c1-7).zip
nekont=unknown   # only from NekoNT's own repository, not one that merely surrounds an unpacked copy of these scripts
if [ -e "$R/.git" ]; then
    nekont=$(git -C "$R" rev-parse HEAD 2>/dev/null || echo unknown)
    if [ -n "$(git -C "$R" status --porcelain -- third_party/libernt-patches third_party/libernt.lock tools/build-libernt-overlay.sh)" ]; then
        nekont="$nekont, with uncommitted changes to the patches or build scripts"
    fi
fi
toolchain=$(clang --version 2>/dev/null | head -n 1 || true)
python3 - "$B" "$R" "$L" "$OUT/$name" "$LIBERNT_COMMIT" "$nekont" "${toolchain:-unknown}" $both <<'PY'
import datetime, glob, os, sys, zipfile
build, repo, src, out, commit, nekont, toolchain, *both = sys.argv[1:]
dlls = {'Windows/system32/ntdll.dll': 'dll/ntdll/ntdll.dll',
        'Windows/SysWOW64/ntdll.dll': '_wow64_i386/dll/ntdll/ntdll.dll',
        'Windows/system32/win32k.sys': 'win32ss/win32k.sys',
        'Windows/system32/user32.dll': 'win32ss/user/user32/user32.dll',
        'Windows/SysWOW64/user32.dll': '_wow64_i386/win32ss/user/user32/user32.dll'}
for n in both:
    dlls[f'Windows/system32/{n}.dll'] = f'dll/win32/{n}/{n}.dll'
    dlls[f'Windows/SysWOW64/{n}.dll'] = f'_wow64_i386/dll/win32/{n}/{n}.dll'
patch_dir = os.path.join(repo, 'third_party', 'libernt-patches')
patches = sorted(os.path.basename(p) for p in glob.glob(os.path.join(patch_dir, '*.patch')))
# everything needed to build these again, laid out as in NekoNT so the script runs as it is
scripts = ['tools/build-libernt-overlay.sh', 'third_party/libernt.lock', 'third_party/libernt-patches/apply.sh']
scripts += [f'third_party/libernt-patches/{f}' for f in patches + ['README.md'] if os.path.isfile(os.path.join(patch_dir, f))]
licenses = sorted(os.path.basename(p) for p in glob.glob(os.path.join(src, 'COPYING*')) if os.path.isfile(p))
listing = "\n".join('  ' + p for p in patches)
source = f"""These DLLs are LiberNT's, modified by NekoNT and rebuilt on {datetime.date.today():%Y-%m-%d} (the date the files were
modified and built). The changes are the patches in nekont/third_party/libernt-patches/:
{listing}

Source code
  LiberNT:  https://github.com/LiberNT/LiberNT, commit {commit}
  file:     LiberNT-{commit}.tar.gz, offered next to this archive; the same commit is also at
            https://github.com/LiberNT/LiberNT/archive/{commit}.tar.gz
  changes and build scripts: in this archive under nekont/ (NekoNT commit {nekont})

Licenses
  Each file keeps the license terms in its LiberNT source (GPL and LGPL among them); the texts LiberNT ships are in licenses/.
  NekoNT's changes are offered under the terms of the files they change. These DLLs come with no warranty.

Building them again
  Unpack the LiberNT source, then run: nekont/tools/build-libernt-overlay.sh <LiberNT folder> <output folder>
  (see the notes at the top of that script). It configures an amd64 Debug build: configure.sh -a amd64 --no-feeds-update
  -DKDBG=OFF -DENABLE_FFMPEG=OFF -DENABLE_MESA_LLVMPIPE=OFF
  Compiler used: {toolchain}
"""
with zipfile.ZipFile(out + '.part', 'w', zipfile.ZIP_DEFLATED) as z:
    for name, built in sorted(dlls.items()):
        z.write(os.path.join(build, built), name)
    for f in scripts:
        z.write(os.path.join(repo, f), 'nekont/' + f)
    for f in licenses:
        z.write(os.path.join(src, f), 'licenses/' + f)
    z.writestr('SOURCE.txt', source)
os.replace(out + '.part', out)
PY
say "wrote $OUT/$name"
sha256sum "$OUT/$name"
