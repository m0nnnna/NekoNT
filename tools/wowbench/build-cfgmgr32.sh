#!/bin/sh
# LiberNT's x64 cfgmgr32.dll with third_party/libernt-patches/0007 (device lists from the registry when no Plug and Play service answers),
# built into a folder of its own. usage: tools/wowbench/build-cfgmgr32.sh [outdir]   default tools/wowbench/build/cfgmgr32
# As tools/wowbench/build-ntdll.sh: writes NOTHING under the LiberNT tree; only the patched file is compiled, and the DLL is relinked from
# the tree's existing objects with the commands ninja would run, every output moved into <outdir>.
set -e
R=$(cd "$(dirname "$0")/../.." && pwd)
O=${1:-$R/tools/wowbench/build/cfgmgr32}
L=${LIBERNT:-$HOME/src/LiberNT}
mkdir -p "$O/symbols" "$O/obj" "$O/src/dll/win32/cfgmgr32"
O=$(cd "$O" && pwd); L=$(cd "$L" && pwd); B=$L/output-Clang-amd64-debug
[ -f "$B/dll/win32/cfgmgr32/cfgmgr32.dll" ] || { echo "no LiberNT build in $B" >&2; exit 1; }
sums() { sha256sum "$B/dll/win32/cfgmgr32/cfgmgr32.dll" "$B/symbols/cfgmgr32.dll"; }
before=$(sums)
rm -rf "$O/src/dll/win32/cfgmgr32"; mkdir -p "$O/src/dll/win32/cfgmgr32"; cp "$L"/dll/win32/cfgmgr32/*.c "$L"/dll/win32/cfgmgr32/*.h "$O/src/dll/win32/cfgmgr32/"
if ! grep -q 'CfgmgrRegistryDevNodeProperty' "$O/src/dll/win32/cfgmgr32/cfgmgr.c"; then   # already there if apply.sh patched the tree
    (cd "$O/src" && GIT_CEILING_DIRECTORIES="$O" git apply "$R/third_party/libernt-patches/0007-cfgmgr32-registry-without-pnp-service.patch")
fi
grep -q 'CfgmgrRegistryDevNodeProperty' "$O/src/dll/win32/cfgmgr32/cfgmgr.c" || { echo "the patch did not change cfgmgr.c" >&2; exit 1; }
status=0
python3 - "$L" "$B" "$O" <<'EOF' || status=$?
import re, subprocess, sys
L, B, O = sys.argv[1:]
old_obj = "dll/win32/cfgmgr32/CMakeFiles/cfgmgr32.dir/cfgmgr.c.obj"
new_obj = O + "/obj/cfgmgr.c.obj"
cmds = subprocess.run(["ninja", "-t", "commands", "dll/win32/cfgmgr32/cfgmgr32.dll"], cwd=B, capture_output=True, text=True, check=True).stdout.splitlines()
compile_ = [c for c in cmds if c.endswith(" -c " + L + "/dll/win32/cfgmgr32/cfgmgr.c")]
link = [c for c in cmds if " -o dll/win32/cfgmgr32/cfgmgr32.dll " in c]
if len(compile_) != 1 or len(link) != 1:
    sys.exit(f"expected one compile and one link command, found {len(compile_)} and {len(link)}: has the tree's build changed?")
def run(cmd):
    # nothing may name an output inside the LiberNT build
    for tok in cmd.split():
        if tok in ("dll/win32/cfgmgr32/cfgmgr32.dll", B + "/dll/win32/cfgmgr32/cfgmgr32.dll", B + "/symbols/cfgmgr32.dll"):
            sys.exit(f"refusing to run a command that still names {tok}")
    subprocess.run(cmd, shell=True, cwd=B, check=True)
c = compile_[0]
c = c.replace("-MT " + old_obj, "-MT " + new_obj).replace("-MF " + old_obj + ".d", "-MF " + new_obj + ".d").replace("-o " + old_obj, "-o " + new_obj)
c = c.replace(" -c " + L + "/dll/win32/cfgmgr32/cfgmgr.c", " -c " + O + "/src/dll/win32/cfgmgr32/cfgmgr.c")
if old_obj in c:
    sys.exit("the compile command still writes the tree's object")
run(c)
steps = link[0].split(" && ")
for step in steps:
    if step == ":" or step.startswith("cd "):
        continue
    program = step.split()[0].rsplit("/", 1)[-1]
    if program not in ("clang", "llvm-strip", "symz", "pefixup"):
        sys.exit(f"unknown link step {program}: has the tree's build changed?")
    step = step.replace(B + "/symbols/cfgmgr32.dll", O + "/symbols/cfgmgr32.dll").replace(B + "/dll/win32/cfgmgr32/cfgmgr32.dll", O + "/cfgmgr32.dll")
    step = " ".join(O + "/cfgmgr32.dll" if t == "dll/win32/cfgmgr32/cfgmgr32.dll" else new_obj if t == old_obj else t for t in step.split(" "))
    if program == "clang" and new_obj not in step:
        sys.exit("the link command does not name the placeholder object: nothing to replace")
    run(step)
EOF
[ "$(sums)" = "$before" ] || { echo "ERROR: LiberNT's own cfgmgr32 changed" >&2; exit 1; }
[ $status = 0 ] || exit $status
echo "built $O/cfgmgr32.dll; LiberNT's own cfgmgr32 is unchanged"
