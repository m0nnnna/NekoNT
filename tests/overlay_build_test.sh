#!/bin/sh
# Host test for tools/build-libernt-overlay.sh (and third_party/libernt-patches/apply.sh) with a fake LiberNT checkout and stand-in
# configure.sh and ninja. Nothing of LiberNT is built here.
cd "$(dirname "$0")/.." || exit 1
R=$(pwd)
T=$(mktemp -d) || exit 1
trap 'rm -rf "${T:?}"' EXIT
fails=0
ok()  { echo "PASS $1"; }
bad() { echo "FAIL $1"; tail -6 "$T/log" 2>/dev/null | sed 's/^/    /'; fails=1; }
COMMIT=1111111111111111111111111111111111111111

# a copy of the scripts with one stand-in patch
N="$T/neko nt"
mkdir -p "$N/tools" "$N/third_party/libernt-patches"
cp "$R/third_party/libernt-patches/apply.sh" "$N/third_party/libernt-patches/"
cp "$R"/tools/*.sh "$N/tools/"
printf "LIBERNT_URL='x'\nLIBERNT_ASSET='x'\nLIBERNT_SHA256='x'\nLIBERNT_COMMIT='$COMMIT'\nOVERLAY_URL=''\nOVERLAY_SHA256=''\n" > "$N/third_party/libernt.lock"
cat > "$N/third_party/libernt-patches/0001-fix.patch" <<'P'
diff --git a/dll/x.c b/dll/x.c
--- a/dll/x.c
+++ b/dll/x.c
@@ -1 +1 @@
-broken
+fixed
P

# stand-in tools: ninja "builds" each target it is asked for
mkdir "$T/bin"
cat > "$T/bin/ninja" <<'S'
#!/bin/sh
[ "${1:-}" = -C ] || exit 9
cd "$2" || exit 9; shift 2
[ -z "${FAKE_NINJA_FAIL:-}" ] || exit 1
for t in "$@"; do mkdir -p "$(dirname "$t")"; echo "built $t" > "$t"; done
S
chmod +x "$T/bin/ninja"
for t in flex bison ccache wget glslangValidator cmake; do printf '#!/bin/sh\nexit 0\n' > "$T/bin/$t"; chmod +x "$T/bin/$t"; done

# the checkout: inside another git repository, as an unpacked source archive under NekoNT's .cache/ is
git init -q "$T/outer" && printf '/cache/\n' > "$T/outer/.gitignore"
fresh() {
    rm -rf "${T:?}/outer/cache"; C="$T/outer/cache/co"; mkdir -p "$C/dll"; echo broken > "$C/dll/x.c"
    echo "GPL stand-in" > "$C/COPYING"; echo "LGPL stand-in" > "$C/COPYING.LIB"
    cat > "$C/configure.sh" <<'S'
#!/bin/sh
echo "$@" >> configure.args
mkdir -p output-Clang-amd64-debug/_wow64_i386 && : > output-Clang-amd64-debug/build.ninja
S
    chmod +x "$C/configure.sh"
}
run() { PATH="$T/bin:$PATH" "$N/tools/build-libernt-overlay.sh" "$C" "$T/out dir" > "$T/log" 2>&1; }
Z="$T/out dir/nekont-libernt-overlay-1111111.zip"

fresh
if run && [ "$(cat "$C/dll/x.c")" = fixed ]; then ok patches-applied-inside-another-repository; else bad patches-applied-inside-another-repository; fi
python3 - "$Z" > "$T/list" 2>> "$T/log" <<'PY'
import sys, zipfile
z = zipfile.ZipFile(sys.argv[1])
for n in sorted(z.namelist()): print(n)
print(z.read('SOURCE.txt').decode())
print(z.read('Windows/SysWOW64/wininet.dll').decode())
PY
want="mf combase windows.security.authorization.appcapabilityaccess comdlg32 cfgmgr32 dnsapi iphlpapi kernel32 msafd mswsock ntdll user32 wininet"
good=1
for d in $want; do grep -qx "Windows/system32/$d.dll" "$T/list" || good=; done
for d in $want; do grep -qx "Windows/SysWOW64/$d.dll" "$T/list" || good=; done
[ "$(grep -c '^Windows/.*\.dll$' "$T/list")" = 26 ] || good=
grep -qx "Windows/system32/win32k.sys" "$T/list" || good=
grep -q '^built dll/win32/wininet/wininet.dll' "$T/list" || good=
if [ -n "$good" ]; then ok twenty-six-dlls-in-their-folders; else bad twenty-six-dlls-in-their-folders; fi
if grep -q "$COMMIT" "$T/list" && grep -q 'github.com/LiberNT/LiberNT' "$T/list" && grep -qx 'nekont/third_party/libernt-patches/0001-fix.patch' "$T/list"; then ok source-and-patches-identified; else bad source-and-patches-identified; fi
# what someone who receives the archive needs: the license texts, the changes and their date, and everything to build it again
if grep -qx 'licenses/COPYING' "$T/list" && grep -qx 'licenses/COPYING.LIB' "$T/list"; then ok license-texts-included; else bad license-texts-included; fi
if grep -q "modified.*$(date +%Y-%m-%d)" "$T/list" && grep -q "LiberNT-$COMMIT.tar.gz" "$T/list"; then ok change-date-and-source-file-named; else bad change-date-and-source-file-named; fi
rm -rf "$T/unpacked"; python3 -c 'import sys, zipfile; zipfile.ZipFile(sys.argv[1]).extractall(sys.argv[2])' "$Z" "$T/unpacked" 2>> "$T/log"
fresh
if PATH="$T/bin:$PATH" sh "$T/unpacked/nekont/tools/build-libernt-overlay.sh" "$C" "$T/again" > "$T/log" 2>&1 && [ -f "$T/again/${Z##*/}" ]; then ok archive-carries-what-rebuilds-it; else bad archive-carries-what-rebuilds-it; fi
fresh; run > /dev/null 2>&1

if grep -q -- '--no-feeds-update' "$C/configure.args" && grep -q -- '-a amd64' "$C/configure.args"; then ok configured-without-extra-sources; else bad configured-without-extra-sources; fi

rm -f "$Z"; if run && [ -f "$Z" ] && [ "$(wc -l < "$C/configure.args")" = 1 ]; then ok rerun-reuses-the-configured-build; else bad rerun-reuses-the-configured-build; fi
rm -f "$Z"; if ! (FAKE_NINJA_FAIL=1; export FAKE_NINJA_FAIL; run) && [ ! -e "$Z" ]; then ok failed-build-makes-no-archive; else bad failed-build-makes-no-archive; fi

fresh; (cd "$C" && git init -q && git add -A && git -c user.name=t -c user.email=t@t commit -qm x)
if ! run && grep -q "$COMMIT" "$T/log" && [ "$(cat "$C/dll/x.c")" = broken ]; then ok other-commit-refused; else bad other-commit-refused; fi

fresh; rm "$C"/COPYING*; rm -f "$Z"
if ! run && [ ! -e "$Z" ] && grep -qi 'license' "$T/log"; then ok no-license-texts-no-archive; else bad no-license-texts-no-archive; fi

# LiberNT's configure.sh installs missing tools itself with sudo: it must not get that far
fresh; rm "$T/bin/flex"
mkdir "$T/min"; for t in sh bash dirname basename git python3 cat mkdir rm cp mktemp sha256sum cut sed grep printf head tr; do p=$(command -v $t) && ln -sf "$p" "$T/min/$t"; done
if ! (PATH="$T/bin:$T/min" "$N/tools/build-libernt-overlay.sh" "$C" "$T/out dir" > "$T/log" 2>&1) && grep -q 'flex' "$T/log" && [ ! -e "$C/configure.args" ]; then ok missing-tool-stops-before-configure; else bad missing-tool-stops-before-configure; fi

# apply.sh itself, run the plain way on a folder inside another repository
fresh
if (cd "$T/outer" && sh "$N/third_party/libernt-patches/apply.sh" "$C" > "$T/log" 2>&1) && [ "$(cat "$C/dll/x.c")" = fixed ]; then ok apply-sh-never-reports-a-skipped-patch-as-applied; else bad apply-sh-never-reports-a-skipped-patch-as-applied; fi

# a change that only fits at some other line is refused: identical lines elsewhere can take it (patch 0007 once landed in another function)
fresh; printf 'first\nsecond\nbroken\n' > "$C/dll/x.c"; cp "$C/dll/x.c" "$T/x.before"
if ! sh "$N/third_party/libernt-patches/apply.sh" "$C" > "$T/log" 2>&1 && cmp -s "$C/dll/x.c" "$T/x.before" && grep -qi 'line' "$T/log"; then ok moved-change-refused; else bad moved-change-refused; fi
# and nothing is half done: with a later patch that does not fit, an earlier good one is not left applied
fresh; printf 'diff --git a/dll/y.c b/dll/y.c\n--- a/dll/y.c\n+++ b/dll/y.c\n@@ -1 +1 @@\n-old\n+new\n' > "$N/third_party/libernt-patches/0002-second.patch"
printf 'pad\nold\n' > "$C/dll/y.c"
if ! sh "$N/third_party/libernt-patches/apply.sh" "$C" > "$T/log" 2>&1 && [ "$(cat "$C/dll/x.c")" = broken ]; then ok nothing-applied-unless-all-fit; else bad nothing-applied-unless-all-fit; fi
rm "$N/third_party/libernt-patches/0002-second.patch"
fresh
if sh "$N/third_party/libernt-patches/apply.sh" "$C" > "$T/log" 2>&1 && sh "$N/third_party/libernt-patches/apply.sh" "$C" >> "$T/log" 2>&1 && grep -q 'already applied' "$T/log"; then ok applying-twice-is-fine; else bad applying-twice-is-fine; fi

exit $fails
