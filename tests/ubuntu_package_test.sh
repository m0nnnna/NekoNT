#!/bin/bash
# Exercise the finished .deb as a regular user without installing it.
set -euo pipefail
deb=$(realpath "${1:?pass the path to the Ubuntu .deb}")
apt-get -s install "$deb"
work=$(mktemp -d)
trap 'rm -rf "$work"' EXIT
dpkg-deb -x "$deb" "$work"
cd "$work"
desktop-file-validate usr/share/applications/nekont.desktop
test -s usr/share/icons/hicolor/scalable/apps/nekont.svg
test -f usr/lib/nekont/debian-package
test -s usr/lib/nekont/licenses/NOTICE.txt
test -s usr/lib/nekont/licenses/libernt/nekont/third_party/libernt-patches/0023-mf-camera.patch
for arch in system32 SysWOW64; do
    for dll in ntdll combase mf cfgmgr32 windows.security.authorization.appcapabilityaccess; do
        test -s "usr/lib/nekont/share/nekont/runtime/c/Windows/$arch/$dll.dll"
    done
done
test -s usr/lib/nekont/share/nekont/runtime/registry.d/65-stream.db
test -s usr/lib/nekont/share/nekont/runtime/registry.d/66-appcap.db
test ! -e usr/lib/nekont/share/nekont/runtime/dxvk
export HOME=$work/home XDG_DATA_HOME=$work/data XDG_STATE_HOME=$work/state XDG_CONFIG_HOME=$work/config
unset NEKONT_BIN NEKONT_RUNTIME
mkdir "$HOME"
ulimit -c 0
timeout 20 usr/bin/nekont cmd /c ver | grep 'Windows'
python3 - <<'PY'
import pathlib, json
for item in json.loads(pathlib.Path("usr/lib/nekont/share/nekont/catalog.json").read_text()):
    exe = pathlib.PureWindowsPath(item["exe"])
    assert pathlib.Path("data/nekont/prefix/c", *exe.parts[1:]).is_file(), exe
PY
status=0
QT_QPA_PLATFORM=offscreen timeout 3 usr/bin/nekont-manager 2>manager.log || status=$?
cat manager.log
test "$status" = 124
! grep -E 'qrc:|failed to load|ReferenceError|TypeError' manager.log
