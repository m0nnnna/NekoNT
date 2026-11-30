# Local nekoNT Upgrade Implementation Plan

> **For agentic workers:** REQUIRED SUB-SKILL: Use superpowers:subagent-driven-development (recommended) or superpowers:executing-plans to implement this plan task-by-task. Steps use checkbox (`- [ ]`) syntax for tracking.

**Goal:** A reversible upgrade of this computer's installed nekoNT to the set the last benchmark ran with.

**Architecture:** One Python script stages the exact files with their hashes, installs them into the install folder, its runtime and the
existing Windows environment behind a backup record written first, and restores from that record. The same script, pointed at throwaway
roots, builds the environments the pre-install checks run in.

**Tech Stack:** Python 3 standard library (reuses `tools/wowbench/bench.py`), the existing shell test runners.

**Spec:** `docs/superpowers/specs/2026-11-29-local-upgrade-design.md`

## Global Constraints

- **I never write `~/.local/opt/nekont` or `~/.local/share/nekont`.** `install` and `rollback` on the real roots are run only by the user.
  Every run of mine passes both `--install-root` and `--data-root` under `tools/wowbench/build/upgrade-check/`.
- No git commits; each task ends with `tools/wowbench/checkpoint.sh <name>`. Never revert, stash or check out the user's files.
- Nothing under `/home/mino/src/LiberNT` or `sysroot/` is written; `gpu/out`, `gpu/out32` and the repo's `ntlayer`/`ntgpu`/`ntview-wl` are not.
- The script never edits `library.json` or any other settings.
- The set: `bin/ntlayer`, `bin/ntgpu` (replaced), `bin/ntlayer-direct` (added); in runtime **and** prefix: `c/Windows/system32/ntdll.dll`,
  `c/Windows/system32/nekovk.dll`, `c/Windows/SysWOW64/nekovk.dll`, and `dxvk/x64/{d3d8,d3d9,d3d10core,d3d11,d3d12,d3d12core,dxgi}.dll`
  from Proton-GE (`dxvk/` or `vkd3d-proton/`, `x86_64-windows`).
- Benchmark record: `tools/wowbench/results/20261129-203214-nekont/nekont-build.txt`.
- Do not rebuild `tools/wowbench/build/` binaries during this plan: the set is what was benchmarked.

## Review Focus

1. **The disk fills or the script dies part way** through install or rollback: rerunning rollback restores everything. (Task 1 tests.)
2. **The manager's "reset environment"** was used between install and rollback: rollback says which files differ or are gone and changes
   nothing without `--force`; with it, the install folder and runtime are restored. (Task 1 test.)
3. **A nekoNT program is running:** install and rollback both refuse, naming it. (Task 1 tests.)
4. **`rollback` run twice**, or with nothing installed: says so, changes nothing. (Task 1 test.)
5. **Paths with spaces, or `System32` spelled differently** in the environment: found, not duplicated. (Task 1 test.)

---

### Task 1: The upgrade script

**Files:** Create `tools/wowbench/upgrade-local.py`, `tests/upgrade_local_test.py`.

**Interfaces — produces:**
```python
class Refused(Exception): ...                      # message says what and why; nothing was changed
SET: list[tuple[str, str]]                         # (kind, relpath); kind "bin" -> <install>/bin/<relpath>,
                                                   # "win" -> <install>/share/nekont/runtime/<relpath> and <data>/prefix/<relpath>
def default_sources() -> dict[str, Path]           # relpath -> file in tools/wowbench/build or Proton-GE
def stage(set_dir, sources, record) -> dict        # copies, writes set_dir/manifest.json {"files":[{"kind","rel","sha256"}]}
def install(set_dir, install_root, data_root, blockers, copy=shutil.copyfile) -> Path      # the backup folder
def status(install_root, data_root) -> list[tuple[Path, str]]                              # "new" | "previous" | "other" | "missing"
def rollback(install_root, data_root, blockers, force=False, copy=shutil.copyfile) -> list[Path]
```
`blockers` is a callable returning the lines of running programs: `nekont_running()`, nekoNT's own programs only (changed during Task 3: `bench.running_blockers` also matched any Wine or Proton program). `data_root` is the `nekont` data folder
(`~/.local/share/nekont`); backups go to `<data_root>/upgrade-backups/<time>/` with `record.json`
(`{"install_root", "files":[{"path","backup","old_sha","new_sha"}]}`, `backup`/`old_sha` null for an added file). The open backup is named
in `<data_root>/upgrade-backups/current`; `rollback` removes that pointer only after every file is restored.
CLI: `upgrade-local.py stage|install|status|rollback [--install-root P] [--data-root P] [--set-dir P] [--force]`; a `Refused` prints the
message and exits 1.

- [ ] **Step 1: Write `tests/upgrade_local_test.py`.** Temporary folders with spaces in their names, small fake files, the prefix spelling
  `c/windows/System32`. A helper hashes whole trees (excluding `upgrade-backups`). One check each:
  - `stage_refuses_mismatch`: a record whose hash for `ntdll/ntdll.dll` differs raises `Refused`; matching record stages 13 manifest entries (3 programs, 10 Windows files).
  - `install_all`: every destination in install, runtime and prefix has the staged hash; `ntlayer-direct` exists and is executable; modes of
    replaced files unchanged; a fake `library.json`, `prefix/system.reg` and an extra DLL are untouched; no new `system32` folder appeared.
  - `roundtrip`: after `rollback`, all three trees hash as before and `ntlayer-direct` is gone.
  - `interrupted_install`: `copy` raises `OSError(28, "No space left")` on its 6th call; `record.json` already lists every file; `rollback`
    restores the trees exactly; no `*.upgrade-tmp` remains.
  - `interrupted_rollback`: `copy` raises part way through rollback; a second `rollback` completes it.
  - `refuses`: a tampered staged file; a symlink destination; a missing destination other than `ntlayer-direct`; a non-empty `blockers`
    (install and rollback); a second install before rollback. Each raises `Refused` and leaves the trees unchanged.
  - `changed_later`: one installed file rewritten: `status` says `other`; `rollback` raises `Refused` naming it, trees unchanged; with
    `force=True` all are restored.
  - `reset_prefix`: prefix deleted after install: `rollback` refuses; with `force=True` bin and runtime are restored and nothing is created
    under the missing prefix.
  - `nothing_installed`: `rollback` raises `Refused` before any install and after a completed rollback.
  - `cli`: `install` with only one of `--install-root` / `--data-root` exits 2.
- [ ] **Step 2: Run** `python3 tests/upgrade_local_test.py`. Expected: fails, no `upgrade-local.py`.
- [ ] **Step 3: Implement.** Resolve each path component case-insensitively. All checks before any change. Write backups, then `record.json`
  and `current`, then replace: copy to `<name>.upgrade-tmp`, set the mode (the old file's; 0755 for the added one), `os.replace`. Rollback
  treats a file already at `old_sha` (or an added file already gone) as restored, which makes it rerunnable. `--install-root` and
  `--data-root` must be given together or not at all.
- [ ] **Step 4: Run** the tests. Expected: `PASS`.
- [ ] **Step 5:** `tools/wowbench/checkpoint.sh upgrade-script`.

### Task 2: Let the test runners use another environment and binary folder

**Files:** Modify `tests/gpu_regress.sh`, `tests/qpc_run.sh`, `tests/affinity_run.sh`.

**Interfaces — produces:** `NT_TEST_PREFIX=<dir>` replaces each runner's test environment. In `gpu_regress.sh`, with `NTLAYER` set, a
direct test runs `<dirname NTLAYER>/ntlayer-direct` from that folder (today it always takes `tools/wowbench/build/ntlayer-direct`).

- [ ] **Step 1: Run** `ONLY=vkfill DIRECT=1 NTLAYER=/nonexistent/ntlayer tests/gpu_regress.sh tools/wowbench/build/nekovk`. Expected today:
  `vkfill|rc=0 GPU OK` — the setting is ignored, which is the fault.
- [ ] **Step 2: Implement** the two behaviours.
- [ ] **Step 3: Run** the Step 1 command. Expected: no `GPU OK`. Then the same with the real `NTLAYER=tools/wowbench/build/ntlayer`:
  `vkfill|rc=0 GPU OK`.
- [ ] **Step 4:** `tools/wowbench/checkpoint.sh upgrade-runners`.

### Task 3: Stage the set, check it, rehearse

All under `C=tools/wowbench/build/upgrade-check`; `I=$C/opt/nekont`, `D=$C/data/nekont`.

- [ ] **Step 1:** `python3 tools/wowbench/upgrade-local.py stage`. Expected: 13 entries, 5 matched against the benchmark record.
- [ ] **Step 2:** Make the copies: `cp -a ~/.local/opt/nekont $I` and `cp -a ~/.local/opt/nekont/share/nekont/runtime $D/prefix` (reads
  only; into a new, empty `$C`). Save a hash list of both trees.
- [ ] **Step 3:** `upgrade-local.py install --install-root $I --data-root $D`, then `status` with the same roots. Expected: every file `new`.
- [ ] **Step 4: Checks on the staged set**, with `NT_TEST_PREFIX` pointing at a copy of `$D/prefix` for each runner and the binaries in
  `$I/bin`: `tests/qpc_run.sh` (both binaries, `$D/prefix/c/Windows/system32/ntdll.dll`), `tests/affinity_run.sh nekont` (both),
  `tests/gpu_regress.sh` direct and bridge with a DLL folder holding the staged `nekovk.dll` files beside the built test programs.
  Expected: all pass except bridge `vkd_threads` SLOW-EXIT. Confirm from the logs that the d3d tests loaded the staged Direct3D files
  (compare the environment's `dxvk/x64` hashes with the manifest before and after).
- [ ] **Step 5: Rehearsal through the copied launcher:** with `XDG_DATA_HOME=$C/data XDG_STATE_HOME=$C/state`, run
  `$I/bin/nekont` on the 64-bit and 32-bit affinity test programs, once with `NT_DIRECT=affinity.exe`. Expected: both `SUMMARY pass=13
  fail=0`; the log shows `user-mode timer on`.
- [ ] **Step 6:** `rollback` with the same roots; hash both trees again. Expected: identical to Step 2's list, except files the test runs
  themselves created in `$D` (list them; none may be among the 23 destinations).
- [ ] **Step 7:** Interrupted and changed cases once on the copies: install, change one file, `rollback` (expected: refuses, naming it),
  `rollback --force` (expected: trees as before).
- [ ] **Step 8:** `tools/wowbench/checkpoint.sh upgrade-checked`; record results in `tools/wowbench/build/checkpoints/qpc-progress.md`.

### Task 4: Review and hand over

- [ ] **Step 1:** One independent review of the script, its tests and the rehearsal evidence. Fix Critical and Important findings test-first.
- [ ] **Step 2:** `upgrade-local.py status` on the real roots (it only reads). Expected: it says no upgrade is installed and exits 1.
- [ ] **Step 3:** Give the user the commands: close nekoNT and its manager, `python3 tools/wowbench/upgrade-local.py install`, `status`, the
  two settings changes from the spec, and `rollback`. After they play, read the log for `route: direct driver` and `user-mode timer on`.
