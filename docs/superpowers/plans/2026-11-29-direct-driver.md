# Direct Graphics Driver Build Implementation Plan

> **For agentic workers:** REQUIRED SUB-SKILL: Use superpowers:subagent-driven-development (recommended) or superpowers:executing-plans to implement this plan task-by-task. Steps use checkbox (`- [ ]`) syntax for tracking.

**Goal:** An opt-in `ntlayer-direct` in which a listed 64-bit Windows program calls the host Vulkan driver in its own process.

**Architecture:** The same sources build the static `ntlayer` and a dynamic `ntlayer-direct` (`-DNT_VKD`). The generated driver functions are compiled into `ntlayer-direct`; `nekovk.dll` asks for them at load and hands their addresses to the Windows loader, keeping window handling on the Windows side. Every call enters through one assembly routine that treats it like a system call (pause, kill, trapping, stack).

**Tech Stack:** C, x86-64 assembly, Python generator over `vk.xml`, gcc (host), x86_64-w64-mingw32-gcc (Windows side), glibc `dlopen`, Vulkan, NVIDIA.

**Spec:** `docs/superpowers/specs/2026-11-29-direct-driver-design.md`

**One placement decision to review:** the spec describes the second function set under "The guest driver". This plan compiles those functions into `ntlayer-direct` and has `nekovk.dll` hand out their addresses. Behavior is as the spec says. The reason: per-thread pause state, the handle wrappers and the host stack then need no Windows-side access. In prefix names, `vkd_` means this work (`nt_direct` already names something else).

## Global Constraints

- The static `ntlayer`, the bridge path and 32-bit programs behave as before. All direct-only code is inside `#ifdef NT_VKD`; only program selection (Task 10) is in both builds, and it does nothing when `NT_DIRECT` is unset.
- Several files have uncommitted work. Build on it as it is; never revert, stash or check out files. **Do not commit.**
- In place of each commit, take a checkpoint: `tools/wowbench/checkpoint.sh direct-NN` (Task 1) and a ledger line in `tools/wowbench/build/checkpoints/direct-progress.md`. No git worktree: the work needs the uncommitted files.
- Never write `gpu/out`, `gpu/out32`, the repository's `ntgpu`, `ntlayer` or `ntview-wl`, `sysroot/`, or `~/.local/opt/nekont`. Never run `gpu/build.sh`, `mksysroot.py`, `tests/w11/run_*.sh`. Build into `tools/wowbench/build/` (`$B` below).
- Tests use `$B/testprefix`, never `~/.local/share/nekont/prefix`.
- `ntlayer-direct`: dynamically linked, `-no-pie -Wl,-Ttext-segment=0x7b000000 -rdynamic`, next to `ntlayer`. `libvulkan.so.1` is loaded with `dlopen`, not linked.
- Direct calls are 64-bit only. A driver call must cost no system call on the common path.
- Direct mode advertises the commands and extensions the bridge advertises (`vkb_exts`) and raises the instance API version to at least 1.1, as `hk_vkCreateInstance` does.
- Every direct or listed 64-bit process that loads Vulkan prints exactly one route line, even with `NT_QUIET=1`: `[gpu] route: direct driver [<Windows pid> <image file name>]` or `[gpu] route: bridge (<reason>) [<Windows pid> <image file name>]`.
- **Stop gates** are after Task 3, Task 8 and Task 9. A failed gate ends the work: report the numbers or failures and do not start the next task.
- The user is asked to play only in Task 11, once.

## Review Focus

1. A "direct" test or benchmark that silently ran through the bridge must fail, not report a result (Tasks 5, 8, 11).
2. The program quits while another thread sits in a long driver wait: the process must still exit promptly (Task 6).
3. The program frees or re-reserves a mapped GPU memory pointer: Windows must refuse and the mapping must stay usable (Task 7).
4. No viewer, or `NT_DMABUF=0`, and swapchain recreation after a resize: the window must still be drawn (Task 9).
5. A listed program given with different letter case, under a path with spaces, that launches itself or unlisted helpers (Task 10).

## File Structure

| File | Responsibility |
|---|---|
| `tools/wowbench/build-nekont.sh` (new) | Build `cmlib.o`, `ntlayer`, `ntlayer-direct`, `ntgpu` into `$B` |
| `tools/wowbench/checkpoint.sh` (new) | Snapshot tracked and new source files |
| `tests/build_compare.sh` (new) | Run the non-direct test list with a chosen binary; print comparable lines |
| `vkd_hostsys.inc` (new) | Host-library address ranges and forwarding of their system calls |
| `vkd_gate.inc` (new) | The one assembly entry routine, host stacks, driver-fault report |
| `vkd_mem.inc` (new) | Record host-library mappings; overlap query for Windows memory operations |
| `gpu/gen_vkd.py` (new) | Emit `vkd_gen.h` (driver functions) and the layout check; called by `gen_vkbridge.py` |
| `gpu/vkd_wire.h` (new) | What Windows and host sides share: wrapper layout, open struct, private names |
| `gpu/vkd_host.inc` (new) | Driver loading, handle wrappers, dispatch tables, hand-written create/destroy |
| `gpu/vk_dmabuf.inc` (new, moved from `ntgpu.c`) | Zero-copy present, shared by `ntgpu` and `ntlayer-direct` |
| `vkd_select.inc` (new, both builds) | Which binary a program runs in |
| `ntlayer.c`, `threads.inc`, `gpu.inc`, `gpu/nekovk.c` | Small hooks into the above |

---

## Stage 1: dynamic build

### Task 1: Build script, checkpoint, comparison runner

**Files:** Create `tools/wowbench/build-nekont.sh`, `tools/wowbench/checkpoint.sh`, `tests/build_compare.sh`. Modify `tests/gpu_regress.sh`.

**Interfaces — Produces:**
- `tools/wowbench/build-nekont.sh [outdir=$B]` writes `cmlib.o`, `ntlayer`, `ntlayer-direct`, `ntgpu`. `ntgpu` is built from copies of its sources beside a freshly generated `vkb_gen.h` (as `gpu/build-nekovk.sh` does), with `gpu/build.sh`'s flags.
- `tests/gpu_regress.sh` honors `NTLAYER=<path>` (default `$B/ntlayer`).
- `tests/build_compare.sh <ntlayer-binary>` prints one `name|rc=N <result>` line per test.

- [ ] **Step 1:** Write `build-nekont.sh`. The static line is today's: `gcc -O1 -g -w -static -no-pie -Wl,-Ttext-segment=0x7b000000 -o $O/ntlayer ntlayer.c $O/cmlib.o`; `cmlib.o` comes from `third_party/libernt-cmlib/build.sh $O/cmlib.o`. The direct line drops `-static` and adds `-DNT_VKD -rdynamic -ldl -lpthread`, output `ntlayer-direct`.
- [ ] **Step 2:** Copy the current binaries to `$B/baseline/` before the first run, then run the script.
  Expected: four outputs; `file $B/ntlayer` says statically linked, `file $B/ntlayer-direct` dynamically linked.
- [ ] **Step 3:** Write `checkpoint.sh <name>`: into `$B/checkpoints/<name>/`, save `git diff` as `tracked.patch` and copy every file from `git ls-files --others --exclude-standard`.
- [ ] **Step 4:** Write `build_compare.sh`. Tests: `w11_api`, `threads`, `fileops`, `shellpaths`, `hooks`, `d2d1`, `gl1` (each takes its result file as `argv[1]`), `seh1`–`seh4`, `stkovf`, `suspend` (stdout). Use the executables already in `tests/` and `tests/w11/`, so both sides run identical files; build a missing one into `$B/tests/w11/` with the flags in `run_suite.sh`. `rawin` needs input hardware and is left out; say so in the stage report. Same environment as `gpu_regress.sh`'s `run`. A line is `rc` plus the `SUMMARY`/`PASS`/`FAIL` lines; for `seh*`, all stdout with `0x[0-9a-fA-F]+` replaced by `X`. It ends by running `NTLAYER=<binary> tests/gpu_regress.sh $B/nekovk`.
- [ ] **Step 5:** `tests/build_compare.sh $B/ntlayer > $B/compare-static-1.txt`, then again into `-2.txt`.
  Expected: the two files are identical. A line that differs is unstable: record it in the ledger and judge it by three runs on each side from here on.
- [ ] **Step 6:** Checkpoint `direct-01`.

### Task 2: Forward host libraries' system calls

**Files:** Create `vkd_hostsys.inc`. Modify `ntlayer.c` (`sigsys_handler` first statement; self-test call after SUD is armed in `main`).

**Interfaces — Produces:**
- `static void hostsys_scan(void)` — records the executable ranges of every loaded object except our own, with `dl_iterate_phdr`; call at startup and after every `dlopen`.
- `static int hostsys_has(u64 rip)` — async-signal-safe lookup in that table.
- `static void hostsys_forward(ucontext_t *uc)` — performs the trapped call for the host library.
- Contract: after a forwarded call the thread's `sud_selector` is what it was before, in the caller and, for new threads and processes, the creator. Effects that `sigreturn` would undo must persist: `rt_sigprocmask` (reflect into `uc->uc_sigmask`), `sigaltstack` (into `uc->uc_stack`). `clone`, `clone3`, `vfork` and a library's `rt_sigreturn` must work.

- [ ] **Step 1: Failing self-test.** `NT_HOSTSYS_SELFTEST=1` makes `ntlayer-direct`, with `sud_selector = BLOCK`, run these through libc and print `hostsys selftest: PASS` or the failing name, then `_exit`:

```c
CHECK(getpid() > 0);
CHECK(pthread_create(&t, 0, fn_that_calls_getpid, 0) == 0 && pthread_join(t, 0) == 0);
CHECK(sud_selector == BLOCK);                       /* creator not left unblocked */
pthread_sigmask(SIG_BLOCK, &usr1, 0); pthread_sigmask(SIG_SETMASK, 0, &now); CHECK(sigismember(&now, SIGUSR1));
sigaltstack(&mine, 0); sigaltstack(0, &back); CHECK(back.ss_sp == mine.ss_sp);   /* restore the old one after */
CHECK(posix_spawn(&p, "/bin/true", 0, 0, argv, environ) == 0 && waitpid(p, &st, 0) == p && st == 0);
CHECK(sud_selector == BLOCK);
```

- [ ] **Step 2:** Build; run `NT_HOSTSYS_SELFTEST=1 $B/ntlayer-direct $B/testprefix 'C:\vkfill.exe'`. Expected: a crash or a failing check, not PASS.
- [ ] **Step 3:** Implement `vkd_hostsys.inc`. The throwaway spike (scratchpad `vkdirect/nt/ntlayer.c`, `spike_host`) is **not** to be copied: it left the selector unblocked after `clone` and lost signal-mask changes.
- [ ] **Step 4:** Rebuild, rerun. Expected: `hostsys selftest: PASS`.
- [ ] **Step 5:** Checkpoint `direct-02`.

### Task 3: Match the static build (stage 1 gate)

**Files:** Whatever the diagnosis shows; changes stay inside `#ifdef NT_VKD` unless the bug also exists in the static build (then report it instead of fixing it here).

- [ ] **Step 1:** `tests/build_compare.sh $B/ntlayer-direct > $B/compare-direct.txt; diff $B/compare-static-1.txt $B/compare-direct.txt`. Record each differing line.
- [ ] **Step 2:** For each difference, use superpowers:systematic-debugging; find the cause before changing code. Where the cause is a forwarded call, first add a failing check for it to the self-test.
- [ ] **Step 3: Gate.** Expected: the `diff` is empty (unstable lines: equal results across three runs each), and `NT_HOSTSYS_SELFTEST=1` passes. Also run `$B/ntlayer`'s list again: unchanged from `compare-static-1.txt`. **If a difference remains whose cause cannot be fixed, stop and report.**
- [ ] **Step 4:** Checkpoint `direct-03`.

---

## Stage 2: direct calls, no window

### Task 4: Generate the driver functions and the layout check

**Files:** Create `gpu/gen_vkd.py`, `gpu/vkd_wire.h`. Modify `gpu/gen_vkbridge.py` (optional `argv[2]`: directory for direct output), `tools/wowbench/build-nekont.sh`, `gpu/build-nekovk.sh` (run the layout check on its 64-bit compile).

**Interfaces — Produces:**
- `gen_vkd.emit(vk, cmds, aliases, exts, structs, outdir)` writes `vkd_gen.h`, `vkd_layout_gen.c`.
- `vkd_gen.h`: `enum { VKD_ID_gipa, VKD_ID_<cmd>..., VKD_NID }`; `static const uint8_t vkd_nstack[VKD_NID]` (stack argument slots, `max(0, params - 4)`); `static void *const vkd_fn[VKD_NID]` (`MS` functions `D_<cmd>` with the Vulkan signature); `struct vkd_disp` (one host function pointer per command); a sorted `{ name, id }` table including aliases.
- `vkd_wire.h`: `struct vkd_obj { void *loader_data; uint64_t host; struct vkd_obj *next; void *pd; uint32_t qfam; struct vkd_disp *disp; };` with the first five fields at the same offsets as `nekovk.c`'s `vkb_obj` (assert it); `struct vkd_open { uint32_t version, pad; uint64_t gipa; };`; `#define VKD_OP_OPEN 5`.
- Rules: each `D_<cmd>` unwraps every dispatchable handle going in, including inside input structs, arrays and `pNext` chains, and wraps every one coming out. Allocation callback arguments become `NULL`. The unwrap walk is derived from `vk.xml`; a dispatchable member the generator cannot handle is a generator error. No `GUEST_ONLY` WSI command gets a `D_`. `vkMapMemory`, `vkUnmapMemory`, their `2` forms, descriptor update templates and the waits **do** get a plain `D_`. Create and destroy of instance and device, and command buffer and pool frees, call hand-written `hd_<cmd>` (Task 5).
- Layout check: `vkd_layout_gen.c`, built and run with host gcc, prints `_Static_assert` lines for `sizeof` and every member `offsetof` of every carried struct and union; mingw then compiles that file with `-fsyntax-only`. Any failure fails the build.

- [ ] **Step 1: Failing check.** In both build scripts add the layout step, with `VKD_LAYOUT_SELFTEST=1` making the generator add `struct vkd_probe { char a; long b; };`.
  Run: `VKD_LAYOUT_SELFTEST=1 tools/wowbench/build-nekont.sh`. Expected: FAIL (generator absent).
- [ ] **Step 2:** Implement the generator.
- [ ] **Step 3:** Run with `VKD_LAYOUT_SELFTEST=1`: expected to fail at the `vkd_probe` assert (`long` differs). Run without: expected to pass and print the number of structs checked. If a real struct differs, stop: report it.
- [ ] **Step 4:** Before editing `gen_vkbridge.py` (do this ahead of Step 1), copy it to the scratchpad. Run the copy and the edited one, and `cmp` the two `vkb_gen.h` files. Expected: identical, so the bridge is unchanged.
- [ ] **Step 5:** Checkpoint `direct-04`.

### Task 5: Entry routine, driver loading, first direct program

**Files:** Create `vkd_gate.inc`, `gpu/vkd_host.inc`. Modify `gpu.inc` (`case 5`), `ntlayer.c` and `threads.inc` (per-thread stack at main setup and in `ut_tramp`, release in `ut_exit`), `gpu/nekovk.c`, `tests/gpu_regress.sh`.

**Interfaces:**
- Consumes: Task 4's tables and `vkd_wire.h`; `ut_k_enter`, `ut_k_leave`, `ut_kill_check`, `me->dregs` as `nt_direct_c` fills them.
- Produces: `static int vkd_load(const char **reason)`; `static void vkd_thread_init(void)`; `static void vkd_thread_exit(void)`; `static __thread volatile char vkd_in`; `static u64 vkd_stub_addr(int id)`. Service `0xFEE` op 5 fills `struct vkd_open` and returns 0, or `0xC00000BB` (no `NT_GPU`, WoW64, static build returns `0xC000000D` as today, or `vkd_load` failed).
- `DIRECT=1 tests/gpu_regress.sh <dll>`: 64-bit tests run under `$B/ntlayer-direct` with `NT_DIRECT=<exe>.exe`; a run whose `.err` lacks `[gpu] route: direct driver` prints `name|NOT DIRECT`. 32-bit tests keep `$B/ntlayer`.

**Entry routine** (the one hand-written piece; per-command stubs are `mov $id,%eax; jmp vkd_gate`):
1. Record `rcx rdx r8 r9`, the return address, caller `rsp` and the nonvolatile integer registers in `__thread` storage.
2. Switch to this thread's host stack (8 MB, `MAP_NORESERVE`, guard page; stacks come from a reuse pool, since `ut_exit` leaves while standing on one) and copy `vkd_nstack[id]` slots from caller `rsp+40`; `xmm0`–`xmm3` pass through.
3. `vkd_enter`: `sud_selector = ALLOW`, `ut_k_enter(NULL)`; if it returned 1, fill `me->dregs` (RIP = return address, RSP = caller `rsp+8`, nonvolatiles) and point `me->regs` at it; `vkd_in = 1`.
4. Call `vkd_fn[id]`.
5. `vkd_leave`: `vkd_in = 0`, `ut_kill_check`, `ut_k_leave`, `sud_selector = BLOCK`. Preserve `rax` and `xmm0`; return on the caller's stack.

`vkd_load`: `dlopen("libvulkan.so.1")`, `hostsys_scan()`, create an instance, require at least one physical device, destroy it. `NT_VKD_FAIL=load` forces failure. Dispatch tables are filled per instance and per device with `vkGet*ProcAddr`; physical devices, queues and command buffers share their parent's.

`nekovk.c` (64-bit only): `vk_icdNegotiateLoaderICDInterfaceVersion` tries op 5 first. In direct mode `lookup()` returns the guest's own function for the window-system names and for `vkCreateInstance`, `vkCreateDevice` and both extension enumerations (the existing `W_`/`G_` code); everything else comes from `gipa`. Those guest functions reach the driver through one table, `D`, filled with either the bridge thunks or the direct addresses, so `W_vkCreateInstance` and `EXT_BODY` are shared.

- [ ] **Step 1:** Add the `DIRECT=1` mode. Run `DIRECT=1 ONLY=vkfill tests/gpu_regress.sh $B/nekovk`. Expected: `vkfill|NOT DIRECT`.
- [ ] **Step 2:** Implement the gate, `vkd_load`, op 5, the wrappers, the `hd_` functions (instance: raise API version, drop `pNext` structs that carry callbacks; device: same drop) and the guest switch. Both route lines are printed here.
- [ ] **Step 3:** `tools/wowbench/build-nekont.sh && gpu/build-nekovk.sh`, then Step 1's command. Expected: `vkfill|rc=0 GPU OK`.
- [ ] **Step 4:** `NT_VKD_FAIL=load` with the same test, run by hand under `ntlayer-direct`. Expected: `[gpu] route: bridge (` in `.err` and `GPU OK`.
- [ ] **Step 5:** `ONLY="vkfill vkfill32 vkmt vkmt32" tests/gpu_regress.sh $B/nekovk` (bridge). Expected: all pass, as before.
- [ ] **Step 6:** Checkpoint `direct-05`.

### Task 6: Threads under direct calls

**Files:** Create `tests/vkd_threads.c`. Modify `vkd_gate.inc`, `ntlayer.c` (`sigsegv_handler`, before the baton is taken), `tests/gpu_regress.sh` (add the test, direct only), `gpu/build-nekovk.sh` (build it).

**Interfaces — Produces:** `vkd_threads.exe <result-file> [crash]` ending in `SUMMARY total=N fail=M`.

- [ ] **Step 1: Write the test.** Six workers loop: record 256 `vkCmdFillBuffer`, submit under the app's own lock, `vkWaitForFences`, verify the words, create and destroy a buffer. Cases:
  - *pause*: for 20 s the main thread picks a worker, `SuspendThread`, `GetThreadContext`; asserts `Rip` lies in a loaded module (`GetModuleHandleExA` with `FROM_ADDRESS` succeeds) and `Rsp` is inside that thread's TEB stack bounds; then, **while it is still paused**, creates and destroys a fence, a command pool and a 1 MB memory allocation (must return within 2 s, watched by a second thread); asserts the worker's counter does not move for 20 ms; `ResumeThread`; asserts it moves within 1 s.
  - *self*: a thread suspends itself between Vulkan calls and is resumed.
  - *terminate*: `TerminateThread` on a thread inside `vkWaitForFences` with a 500 ms timeout on a never-signalled fence; `WaitForSingleObject(thread, 2000) == WAIT_OBJECT_0`.
  - *exit* (last): a thread enters a 10 s wait, main calls `ExitProcess(0)` after 100 ms; `gpu_regress.sh` asserts the whole run took under 5 s.
  - *crash* argument: install a vectored handler that writes `VEH RAN` to the result file, then call `vkGetBufferMemoryRequirements(dev, (VkBuffer)0x10, &mr)`.
- [ ] **Step 2:** Run it through the bridge first (static `ntlayer`, without `crash`). Expected: `fail=0`, which shows the test itself is right. Then `DIRECT=1`. Record what fails.
- [ ] **Step 3:** Implement what is missing, including the driver-fault report: a fault on a thread with `vkd_in` set, or on a non-guest thread with RIP in a host range, writes `[gpu] direct: crash in <library>+0x<offset>, address <addr>` and ends the process, before any guest exception handling.
- [ ] **Step 4:** `DIRECT=1 ONLY="vkd_threads vkmt vkmt-churn" VKMT_THREADS=8 VKMT_ITERS=200 tests/gpu_regress.sh $B/nekovk`, three times. Expected: all `fail=0`, no hang, no `did not stop within 100 ms` line.
- [ ] **Step 5:** Crash case by hand. Expected: the report line names a library file, the process exits non-zero, `VEH RAN` is absent.
- [ ] **Step 6:** Checkpoint `direct-06`.

### Task 7: Keep Windows memory operations off driver mappings

**Files:** Create `vkd_mem.inc`, `tests/vkd_mem.c`. Modify `ntlayer.c` (`vm_op_inner`, the `NtUnmapViewOfSection` branch), `tests/gpu_regress.sh`, `gpu/build-nekovk.sh`.

**Interfaces — Produces:** `ntlayer-direct` defines `mmap`, `mmap64`, `munmap`, `mremap` (raw system calls from its own text, `errno` set), recording ranges mapped by callers in host-library ranges; `static int vkd_mem_overlaps(u64 lo, u64 hi)`.

- [ ] **Step 1: Write the test.** Map 1 MB of host-visible memory (both a device-local and a system memory type when present) and write a pattern. Assert each fails: `VirtualFree(p, 4096, MEM_DECOMMIT)`, `VirtualFree(p, 0, MEM_RELEASE)`, `VirtualFree(p, 4096, MEM_RELEASE)`, `VirtualAlloc(p, 4096, MEM_RESERVE, PAGE_READWRITE)`, `VirtualAlloc(p, 4096, MEM_COMMIT, PAGE_READWRITE)`, `UnmapViewOfFile(p)`. Assert `VirtualQuery(p)` reports `State != MEM_FREE`; the pattern is intact and writable; a GPU copy from it still reads the pattern. Then 2000 mixed `VirtualAlloc`/`VirtualFree` of 4 KB–64 MB: none overlaps a mapped range, and all succeed.
- [ ] **Step 2:** `DIRECT=1 ONLY=vkd_mem ...`. Expected: failures (the explicit-size release and the commit currently reach the mapping). Do the destructive calls one per process run if a failure crashes the test.
- [ ] **Step 3:** Implement: the release, decommit, fixed-address commit and unmap paths return the Windows error (`STATUS_CONFLICTING_ADDRESSES` for allocate, `STATUS_UNABLE_TO_FREE_VM` otherwise) when the range overlaps a recorded host mapping. Audit the other fixed-address calls (one `MAP_FIXED` at startup, before any driver is loaded; the rest are `MAP_FIXED_NOREPLACE`) and note the result in the ledger.
- [ ] **Step 4:** Run `vkd_mem`, `vkd_threads`, `vkfill`, `vkmt` direct. Expected: all pass. Log (once, `NT_VKD_LOG=1`) the mapped pointer and confirm it is in a recorded range; if the driver maps by a path the record misses, stop and rule on another way to identify its mappings.
- [ ] **Step 5:** Checkpoint `direct-07`.

### Task 8: Speed gate

**Files:** Modify `tools/wowbench/offline.py`.

**Interfaces — Produces:** side `direct`: `$B/ntlayer-direct`, the DLL in `$B/nekovk/x64`, `NT_DIRECT=d3d12mt.exe`. A run whose log lacks `[gpu] route: direct driver` returns `{"error": "did not run direct; see <log>"}`. Side `installed` stays `$B/ntlayer` with `gpu/out`.

- [ ] **Step 1:** Add the side. Check the guard: run `--sides direct --reps 1 --seconds 5` with `NT_VKD_FAIL=load` passed through for this one check. Expected: `did not run direct`.
- [ ] **Step 2:** Run without it. Expected: a frame rate. vkd3d-proton failing to start is a bug in the instance or device extension handling; debug it.
- [ ] **Step 3:** Close other GPU users, then run `python3 tools/wowbench/offline.py --sides installed,direct --reps 3` and the same with `--work 13000`.
- [ ] **Step 4:** Check that calls cost no system call: run one direct 5 s `d3d12mt` under `strace -f -c`. Expected: total system calls under 1% of the Vulkan calls made (frames × workers × draws × 4). If `strace` itself breaks the run, record that this is unverified.
- [ ] **Step 5: Gate.** Medians, direct ÷ installed: at work 0, **≥ 1.5**; at work 13000, **≥ 1.15**. Record every run, CPU cores and GPU % in the ledger and report the table. **If either misses, stop.**
- [ ] **Step 6:** Checkpoint `direct-08`.

---

## Stage 3: windows

### Task 9: Presentation (stage 3 gate)

**Files:** Create `gpu/vk_dmabuf.inc` (moved from `gpu/ntgpu.c`: the zero-copy present block, `dma_create`, `dma_present`, `dma_destroy`, `dma_exts`, `dma_pace`). Modify `gpu/ntgpu.c`, `gpu/vkd_host.inc`, `gpu/gen_vkd.py` (ids for the private `nkd_` functions), `gpu/nekovk.c`, `tests/vkpresent.c`, `gpu/build-nekovk.sh` (build `vkpresent` into the test folder, which `gpu_regress.sh` prefers).

**Interfaces — Produces:**
- The shared file takes its Vulkan entry points, control words (`volatile uint32_t *ctl_words(uint32_t slot)`) and viewer owner pid from the includer: `getppid()` in `ntgpu`, `getpid()` in `ntlayer-direct`. The request parsing stays in `ntgpu.c`; the shared functions take plain arguments.
- Private direct functions, resolved through `gipa` and entering through the same routine: `nkd_dmaCreate`, `nkd_dmaDestroy`, `nkd_dmaPresent`, `nkd_dmaWait(addr, expect, ms)` (futex wait, at most 1000 ms, address checked), and `nkd_dmaWords(slot)` returning that slot's control words.
- Direct `hd_vkCreateDevice` adds the `dma_exts` the device has, unless `NT_DMABUF=0`.

- [ ] **Step 1:** Move the code with `ntgpu` as its only user; rebuild; `ONLY="vkpresent vkpresent32 d3d9 d3d9_32 d3d11 d3d12" tests/gpu_regress.sh $B/nekovk`. Expected: the same lines as in `compare-static-1.txt`. Also run `vkpresent` once with `NT_PRESENT=1` and confirm the `dmabuf viewer connected` line (`NT_GPU_TRACE=1`), as before the move.
- [ ] **Step 2:** `DIRECT=1 ONLY="vkpresent d3d9 d3d11 d3d12" ...`. Expected: failures at swapchain creation or present.
- [ ] **Step 3:** Implement the direct side. The GDI mirror and the `NT_VKPACE` waits are the existing guest code over table `D`.
- [ ] **Step 4:** Add to `vkpresent.c` a resize: change the window size, recreate the swapchain, present 30 frames, read the window back and compare the color. Run it in all four combinations of {viewer, `NT_PRESENT` unset} × {`NT_DMABUF` unset, `0`}, bridge and direct. Expected: every run passes; with viewer and dmabuf on, direct shows the `dmabuf viewer connected` line.
- [ ] **Step 5: Gate.** `DIRECT=1` D3D9, D3D11, D3D12, `vkpresent` give the bridge's results or better; the full bridge list is unchanged. **Otherwise stop.** Rerun Task 8 Step 3 once and record it.
- [ ] **Step 6:** Checkpoint `direct-09`.

---

## Stage 4: programs

### Task 10: Choose the build per program

**Files:** Create `vkd_select.inc`, `tests/vkd_child.c`, `tests/vkd_select.sh`. Modify `ntlayer.c` (`main`, `spawn_child`), `gpu/build-nekovk.sh` (build the test, 64- and 32-bit).

**Interfaces — Produces:**
- `static int vkd_listed(const char *ntpath)`: the file name equals, ignoring case, an entry of comma-separated `NT_DIRECT`.
- `static const char *vkd_pick(const char *sysroot, const char *ntimg)`: the path to execute. `<dir>/ntlayer-direct` only if the image's PE header is 64-bit (`0x8664`, `0x20b`), it is listed, that file is executable, and `ntlayer-direct --vkd-probe` exits 0 (run once per spawn; it starts, `dlopen`s `libvulkan.so.1`, exits). Otherwise `<dir>/ntlayer`. `<dir>` is the directory of `readlink("/proc/self/exe")`. With `NT_DIRECT` unset it returns `self_exe`: no change in behavior.
- A listed 64-bit image that stays static logs `[gpu] route: bridge (<missing ntlayer-direct | probe failed | execution failed>)`. `NT_VKD_FAIL=probe` forces a probe failure.
- `main` applies the rule after the personality re-exec and only when not `NT_CHILD`; `spawn_child` applies it in the parent before `fork`. If `execl` of the pick fails, the child executes `self_exe`.
- Op 5 additionally requires `vkd_listed(image)`.

- [ ] **Step 1: Write the test.** `vkd_child.exe <result> [chain...]` runs the `vkfill` steps, appends `<own file name> <pid> <GPU OK|MISMATCH>` to the result file, then, **with its device still alive**, launches the next program in the chain and waits for it. The script matches each result line to its route line by pid. `vkd_select.sh` copies it to the names `Direct App.exe` (in `C:\Program Files\Vkd Test\`), `helper.exe`, and a 32-bit build `old32.exe`, and checks with `NT_DIRECT="direct app.exe,old32.exe"`:
  - static start, `helper → Direct App`: bridge, then direct;
  - direct start of the chain `Direct App → helper → Direct App → Direct App`: direct, bridge, direct, direct;
  - `old32.exe`: bridge;
  - `ntlayer-direct` renamed away: all bridge, line says `missing ntlayer-direct`;
  - `NT_VKD_FAIL=probe`: bridge, `probe failed`; `NT_VKD_FAIL=load`: bridge, with the load reason;
  - every process reports `GPU OK`, every direct or listed-64-bit process prints exactly one route line;
  - `NT_DIRECT` unset: no route lines at all from `ntlayer`.
- [ ] **Step 2:** Run it. Expected: the first chain fails (no selection yet).
- [ ] **Step 3:** Implement.
- [ ] **Step 4:** Run it. Expected: all pass. Then the whole of `tests/build_compare.sh $B/ntlayer` and `$B/ntlayer-direct` (with `NT_DIRECT` unset), and `DIRECT=1 tests/gpu_regress.sh $B/nekovk`. Expected: no change from the recorded results.
- [ ] **Step 5:** Checkpoint `direct-10`.

### Task 11: WoW, once

**Files:** Modify `tools/wowbench/bench.py`.

**Interfaces — Produces:** `bench.py run nekont --direct`: sets `NT_DIRECT=Wow.exe`, keeps the test DLL, requires `$B/ntlayer-direct`, records its hash, uses report column `nekont direct`. At the end, if `launch.log` has no `[gpu] route: direct driver` line for `Wow.exe`, the run is marked invalid and left out of `report`. `--direct` with `--bridge installed` is an error.

- [ ] **Step 1:** Implement; check offline with a copied `launch.log` with and without the route line that the run is kept or rejected. Do not start the game.
- [ ] **Step 2:** `python3 tools/wowbench/offline.py --sides installed,direct --reps 1` and the full direct and bridge regression lists. Expected: pass.
- [ ] **Step 3: Ask the user** for one session: the same flight with `/bench 120`, once with `bench.py run nekont --bridge installed`, once with `bench.py run nekont --direct`. Say beforehand that the offline speedup does not predict the in-game gain.
- [ ] **Step 4:** Report `bench.py report`, whether the game rendered correctly (the user's observation), and any crash or freeze lines. By the spec, a difference too small to tell from run-to-run variation counts as not clearly faster. Update the `wow-performance-vs-proton` memory with the result.
- [ ] **Step 5:** Checkpoint `direct-11`.
