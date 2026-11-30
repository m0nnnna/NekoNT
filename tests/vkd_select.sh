#!/bin/bash
# Which build runs which program (NT_DIRECT): chains of tests/vkd_child.c started under either binary, across child launches.
# usage: tests/vkd_select.sh [nekovk-outdir]     prints one PASS/FAIL line per case; exit status 1 on any failure
R=$(cd "$(dirname "$0")/.." && pwd)
B=$R/tools/wowbench/build
DLL=$(cd "${1:-$B/nekovk}" && pwd) || exit 2
PFX=$B/testprefix
LOG=$B/select-logs; mkdir -p "$LOG"
APP="$PFX/c/Program Files/Vkd Test"; mkdir -p "$APP"
cp "$DLL/tests/vkd_child.exe" "$APP/Direct App.exe" && cp "$DLL/tests/vkd_child.exe" "$APP/helper.exe" && cp "$DLL/tests/vkd_child32.exe" "$APP/old32.exe" || exit 2
for pair in "x64:system32" "i386:SysWOW64"; do rm -f "$PFX/c/Windows/${pair#*:}/nekovk.dll"; cp "$DLL/${pair%%:*}/nekovk.dll" "$PFX/c/Windows/${pair#*:}/nekovk.dll" || exit 2; done
restore() { [ -e "$B/ntlayer-direct.hidden" ] && mv "$B/ntlayer-direct.hidden" "$B/ntlayer-direct"; }
trap restore EXIT
W='C:\Program Files\Vkd Test'
FAILS=0

# case <name> <start binary> <chain of names...> -- <expected route per process: direct | none | bridge:<reason>>   env in $E
check() {
  local name=$1 bin=$2; shift 2
  local chain=() expect=()
  while [ "$1" != -- ]; do chain+=("$W\\$1"); shift; done; shift; expect=("$@")
  rm -f "$PFX/c/chain.txt"
  local rest=() c; for c in "${chain[@]:1}"; do rest+=("\"$c\""); done   # ntlayer passes arguments as written: quote the spaces
  (cd "$B" && env -u NT_DIRECT NT_QUIET=1 NT_WIN32K=1 NT_W32K_SESSION=1 NT_GPU=1 NT_AUDIO=none NT_WATCHDOG=120 NT_VKD_LOG=1 "${E[@]}" \
      timeout 150 "./$bin" "$PFX" "${chain[0]}" 'C:\chain.txt' "${rest[@]}" >"$LOG/$name.out" 2>"$LOG/$name.err")
  local why="" i=0 line
  local lines=(); [ -f "$PFX/c/chain.txt" ] && mapfile -t lines < <(tr -d '\r' <"$PFX/c/chain.txt")
  [ ${#lines[@]} = ${#expect[@]} ] || why="expected ${#expect[@]} processes, got ${#lines[@]};"
  for line in "${lines[@]}"; do
    IFS='|' read -r exe pid verdict <<<"$line"
    local want=${expect[$i]:-?} got n
    n=$(grep -ac "\[gpu\] route: .*\[$pid " "$LOG/$name.err")
    got=none
    if [ "$n" -gt 0 ]; then
      got=$(grep -a "\[gpu\] route: .*\[$pid " "$LOG/$name.err" | head -1 | sed -E 's/.*route: direct driver.*/direct/; s/.*route: bridge \((.*)\) \[.*/bridge:\1/')
    fi
    [ "$verdict" = "GPU OK" ] || why="$why $exe: $verdict;"
    [ "$n" -le 1 ] || why="$why $exe: $n route lines;"
    [[ $got == $want* ]] || why="$why #$i $exe: want $want got $got;"
    i=$((i + 1))
  done
  if [ -z "$why" ]; then echo "$name|PASS"; else echo "$name|FAIL $why"; FAILS=$((FAILS + 1)); fi
}
# the build a launched program was put in (NT_VKD_LOG)
ran_in() { grep -a "\[vkd\] $2 -> " "$LOG/$1.err" | sed 's/.* -> //' | sort -u | tr '\n' ' '; }

L='NT_DIRECT=direct app.exe,old32.exe'
E=("$L"); check unlisted-parent-listed-child ntlayer helper.exe "Direct App.exe" -- none direct
E=("$L"); check chain-from-direct ntlayer-direct "Direct App.exe" helper.exe "Direct App.exe" "Direct App.exe" -- direct none direct direct
if [ "$(ran_in chain-from-direct helper.exe)" = "ntlayer " ]; then echo "unlisted-child-leaves-direct-build|PASS"; else echo "unlisted-child-leaves-direct-build|FAIL ran in: $(ran_in chain-from-direct helper.exe)"; FAILS=$((FAILS + 1)); fi
E=("$L"); check listed-start-from-static ntlayer "Direct App.exe" -- direct
E=("$L"); check unlisted-start-from-direct ntlayer-direct helper.exe -- none
E=("$L"); check listed-32bit ntlayer old32.exe -- none
E=("$L"); check listed-32bit-child ntlayer-direct "Direct App.exe" old32.exe -- direct none
mv "$B/ntlayer-direct" "$B/ntlayer-direct.hidden"
E=("$L"); check no-direct-binary ntlayer helper.exe "Direct App.exe" -- none "bridge:missing ntlayer-direct"
restore
E=("$L" NT_VKD_FAIL=probe); check probe-fails ntlayer "Direct App.exe" "Direct App.exe" -- "bridge:probe failed" "bridge:probe failed"
E=("$L" NT_VKD_FAIL=load); check load-fails ntlayer helper.exe "Direct App.exe" -- none "bridge:NT_VKD_FAIL=load"
E=(); check unset ntlayer "Direct App.exe" helper.exe -- none none
if grep -aq '\[vkd\]\|route:' "$LOG/unset.err"; then echo "unset-is-silent|FAIL"; FAILS=$((FAILS + 1)); else echo "unset-is-silent|PASS"; fi
exit $((FAILS > 0))
