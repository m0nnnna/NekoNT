#!/bin/sh
# The manager's backend (manager/backend.cpp) without its window: failure reports, per-app environment, Kill all. Needs Qt 6 (Core, Gui) and moc.
# Kill all is only exercised when no real nekoNT process is running (it would kill them). usage: tests/manager_backend_test.sh
set -eu
R=$(cd "$(dirname "$0")/.." && pwd)
D=$(mktemp -d); trap 'rm -rf "$D"' EXIT
MOC=$(ls /usr/lib/qt6/libexec/moc /usr/lib/x86_64-linux-gnu/qt6/libexec/moc 2>/dev/null | head -n 1)
[ -n "$MOC" ] || { echo "no moc (Qt 6 development files)"; exit 2; }
mkdir -p "$D/bin" "$D/rt/c" "$D/xd" "$D/xs"
"$MOC" "$R/manager/backend.h" -o "$D/moc_backend.cpp"
printf '#include <unistd.h>\nint main(void) { sleep(60); return 0; }\n' > "$D/standin.c"; gcc -o "$D/standin" "$D/standin.c"
# shellcheck disable=SC2046
g++ -std=c++17 -fPIC -DNEKONT_VERSION='"test"' -I"$R/manager" -I"$D" $(pkg-config --cflags Qt6Gui Qt6Core) -o "$D/t" \
    "$R/tests/manager_backend_test.cpp" "$R/manager/backend.cpp" "$D/moc_backend.cpp" $(pkg-config --libs Qt6Gui Qt6Core)
NEKONT_TEST_STANDIN="$D/standin" XDG_DATA_HOME="$D/xd" XDG_STATE_HOME="$D/xs" NEKONT_BIN="$D/bin" NEKONT_RUNTIME="$D/rt" QT_QPA_PLATFORM=offscreen timeout 90 "$D/t"
