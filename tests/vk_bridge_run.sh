#!/bin/sh
# Which Vulkan driver a program gets, 64- and 32-bit: NekoNT's GPU bridge (nekovk.dll) with NT_GPU=1, even though the system tree
# may list a software driver of its own, and that software driver (64-bit) with NT_GPU unset.
# usage: tests/vk_bridge_run.sh <ntlayer> <sysroot>   (needs vkfill.exe and vkfill32.exe in the tree: gpu/build.sh with NEKONT_TESTS=1)
[ $# = 2 ] || { sed -n 2,4p "$0"; exit 2; }
NT=$1; ROOT=$2; fail=0
d=$(mktemp -d) || exit 1
run() {   # program, NT_GPU value or empty
    env -u NT_QUIET -u NT_GPU ${2:+NT_GPU=$2} timeout 90 "$NT" "$ROOT" "C:\\windows\\system32\\$1.exe" > "$d/out" 2> "$d/trace"
    status=$?
}
mapped() { grep -qi "mapped image .*\\\\$1" "$d/trace"; }
ran() { [ $status = 0 ] && grep -q 'GPU OK' "$d/out"; }
report() { if [ "$1" = 0 ]; then echo "PASS $2"; else echo "FAIL $2 (exit $status: $(tr -d '\r' < "$d/out" | tail -n 2 | tr '\n' '|'))"; fail=1; fi; }

for t in vkfill vkfill32; do
    run $t 1;  ran && mapped nekovk.dll; report $? "$t-bridge-with-NT_GPU"
done
run vkfill ''; ran && mapped vulkan_lvp.dll; report $? vkfill-software-driver-without-NT_GPU
rm -r "$d"
exit $fail
