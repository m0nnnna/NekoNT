#!/bin/bash
# Run after ./build.sh --direct on Ubuntu 26.04 amd64.
set -euo pipefail
cd "$(dirname "$0")/../.."
. /etc/os-release
[[ $ID == ubuntu && $VERSION_ID == 26.04 && $(dpkg --print-architecture) == amd64 ]] ||
    { echo "Build on Ubuntu 26.04 amd64" >&2; exit 1; }
version=$(sed -n 's/.*VERSION \([0-9.]*\) LANGUAGES.*/\1/p' manager/CMakeLists.txt)
[[ $version =~ ^[0-9]+\.[0-9]+\.[0-9]+$ ]]
manager/tools/package-release.sh "$version"
work=$(mktemp -d)
trap 'rm -rf "$work"' EXIT
root=$work/package
app=$root/usr/lib/nekont
mkdir -p "$root"/{DEBIAN,usr/bin,usr/lib} "$work/debian"
cp -a "dist/nekont-$version" "$app"
touch "$app/debian-package"
for cmd in nekont nekont-manager; do
    ln -s "../lib/nekont/bin/$cmd" "$root/usr/bin/$cmd"
done
install -Dm644 manager/nekont.svg "$root/usr/share/icons/hicolor/scalable/apps/nekont.svg"
desktop=$root/usr/share/applications/nekont.desktop
install -Dm644 "$app/nekont.desktop" "$desktop"
sed -i 's/^Name=.*/Name=NekoNT/; /^Exec=/a Icon=nekont' "$desktop"
desktop-file-validate "$desktop"
install -Dm644 LICENSE "$root/usr/share/doc/nekont/copyright"
chmod -R go-w,a+rX "$root/usr"
# Scan native binaries only. QML imports and dynamically loaded drivers need explicit dependencies.
touch "$work/debian/control"
bins=("$app"/bin/{nekont-manager,ntview-wl,ntgpu})
if [[ -x $app/bin/ntlayer-direct ]]; then bins+=("$app/bin/ntlayer-direct"); fi
libs=$(cd "$work" && dpkg-shlibdeps -O "${bins[@]}" | sed -n 's/^shlibs:Depends=//p')
[[ -n $libs ]]
cat >"$root/DEBIAN/control" <<CONTROL
Package: nekont
Version: $version
Architecture: amd64
Section: utils
Priority: optional
Maintainer: NekoNT contributors <m0nnnna@users.noreply.github.com>
Homepage: https://github.com/m0nnnna/NekoNT
Installed-Size: $(du -sk "$root/usr" | cut -f1)
Depends: $libs, python3, pipewire-bin, qt6-wayland, libqt6svg6, qml6-module-qtqml, qml6-module-qtqml-models, qml6-module-qtqml-workerscript, qml6-module-qtquick, qml6-module-qtquick-controls, qml6-module-qtquick-dialogs, qml6-module-qtquick-layouts, qml6-module-qtquick-templates, qml6-module-qtquick-window, xdg-utils
Description: Run Windows applications on a Linux desktop
 Includes the NekoNT manager, command-line launcher and LiberNT runtime.
 Graphical Windows programs require a Wayland session.
CONTROL
deb="nekont_${version}_amd64.deb"
dpkg-deb --root-owner-group -Zzstd -z6 --build "$root" "dist/$deb"
(cd dist && sha256sum "$deb" >> SHA256SUMS)
