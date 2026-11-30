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

# Runtime sysroot: a new tree from the image, then only its own parts, with links to files in this checkout dereferenced.
IMAGE=$("$REPO/tools/fetch-libernt.sh" "$REPO/third_party/libernt.lock" "$REPO/.cache/libernt")
OVERLAY=$("$REPO/tools/fetch-libernt.sh" --overlay "$REPO/third_party/libernt.lock" "$REPO/.cache/libernt")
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
echo "wrote $REPO/dist/nekont-$VER-linux-x86_64.tar.gz"
