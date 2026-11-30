#!/bin/sh
# LiberNT's x64 ntdll with third_party/libernt-patches/0006 (the user-mode performance counter), built into a folder of its own.
# usage: tools/wowbench/build-ntdll.sh [outdir]      default tools/wowbench/build/ntdll       LIBERNT=<tree> overrides ~/src/LiberNT
# Writes NOTHING under the LiberNT tree: nekoNT's sysroot links into its build output. The patch is applied to a copy; only the new file is
# compiled, and ntdll is relinked from the tree's existing objects with the commands ninja would run, every output moved into <outdir>.
set -e
R=$(cd "$(dirname "$0")/../.." && pwd)
O=${1:-$R/tools/wowbench/build/ntdll}
L=${LIBERNT:-$HOME/src/LiberNT}
mkdir -p "$O/symbols" "$O/obj" "$O/src/dll/ntdll"
O=$(cd "$O" && pwd); L=$(cd "$L" && pwd); B=$L/output-Clang-amd64-debug
[ -f "$B/dll/ntdll/ntdll.dll" ] || { echo "no LiberNT build in $B" >&2; exit 1; }
sums() { sha256sum "$B/dll/ntdll/ntdll.dll" "$B/symbols/ntdll.dll"; }
before=$(sums)
rm -rf "$O/src/dll/ntdll/rtl"; cp "$L/dll/ntdll/CMakeLists.txt" "$O/src/dll/ntdll/CMakeLists.txt"
if grep -q 'rtl/amd64/perfctr.c' "$O/src/dll/ntdll/CMakeLists.txt"; then   # the patch is already in the tree (apply.sh): use its file
    mkdir -p "$O/src/dll/ntdll/rtl/amd64"; cp "$L/dll/ntdll/rtl/amd64/perfctr.c" "$O/src/dll/ntdll/rtl/amd64/"
else
    (cd "$O/src" && GIT_CEILING_DIRECTORIES="$O" git apply "$R/third_party/libernt-patches/0006-ntdll-amd64-user-qpc.patch")
fi
[ -f "$O/src/dll/ntdll/rtl/amd64/perfctr.c" ] || { echo "the patch did not produce rtl/amd64/perfctr.c" >&2; exit 1; }
status=0
python3 - "$L" "$B" "$O" <<'EOF' || status=$?
import re, subprocess, sys
L, B, O = sys.argv[1:]
cmds = subprocess.run(["ninja", "-t", "commands", "dll/ntdll/ntdll.dll"], cwd=B, capture_output=True, text=True, check=True).stdout.splitlines()
old_obj = "dll/ntdll/CMakeFiles/ntdll.dir/rtl/noperfctr.c.obj"
new_obj = O + "/obj/perfctr.c.obj"
compile_ = [c for c in cmds if c.endswith(" -c " + L + "/dll/ntdll/rtl/noperfctr.c")]
link = [c for c in cmds if " -o dll/ntdll/ntdll.dll " in c]
if len(compile_) != 1 or len(link) != 1:
    sys.exit(f"expected one compile and one link command, found {len(compile_)} and {len(link)}: has the tree's build changed?")
def run(cmd):
    # nothing may name an output inside the LiberNT build
    for tok in cmd.split():
        if tok in ("dll/ntdll/ntdll.dll", B + "/dll/ntdll/ntdll.dll", B + "/symbols/ntdll.dll"):
            sys.exit(f"refusing to run a command that still names {tok}")
    subprocess.run(cmd, shell=True, cwd=B, check=True)
c = compile_[0]
c = c.replace("-MT " + old_obj, "-MT " + new_obj).replace("-MF " + old_obj + ".d", "-MF " + new_obj + ".d").replace("-o " + old_obj, "-o " + new_obj)
c = c.replace(" -c " + L + "/dll/ntdll/rtl/noperfctr.c", " -c " + O + "/src/dll/ntdll/rtl/amd64/perfctr.c")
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
    step = step.replace(B + "/symbols/ntdll.dll", O + "/symbols/ntdll.dll").replace(B + "/dll/ntdll/ntdll.dll", O + "/ntdll.dll")
    step = " ".join(O + "/ntdll.dll" if t == "dll/ntdll/ntdll.dll" else new_obj if t == old_obj else t for t in step.split(" "))
    if program == "clang" and new_obj not in step:
        sys.exit("the link command does not name the placeholder object: nothing to replace")
    run(step)
EOF
[ "$(sums)" = "$before" ] || { echo "ERROR: LiberNT's own ntdll changed" >&2; exit 1; }
[ $status = 0 ] || exit $status
echo "built $O/ntdll.dll; LiberNT's own ntdll is unchanged"
