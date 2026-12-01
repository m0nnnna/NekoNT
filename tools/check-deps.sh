#!/bin/sh
# Check what build.sh needs and report everything missing at once, with the Ubuntu command that installs it. Installs nothing.
# usage: tools/check-deps.sh [--manager] [--direct] [--tests]
manager= direct= tests=
for a in "$@"; do
    case $a in
    --manager) manager=1 ;;
    --direct)  direct=1 ;;
    --tests)   tests=1 ;;
    *) echo "check-deps: unknown option $a" >&2; exit 2 ;;
    esac
done

names='' packages=''
miss() {   # what, Ubuntu package
    names="$names  $1 (package $2)
"
    case " $packages " in *" $2 "*) ;; *) packages="$packages $2" ;; esac
}
cmd() { command -v "$1" >/dev/null 2>&1 || miss "$1" "$2"; }
file() { [ -e "$1" ] || miss "$1" "$2"; }

cmd gcc build-essential
if command -v gcc >/dev/null 2>&1; then
    echo 'int main(void) { return 0; }' | gcc -static -x c - -o /dev/null >/dev/null 2>&1 || miss 'static C library' libc6-dev
fi
cmd python3 python3
cmd git git
cmd curl curl
cmd 7z 7zip
cmd pkg-config pkg-config
cmd wayland-scanner libwayland-bin
if command -v pkg-config >/dev/null 2>&1; then
    pkg-config --exists wayland-client    || miss 'Wayland client library' libwayland-dev
    pkg-config --exists wayland-protocols || miss 'Wayland protocol files' wayland-protocols
else
    miss 'Wayland client library' libwayland-dev
    miss 'Wayland protocol files' wayland-protocols
fi
file /usr/include/vulkan/vulkan.h libvulkan-dev
file "${VK_REGISTRY:-/usr/share/vulkan/registry}/vk.xml" libvulkan-dev
cmd x86_64-w64-mingw32-gcc gcc-mingw-w64-x86-64
cmd i686-w64-mingw32-gcc gcc-mingw-w64-i686

[ -n "$tests" ] && cmd x86_64-w64-mingw32-g++ g++-mingw-w64-x86-64
[ -n "$direct" ] && cmd glslangValidator glslang-tools
if [ -n "$manager" ]; then
    if command -v cmake >/dev/null 2>&1; then
        v=$(cmake --version | awk 'NR == 1 { print $3 }')
        [ "$(printf '3.21\n%s\n' "$v" | sort -V | head -n 1)" = 3.21 ] || miss "CMake 3.21 or later (found $v)" cmake
    else
        miss cmake cmake
    fi
    # Qt 6.5 or later, as manager/CMakeLists.txt asks; CMake itself checks the version
    ls /usr/lib/*/cmake/Qt6Core/Qt6CoreConfig.cmake >/dev/null 2>&1 || miss 'Qt 6.5 base development files' qt6-base-dev
    ls /usr/lib/*/cmake/Qt6QuickControls2/Qt6QuickControls2Config.cmake >/dev/null 2>&1 || miss 'Qt 6.5 Quick development files' qt6-declarative-dev
fi

[ -z "$names" ] && exit 0
printf 'Missing:\n%s\nOn Ubuntu, install with:\n  sudo apt install%s\n' "$names" "$packages" >&2
exit 1
