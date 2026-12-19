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
# 0015 (the LFH turns on for sizes allocated often and grows a busy bucket's user blocks, one active block per thread slot): applied to a copy of the tree's heaplfh.c unless the tree already has it
mkdir -p "$O/src/sdk/lib/rtl"; cp "$L/sdk/lib/rtl/heaplfh.c" "$O/src/sdk/lib/rtl/heaplfh.c"
if ! grep -q RTLP_LFH_USAGE_ACTIVATE "$O/src/sdk/lib/rtl/heaplfh.c"; then
    (cd "$O/src" && GIT_CEILING_DIRECTORIES="$O" git apply "$R/third_party/libernt-patches/0015-rtl-lfh-per-thread-active-blocks.patch")
fi
grep -q RTLP_LFH_USAGE_ACTIVATE "$O/src/sdk/lib/rtl/heaplfh.c" || { echo "0015 did not apply to heaplfh.c" >&2; exit 1; }
# 0016 (a critical section's dynamic spin count grows back and keeps a floor): the same way, for critical.c
# NO_0016=1 leaves critical.c as the tree has it (for an A/B of the patch)
cp "$L/sdk/lib/rtl/critical.c" "$O/src/sdk/lib/rtl/critical.c"
if [ -z "$NO_0016" ]; then
    if ! grep -q RTLP_MIN_DYNAMIC_SPIN_COUNT "$O/src/sdk/lib/rtl/critical.c"; then
        (cd "$O/src" && GIT_CEILING_DIRECTORIES="$O" git apply "$R/third_party/libernt-patches/0016-rtl-critical-section-dynamic-spin-recovers.patch")
    fi
    grep -q RTLP_MIN_DYNAMIC_SPIN_COUNT "$O/src/sdk/lib/rtl/critical.c" || { echo "0016 did not apply to critical.c" >&2; exit 1; }
fi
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
# rtl/workitem.c is rebuilt from the tree's source (its thread pool fix) into a private copy of librtl.a
wi_src = L + "/sdk/lib/rtl/workitem.c"
wi_old = "sdk/lib/rtl/CMakeFiles/rtl.dir/workitem.c.obj"
wi_new = O + "/obj/workitem.c.obj"
rtl_new = O + "/obj/librtl.a"
wc = [x for x in cmds if x.endswith(" -c " + wi_src)]
if len(wc) != 1:
    sys.exit(f"expected one workitem.c compile command, found {len(wc)}")
wc = wc[0].replace("-MT " + wi_old, "-MT " + wi_new).replace("-MF " + wi_old + ".d", "-MF " + wi_new + ".d").replace("-o " + wi_old, "-o " + wi_new)
if wi_old in wc:
    sys.exit("the workitem compile command still writes the tree's object")
run(wc)
# rtl/heaplfh.c from the copy 0015 was applied to (above)
def rtl_rebuild(name):   # compile the patched copy of sdk/lib/rtl/<name> into our own object, with the tree's command
    src = L + "/sdk/lib/rtl/" + name
    old = "sdk/lib/rtl/CMakeFiles/rtl.dir/" + name + ".obj"
    new = O + "/obj/" + name + ".obj"
    c = [x for x in cmds if x.endswith(" -c " + src)]
    if len(c) != 1:
        sys.exit(f"expected one {name} compile command, found {len(c)}")
    c = c[0].replace("-MT " + old, "-MT " + new).replace("-MF " + old + ".d", "-MF " + new + ".d").replace("-o " + old, "-o " + new)
    c = c.replace(" -c " + src, " -c " + O + "/src/sdk/lib/rtl/" + name)
    if old in c:
        sys.exit(f"the {name} compile command still writes the tree's object")
    run(c)
    return new
hl_new = rtl_rebuild("heaplfh.c")
cr_new = rtl_rebuild("critical.c")
import os, shutil
ar = shutil.which("llvm-ar") or "/home/mino/.local/opt/rosbe/llvm/bin/llvm-ar"
rtl_dir = B + "/sdk/lib/rtl"
members = subprocess.run([ar, "t", rtl_dir + "/librtl.a"], capture_output=True, text=True, check=True).stdout.split()
swap = {"/workitem.c.obj": wi_new, "/heaplfh.c.obj": hl_new, "/critical.c.obj": cr_new}
members = [next((v for k, v in swap.items() if m.endswith(k)), os.path.join(rtl_dir, m)) for m in members]
if any(v not in members for v in swap.values()):
    sys.exit("librtl.a lacks workitem.c.obj, heaplfh.c.obj or critical.c.obj")
if os.path.exists(rtl_new):
    os.remove(rtl_new)
subprocess.run([ar, "rcsT", rtl_new] + members, check=True)   # thin archive pointing at the tree's objects plus ours
steps = link[0].split(" && ")
for step in steps:
    if step == ":" or step.startswith("cd "):
        continue
    program = step.split()[0].rsplit("/", 1)[-1]
    if program not in ("clang", "llvm-strip", "symz", "pefixup"):
        sys.exit(f"unknown link step {program}: has the tree's build changed?")
    step = step.replace(B + "/symbols/ntdll.dll", O + "/symbols/ntdll.dll").replace(B + "/dll/ntdll/ntdll.dll", O + "/ntdll.dll")
    step = " ".join(O + "/ntdll.dll" if t == "dll/ntdll/ntdll.dll" else new_obj if t == old_obj else rtl_new if t == "sdk/lib/rtl/librtl.a" else t for t in step.split(" "))
    if program == "clang" and rtl_new not in step:
        sys.exit("the link command does not name librtl.a")
    if program == "clang" and new_obj not in step:
        sys.exit("the link command does not name the placeholder object: nothing to replace")
    run(step)
EOF
[ "$(sums)" = "$before" ] || { echo "ERROR: LiberNT's own ntdll changed" >&2; exit 1; }
[ $status = 0 ] || exit $status
echo "built $O/ntdll.dll; LiberNT's own ntdll is unchanged"
