#!/bin/sh
# The manager's backend (manager/backend.cpp) without its window: failure reports, per-app environment, Kill all. Needs Qt 6 (Core, Gui, Network) and moc.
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
g++ -std=c++17 -fPIC -DNEKONT_VERSION='"test"' -I"$R/manager" -I"$D" $(pkg-config --cflags Qt6Gui Qt6Network Qt6Core) -o "$D/t" \
    "$R/tests/manager_backend_test.cpp" "$R/manager/backend.cpp" "$D/moc_backend.cpp" $(pkg-config --libs Qt6Gui Qt6Network Qt6Core)
# fixtures for the install and update cases: release packages, their SHA256SUMS and release lists, all file:// URLs
mkdir -p "$D/rel" "$D/fix" "$D/home" "$D/pkg/bin" "$D/pkg/share/nekont/runtime/c"
mkpkg() {   # version
    mkdir -p "$D/pk/nekont-$1/bin" "$D/pk/nekont-$1/share/nekont/runtime/c"; echo "$1" > "$D/pk/nekont-$1/VERSION"
    for f in bin/nekont-manager nekont-manager nekont; do printf '#!/bin/sh\n' > "$D/pk/nekont-$1/$f"; chmod +x "$D/pk/nekont-$1/$f"; done
    tar -C "$D/pk" -czf "$D/rel/nekont-$1-linux-x86_64.tar.gz" "nekont-$1"
}
mkpkg 9.9.9; mkpkg 9.9.10
python3 - "$D" <<'PY'
import sys, json, hashlib, tarfile, io
D = sys.argv[1]
def sha(v): return hashlib.sha256(open(f"{D}/rel/nekont-{v}-linux-x86_64.tar.gz", "rb").read()).hexdigest()
def asset(n, p): return {"name": n, "browser_download_url": "file://" + p, "size": 1}
def rel(v, sums="good"):
    a = [asset(f"nekont-{v}-linux-x86_64.tar.gz", f"{D}/rel/nekont-{v}-linux-x86_64.tar.gz")]
    if sums:
        h = sha(v) if sums == "good" else "0" * 64
        open(f"{D}/rel/SHA256SUMS-{v}-{sums}", "w").write(f"{h}  nekont-{v}-linux-x86_64.tar.gz\n")
        a.append(asset("SHA256SUMS", f"{D}/rel/SHA256SUMS-{v}-{sums}"))
    return {"name": f"nekoNT {v}", "draft": False, "prerelease": False, "body": "notes", "assets": a}
w = lambda n, j: open(f"{D}/fix/{n}.json", "w").write(json.dumps(j))
w("none", [{"name": "overlay", "draft": False, "assets": [asset("nekont-libernt-overlay-8e478a2.zip", "/x")]}])
w("r1", [rel("9.9.9")]); w("r2", [rel("9.9.9"), rel("9.9.10")]); w("rbad", [rel("9.9.9", "bad")]); w("rnosums", [rel("9.9.9", None)])
# an archive with a path that leaves its folder
t = tarfile.open(f"{D}/rel/nekont-9.9.11-linux-x86_64.tar.gz", "w:gz")
for n in ("nekont-9.9.11/bin/nekont-manager", "nekont-9.9.11/../evil.txt"):
    i = tarfile.TarInfo(n); i.size = 1; t.addfile(i, io.BytesIO(b"x"))
t.close()
open(f"{D}/rel/SHA256SUMS-9.9.11", "w").write(hashlib.sha256(open(f"{D}/rel/nekont-9.9.11-linux-x86_64.tar.gz", "rb").read()).hexdigest() + "  nekont-9.9.11-linux-x86_64.tar.gz\n")
w("revil", [{"name": "evil", "draft": False, "assets": [asset("nekont-9.9.11-linux-x86_64.tar.gz", f"{D}/rel/nekont-9.9.11-linux-x86_64.tar.gz"), asset("SHA256SUMS", f"{D}/rel/SHA256SUMS-9.9.11")]}])
PY
# the package this manager "runs from" for installHere
for f in bin/nekont-manager nekont-manager nekont; do printf '#!/bin/sh\n' > "$D/pkg/$f"; chmod +x "$D/pkg/$f"; done
HOME="$D/home" NEKONT_INSTALL_DIR="$D/inst/nekont" NEKONT_TEST_FIX="$D/fix" NEKONT_TEST_PKG="$D/pkg" NEKONT_TEST_STANDIN="$D/standin" XDG_DATA_HOME="$D/xd" XDG_STATE_HOME="$D/xs" NEKONT_BIN="$D/bin" NEKONT_RUNTIME="$D/rt" QT_QPA_PLATFORM=offscreen timeout 90 "$D/t"
