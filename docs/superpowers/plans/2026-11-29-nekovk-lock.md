# nekovk Shorter Lock Holds Implementation Plan

> **For agentic workers:** REQUIRED SUB-SKILL: Use superpowers:subagent-driven-development (recommended) or superpowers:executing-plans to implement this plan task-by-task. Steps use checkbox (`- [ ]`) syntax for tracking.

**Goal:** Reduce the time threads spend waiting on `cs` in `gpu/nekovk.c`, and measure whether that helps WoW.

**Architecture:** Queued commands are encoded into a per-thread buffer, and `cs` is taken only to append the sealed record to the one shared queue. `cs` also gets a spin count. Both are switchable by guest environment variable, and the test DLL reaches WoW only through `tools/wowbench/bench.py`, which restores the original.

**Tech Stack:** C (mingw-w64 x86_64; rosbe clang for i386), Python generator `gpu/gen_vkbridge.py`, GLSL to SPIR-V with `glslangValidator`, Python benchmark harness.

**Spec:** `docs/superpowers/specs/2026-11-29-nekovk-lock-design.md`

## Global Constraints

- One shared request queue stays. Its append order is the host's replay order.
- `gpu/nekovk.c` and `gpu/gen_vkbridge.py` have uncommitted work: build on it, never revert it.
- **No commits** (the user has not asked for any, and these files hold their uncommitted work). Where a task would commit, save `git diff -- <task files>` to `tools/wowbench/build/checkpoints/task-N.diff` instead.
- Never write `gpu/out`, `gpu/out32`, the repo's `ntgpu`, `ntlayer`, `ntview-wl`, or anything under `~/.local/opt/nekont`. In particular, do not run `gpu/build.sh`: it overwrites `ntgpu`.
- Test DLLs go to `tools/wowbench/build/nekovk/x64/nekovk.dll` and `tools/wowbench/build/nekovk/i386/nekovk.dll` (ignored by git).
- Switches (guest variables; from the host with the `NTENV_` prefix): `NEKOVK_LOCKENC=1` encodes under the lock as today; `NEKOVK_SPIN=<n>` is the spin count, `0` is today's behaviour; the starting default is private encoding on and spin `4000`.
- Tests run in their own Windows environment, `tools/wowbench/build/testprefix` (a copy of `~/.local/opt/nekont/share/nekont/runtime`), never in `~/.local/share/nekont/prefix`.

## Review Focus

1. A record larger than the private buffer: it takes the locked path and arrives intact, never dropped (Task 3, `NEKOVK_PRIVBUF=64`).
2. One thread resets its descriptor pool while others allocate: a released set id is never reused ahead of the reset record (Task 2 resets every iteration).
3. Many short-lived threads record commands: no crash, and memory does not grow without bound when threads exit (Task 3, churn mode).
4. Enough queued bytes to wrap the async request area (`VKB_QWRAP`, 12 MB) while several threads append: no corrupt or reordered records (Task 2 volume).
5. A 32-bit program: same results as 64-bit (every run in Tasks 2 to 5 is done for both).

---

### Task 1: Build the bridge DLL on its own, and let the harness load it

**Files:**
- Create: `gpu/build-nekovk.sh`
- Create: `tests/gpu_regress.sh`
- Modify: `tools/wowbench/bench.py` (`prepare`, `run`, `nekovk_symbol`, `waits`)

**Interfaces:**
- Produces: `gpu/build-nekovk.sh [outdir]` (default `tools/wowbench/build/nekovk`) writes `<outdir>/x64/nekovk.dll`, `<outdir>/i386/nekovk.dll` and `<outdir>/vkb_gen.h`. It uses the compiler flags of `gpu/build.sh` verbatim.
- Produces: `tests/gpu_regress.sh <nekovk-outdir> [NAME=VALUE ...]` installs those DLLs into the test prefix, runs the list below with the given extra environment, and prints one `name|result` line per test.
- Produces: `bench.NEKOVK = HERE / "build/nekovk"`. When it exists, a nekoNT run backs up and replaces `prefix/c/Windows/system32/nekovk.dll` (from `x64`) and `prefix/c/Windows/SysWOW64/nekovk.dll` (from `i386`) through the existing `backup`/`replace`/`restore`.

- [ ] **Step 1: Write `tests/gpu_regress.sh`** with this list and result rules: `d3d9`, `d3d9_32`, `d3d11`, `d3d12` report their `SUMMARY total=N fail=M` line (`NT_DXVK=1`); `vkfill`, `vkfill32` report `GPU OK` or `MISMATCH` from stdout; `vkpresent`, `vkpresent32` report `PRESENT <word>`. Launch each as `tools/wowbench/build/ntlayer <testprefix> C:\<name>.exe C:\res.txt` with `NT_QUIET=1 NT_WIN32K=1 NT_W32K_SESSION=1 NT_GPU=1 NT_AUDIO=none NT_WATCHDOG=60`, from `tools/wowbench/build` (ntlayer finds `ntgpu` beside itself).
- [ ] **Step 2: Write `gpu/build-nekovk.sh`**, generating `vkb_gen.h` into the output directory and compiling `nekovk.c` against that copy (`-I <outdir>` ahead of `gpu/`; the tracked `gpu/vkb_gen.h` is not rewritten).
- [ ] **Step 3: Verify the unchanged source gives the baseline**

Run: `gpu/build-nekovk.sh && tests/gpu_regress.sh tools/wowbench/build/nekovk | tee tools/wowbench/build/checkpoints/regress-baseline.txt`
Expected: `d3d9` and `d3d9_32` `total=26 fail=0`, `d3d11` `total=21 fail=0`, `d3d12` `total=33 fail=0`, both `vkfill` `GPU OK`, both `vkpresent` `PRESENT OK`. If any differs, stop: the standalone build does not match.

- [ ] **Step 4: Add the DLL swap to `bench.py`.** Each nekoNT run writes the SHA-256 of both test DLLs to `nekont-build.txt` and copies the x64 one into the run's result folder. `nekovk_symbol` takes the DLL path, and `waits` passes the copy from the run's folder, falling back to `gpu/out/nekovk.dll` for older runs.
- [ ] **Step 5: Test the swap on copies.** In a scratch script that points `bench.CONFIG`, `LIBRARY`, `NK_DXVK`, `RESULTS`, `PENDING` and `NK_DATA` at copies: after `prepare("nekont", saved)` both prefix DLLs match the test DLLs by hash; after `restore()` every file's hash and mode match the originals.
- [ ] **Step 6: Checkpoint** (`task-1.diff`).

### Task 2: A test where many threads record and update descriptors at once

**Files:**
- Create: `tests/vkmt.c`, `tests/vkmt.comp`
- Modify: `gpu/build-nekovk.sh` (also build `tests/vkmt.exe` and `tests/vkmt32.exe`, with the flags `gpu/build.sh` uses for `vkfill`/`vkfill32`; compile the shader with `glslangValidator -V --vn vkmt_spv -o <outdir>/vkmt_spv.h tests/vkmt.comp`)
- Modify: `tests/gpu_regress.sh` (add `vkmt`, `vkmt32`, and `vkmt-churn`)

**Interfaces:**
- Produces: `vkmt.exe <result-file> [threads=8] [iters=200] [churn]` writes `SUMMARY threads=T iters=I checked=C mismatches=M`, exit code 0 only if `M == 0` and `C == T*I*256`. With `churn`, each iteration runs on a new thread that exits afterwards, and the result line also has `privmb=<process private bytes after the last iteration, in MB>`.

**Test content:** the shader copies one word from a source storage buffer (binding 1) to a result storage buffer (binding 0) at a push-constant index. Each thread owns a command pool, a descriptor pool and a fence. Each iteration it resets its descriptor pool, allocates 256 sets, calls `vkUpdateDescriptorSets` for each so binding 1 points at a source word holding a value unique to (thread, iteration, k), records 256 bind, push-constant and dispatch commands, submits under an application mutex (the queue is externally synchronized), waits on its fence and compares all 256 results. Reset the pool every iteration so set ids are released and reused while other threads allocate. The default volume queues well over 12 MB, so the async request area wraps.

- [ ] **Step 1: Write the shader, the test and the build additions.** Source and result buffers are host-visible and coherent, with source offsets aligned to `minStorageBufferOffsetAlignment`.
- [ ] **Step 2: Run it against the unchanged bridge**

Run: `gpu/build-nekovk.sh && tests/gpu_regress.sh tools/wowbench/build/nekovk`
Expected: `vkmt` and `vkmt32` `checked=409600 mismatches=0`; `vkmt-churn` `mismatches=0`. Record `privmb` as the baseline.

- [ ] **Step 3: Prove it can fail.** Temporarily make the shader write `value + 1`, rebuild, and run `vkmt`. Expected: `mismatches=409600` and a nonzero exit. Revert.
- [ ] **Step 4: Record the starting contention**

Run: `tests/gpu_regress.sh tools/wowbench/build/nekovk NT_WAITSTAT=1`, then summarize each `vkmt` log with `bench.parse_waits` and `bench.lock_summary`.
Expected: keyed-event waits grouped under `nekovk.dll!cs`. Save the share of thread time and waits per second to `tools/wowbench/build/checkpoints/contention-baseline.txt`. If `cs` shows no meaningful waiting, raise the thread count until it does: the test must reproduce the problem before the fix is judged by it.

- [ ] **Step 5: Checkpoint** (`task-2.diff`).

### Task 3: Encode queued commands outside the lock

**Files:**
- Modify: `gpu/gen_vkbridge.py` (the guest thunk loop that emits `vkb_post` / `vkb_postk`)
- Modify: `gpu/nekovk.c` (transport section, from `vkb_begin` to `vkb_end`)

**Interfaces:**
- Produces, in `nekovk.c`, used only by generated queued thunks:
  - `static W *vkb_begin_q(uint32_t id)`: a writer over the calling thread's private buffer, or `vkb_begin(id)` (locked) when `NEKOVK_LOCKENC=1` or no buffer can be allocated.
  - `static int vkb_retry_locked(W **w, uint32_t id)`: returns 1 only if `*w` is a private writer with `err` set, after replacing it with `vkb_begin(id)`; otherwise 0.
  - `static R *vkb_post_q(W *w, int kick)`: for a private writer, takes `cs`, applies the "nothing in flight" `qbase` reset, appends `[u32 len][record]`, then applies today's threshold and kick rules. For the locked writer it behaves as `vkb_post` / `vkb_postk`.
  - `static void vkb_end_q(W *w, R *r)`: leaves `cs` only if `w` is the locked writer or `vkb_post_q` took it.
- Generated shape for the 226 queued thunks: `W *w = vkb_begin_q(ID); do { <existing encode lines> } while (vkb_retry_locked(&w, ID)); R *r = vkb_post_q(w, KICK); ... vkb_end_q(w, r);`. The other 305 thunks are unchanged.
- Guest variable `NEKOVK_PRIVBUF=<bytes>` sets the private buffer's size (testing the fallback).

The private path must not touch `tw`, `arena`, `arena_used`, `qlen` or `qbase` without `cs`. A record that overflows the shared area still behaves as today (`err` set, dropped as a failed void call). Hand-written commands keep `vkb_begin`. Wrappers that already hold `cs` around a queued thunk keep doing so; the section is recursive.

- [ ] **Step 1: Write the failing check.** Run `tests/gpu_regress.sh <outdir> NT_WAITSTAT=1` with the Task 2 summary, and assert that `vkmt`'s share of thread time waiting on `cs` is below half the baseline in `contention-baseline.txt`. Expected now: FAIL (equal to the baseline).
- [ ] **Step 2: Implement the four functions and the generator change.** Free a thread's private buffer when the thread exits (`DLL_THREAD_DETACH`).
- [ ] **Step 3: Check the generator's split**

Run: `sha256sum gpu/vkb_gen.h` before the task, then `gpu/build-nekovk.sh && grep -c 'R \*r = vkb_post_q(w, ' tools/wowbench/build/nekovk/vkb_gen.h && sha256sum gpu/vkb_gen.h`
Expected: `226`, and `gpu/vkb_gen.h` has the same hash as before the task.

- [ ] **Step 4: Run the regressions three ways**

Run: `tests/gpu_regress.sh <outdir>`, then with `NTENV_NEKOVK_LOCKENC=1`, then with `NTENV_NEKOVK_PRIVBUF=64`
Expected: all three match `regress-baseline.txt`; every `vkmt` line has `mismatches=0`; `vkmt-churn` `privmb` is within 32 MB of the Task 2 baseline.

- [ ] **Step 5: Run the contention check from Step 1.** Record the number whether or not it passes. If it fails, do not tune the test to pass: report the measured share and go on to Task 4, which targets the same waits.
- [ ] **Step 6: Run `vkmt` 20 times in a row, 64-bit and 32-bit.** Expected: `mismatches=0` all 40 times, no hang past the 60 s watchdog.
- [ ] **Step 7: Checkpoint** (`task-3.diff`).

### Task 4: Spin before sleeping

**Files:**
- Modify: `gpu/nekovk.c` (where `cs` is initialized in `DllMain`)

**Interfaces:**
- Consumes: Task 3's switches.
- Produces: `cs` is initialized with `InitializeCriticalSectionAndSpinCount(&cs, spin)`, `spin` from `NEKOVK_SPIN`, default `4000`; `tcs` and `sccs` are unchanged.

- [ ] **Step 1: Implement it.**
- [ ] **Step 2: Measure the four combinations** (`LOCKENC` 1 or unset, by `SPIN` 0 or 4000) with `NT_WAITSTAT=1`, three `vkmt` runs each. For each record: waits on `cs` as a share of thread time, waits per second, `cpu_ms` summed over threads, and the test's wall time. Write the table to `tools/wowbench/build/checkpoints/contention-matrix.txt`.
Expected: `NEKOVK_SPIN=0` with `NEKOVK_LOCKENC=1` reproduces the Task 2 baseline within run-to-run variation.
- [ ] **Step 3: If spin 4000 is worse than spin 0** in wall time or CPU with private encoding on, repeat that cell with 1000 and 16000 and report all results. Do not change the default without reporting why.
- [ ] **Step 4: Run `tests/gpu_regress.sh <outdir>`.** Expected: matches the baseline.
- [ ] **Step 5: Checkpoint** (`task-4.diff`).

### Task 5: Presentation safety and a final pass

**Files:** none modified unless a failure is found.

- [ ] **Step 1: Tearing check.** Build `tests/tearcheck.c` as `<dir>/ntview` (`gcc -O2`), run `vkpresent.exe` with `NT_PRESENT=1 NT_X11=1 NT_VIEWER=<dir> TC_SEQ=1 NTENV_VKP_ALT=1`, once with the same DLL and the old switches (`NTENV_NEKOVK_LOCKENC=1 NTENV_NEKOVK_SPIN=0`) and once with the defaults.
Expected: `TORN 0` in both.
- [ ] **Step 2: `d3dheavy.exe` and `d3d11heavy.exe`, old switches against defaults.** Record FPS from their summary lines. Expected: both complete; a drop over 5% is reported, not hidden.
- [ ] **Step 3: Full `tests/gpu_regress.sh` one last time, with and without the old switches.** Expected: both match the baseline.

### Task 6: Measure in WoW and decide

The user plays; the agent never signs in or plays.

- [ ] **Step 1: Ask the user for four runs of the same flight, `/bench 120 locktest`, in this order:**
  1. `python3 tools/wowbench/bench.py run nekont --set NTENV_NEKOVK_LOCKENC=1 --set NTENV_NEKOVK_SPIN=0`
  2. `python3 tools/wowbench/bench.py run nekont --set NTENV_NEKOVK_LOCKENC=0`
  3. the same as 2
  4. the same as 1

  `--set NTENV_NEKOVK_LOCKENC=0` only gives the new defaults their own report column. `NEKOVK_LOCKENC` is on only for the value `1`.
- [ ] **Step 2: `python3 tools/wowbench/bench.py report`.** Compare average FPS, 1% and 0.1% lows, hitches and CPU for `locktest`. The run-to-run variation is the difference between the two runs of one setting.
- [ ] **Step 3: One traced run** (`run nekont --profile`, `sample`, then `waits`). Report the share of waits on `cs` against sample `20261129-025300-profile`.
- [ ] **Step 4: Decide by the spec's rule.** Keep the defaults only if FPS improves by more than the run-to-run variation, or CPU clearly falls with no loss in FPS or lows, and nothing broke. Otherwise change the defaults to encode under the lock with spin `0`. If one switch alone could explain the result, ask for one run of each switch by itself.
- [ ] **Step 5: Report** the numbers, the decision and what is still unmeasured, and update `PLAN.md` with a short session entry.
