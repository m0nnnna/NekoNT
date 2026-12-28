#!/bin/bash
# Build a relocatable nekoNT release tarball:  nekont-<ver>-linux-x86_64.tar.gz
# usage: manager/tools/package-release.sh [version]
# Needs: a built repo: ./build.sh (ntlayer, ntview-wl, ntgpu and the GPU drivers). The system tree it ships is made fresh from the
# pinned image, so nothing installed or written in your own sysroot/ (or apps/, seed/) goes into the release.
set -euo pipefail
REPO=$(cd "$(dirname "$0")/../.." && pwd)
VER=${1:-$(sed -n 's/.*VERSION \([0-9.]*\) LANGUAGES.*/\1/p' "$REPO/manager/CMakeLists.txt")}
OUT=$REPO/dist/nekont-$VER
rm -rf "$OUT"; mkdir -p "$OUT/bin" "$OUT/share/nekont"

cmake -S "$REPO/manager" -B "$REPO/manager/build" -DCMAKE_BUILD_TYPE=Release >/dev/null
cmake --build "$REPO/manager/build" -j"$(nproc)"
install -m755 "$REPO/manager/build/nekont-manager" "$OUT/bin/"
install -m755 "$REPO/manager/tools/nekont" "$OUT/bin/"
for b in ntlayer ntview-wl ntgpu; do
  [ -x "$REPO/$b" ] || { echo "missing $REPO/$b: run ./build.sh first"; exit 1; }
  install -m755 "$REPO/$b" "$OUT/bin/"
done
strip --strip-unneeded "$OUT/bin/"* 2>/dev/null || true
# The direct Vulkan driver variant (./build.sh --direct, tools/wowbench/build/), shipped as built: programs listed in NT_DIRECT run in it. Without it NT_DIRECT does
# nothing, and the 3D programs that need it (World of Warcraft: DXR, so its SM6 shaders) stay on the bridge.
if [ -x "$REPO/tools/wowbench/build/ntlayer-direct" ]; then install -m755 "$REPO/tools/wowbench/build/ntlayer-direct" "$OUT/bin/"
else echo "warning: no ntlayer-direct (run ./build.sh --direct): the package ships without the direct Vulkan driver"; fi

# Runtime sysroot: a new tree from the image, then only its own parts, with links to files in this checkout dereferenced.
IMAGE=$("$REPO/tools/fetch-libernt.sh" "$REPO/third_party/libernt.lock" "$REPO/.cache/libernt")
OVERLAY=$("$REPO/tools/fetch-libernt.sh" --overlay "$REPO/third_party/libernt.lock" "$REPO/.cache/libernt")
# The release ships LiberNT's files. LiberNT's license texts, the note on the patched DLLs' source and the changes themselves come
# with the patched-DLL archive (tools/build-libernt-overlay.sh); without them there is nothing to package.
if [ -z "$OVERLAY" ] || ! compgen -G "$OVERLAY/licenses/COPYING*" >/dev/null || [ ! -f "$OVERLAY/SOURCE.txt" ] || [ ! -d "$OVERLAY/nekont" ]; then
  echo "package-release: LiberNT's license texts and source note are missing: third_party/libernt.lock must name a patched-DLL" >&2
  echo "  archive that carries licenses/, SOURCE.txt and nekont/" >&2
  exit 1
fi
TREE=$REPO/dist/tree-$VER
rm -rf "${TREE:?}"
trap 'rm -rf "${TREE:?}"' EXIT
python3 "$REPO/mksysroot.py" --release --image "$IMAGE" --out "$TREE" --stamp "release" ${OVERLAY:+--overlay "$OVERLAY"}
# COM registrations captured by regsvr.sh are part of the runtime
if [ -f "$REPO/sysroot/registry.d/regsvr.db" ]; then cp "$REPO/sysroot/registry.d/regsvr.db" "$TREE/registry.d/"; fi
"$REPO/tools/copy-runtime.sh" "$TREE" "$OUT/share/nekont/runtime"
# VC++ 2015-2022 runtime (most games/apps need it, and vc_redist itself cannot run yet: Burn needs cross-process named pipes).
# Point VCREDIST_X64 / VCREDIST_X86 at the vc_redist installers, or drop them in third_party/vcredist/.
VCX64=${VCREDIST_X64:-$REPO/third_party/vcredist/VC_redist.x64.exe}
VCX86=${VCREDIST_X86:-$REPO/third_party/vcredist/VC_redist.x86.exe}
if [ -f "$VCX64" ]; then
  "$REPO/manager/tools/vcrt-provision.sh" "$OUT/share/nekont/runtime" "$VCX64" $([ -f "$VCX86" ] && echo "$VCX86")
else
  echo "warning: no VC_redist.x64.exe (set VCREDIST_X64): the runtime ships without the VC++ runtime"
fi
cp "$REPO/manager/catalog.json" "$OUT/share/nekont/"
cp "$REPO/LICENSE" "$OUT/"
mkdir -p "$OUT/licenses/libernt"
cp "$OVERLAY"/licenses/COPYING* "$OVERLAY/SOURCE.txt" "$OUT/licenses/libernt/"
cp -R "$OVERLAY/nekont" "$OUT/licenses/libernt/"
. "$REPO/third_party/libernt.lock"
SOURCE_FILE=LiberNT-$LIBERNT_COMMIT.tar.gz
NEKONT_COMMIT="see nekont-$VER-source.tar.gz"
if [ -e "$REPO/.git" ]; then NEKONT_COMMIT=$(git -C "$REPO" rev-parse HEAD 2>/dev/null || echo unknown); fi
{
  cat <<NOTICE
What is in this package, and where its source is

NekoNT
  License: GNU GPL version 3, in ../LICENSE.
  Source:  https://github.com/m0nnnna/NekoNT, commit $NEKONT_COMMIT

LiberNT (share/nekont/runtime)
  The Windows system tree is made from LiberNT's prebuilt image:
    $LIBERNT_URL
  Source of that image: https://github.com/LiberNT/LiberNT, commit $LIBERNT_COMMIT
    https://github.com/LiberNT/LiberNT/archive/$LIBERNT_COMMIT.tar.gz
  License texts: libernt/COPYING*. Each file keeps the license terms in its source. Other projects' files that the image
  carries (fonts among them) keep their own terms.

Modified LiberNT files
  These replace the image's copies in share/nekont/runtime/c:
NOTICE
  (cd "$OVERLAY" && find Windows -type f | LC_ALL=C sort | sed 's/^/    /')
  cat <<NOTICE
  They were built from the source above with the changes in libernt/nekont/third_party/libernt-patches. libernt/SOURCE.txt
  gives the date and how to build them again; the scripts for that are in libernt/nekont.

These files come with no warranty. NekoNT is not affiliated with or endorsed by the LiberNT project or Microsoft.
NOTICE
} > "$OUT/licenses/NOTICE.txt"
cat > "$OUT/nekont.desktop" <<D
[Desktop Entry]
Type=Application
Name=nekoNT
Comment=Run Windows programs
Exec=nekont-manager
Categories=Utility;
D
cat > "$OUT/nekont-manager" <<'L'
#!/bin/sh
exec "$(dirname "$(readlink -f "$0")")/bin/nekont-manager" "$@"
L
chmod +x "$OUT/nekont-manager"
cat > "$OUT/nekont" <<'L'
#!/bin/sh
exec "$(dirname "$(readlink -f "$0")")/bin/nekont" "$@"
L
chmod +x "$OUT/nekont"
tar -C "$REPO/dist" -czf "$REPO/dist/nekont-$VER-linux-x86_64.tar.gz" "nekont-$VER"
# the manager's updater checks a download against this before it unpacks it: publish it as the release asset "SHA256SUMS" (one line per asset)
(cd "$REPO/dist" && sha256sum "nekont-$VER-linux-x86_64.tar.gz" > SHA256SUMS)
echo "wrote $REPO/dist/nekont-$VER-linux-x86_64.tar.gz and $REPO/dist/SHA256SUMS (publish both)"
echo "When you publish it, offer LiberNT's source beside it: $SOURCE_FILE"
echo "  (https://github.com/LiberNT/LiberNT/archive/$LIBERNT_COMMIT.tar.gz)"
