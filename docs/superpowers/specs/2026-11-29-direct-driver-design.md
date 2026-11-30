# Direct graphics driver calls: an opt-in second build

## Why
WoW runs at about 50 FPS under nekoNT and about 165 FPS under Proton-GE (unmatched routes, so the size of the gap is approximate).

- Every Vulkan command goes through one lock in the guest driver (`cs` in `gpu/nekovk.c`) and is then replayed by one thread in a second
  process (`ntgpu`). In WoW, the six job workers spend about 40% of their time waiting on that lock.
- Offline (`tools/wowbench/offline.py`), with no CPU work per draw: Proton 2821 FPS, nekoNT 330. With CPU work added: 158 against 107.5.
  At no added work, `ntgpu`'s replay thread is 97-98% busy.
- A throwaway test ran the NVIDIA driver inside a dynamically linked nekoNT. Recording a fill command on six threads: 48-52 million a
  second, against 15-16 million through the bridge. The calls started from nekoNT's system-call handler, not from Windows code.

**Not known:** how much WoW's frame rate would improve.

## Goals
1. A chosen 64-bit Windows program calls the host Vulkan driver in its own process, with no encoding, shared queue or second process.
2. Every other program runs on today's code.
3. Measurements stop the work early if the speed is not there.

**Success:** WoW renders correctly and gets clearly more FPS than through the bridge on a matched flight.

**It has failed if:** it is correct but not clearly faster, or it freezes, crashes or renders wrongly where the bridge does not.

**Not in this work:** direct calls for 32-bit programs (they would need every Vulkan struct translated and mapped memory below 4 GB); a
setting in the manager; shipping the second build in releases; replacing the bridge; per-command-buffer queues.

## Approaches considered
| Approach | Trade-off |
|---|---|
| **1. Opt-in second build (chosen)** | Today's static build stays the default; a dynamic build serves listed programs. Two builds to test, and each process must start in the right one. |
| 2. One dynamic build for everything | One build, but a problem reaches every program, and all releases tie to the host's C library. |
| 3. Keep the bridge, replay command buffers in parallel | Keeps the static build and helps 32-bit, but still encodes, copies and decodes each command, with ordering risk. Speed unmeasured. |

Loading a second C library into the static build was ruled out: two libraries would have to manage the same threads.

You chose 1. It can become the only build later if it proves reliable.

## Design

### 1. Two builds from one source
- `ntlayer`: static, built as today. Direct-only code is compiled out, so it behaves as before.
- `ntlayer-direct`: the same sources, dynamically linked, with `-no-pie` at the same text address, built next to `ntlayer`.
- Both speak the same protocol between parent and child processes, so either can be the parent of the other.

**Known problem:** nekoNT traps system calls made outside its own program text. In a dynamic build the C library is outside it. The test
copy crashed until a handler passed those calls to Linux. With that handler, the thread, file, shell-path and `vkfill` tests passed,
`w11_api` aborted, and some D3D9 and D3D12 tests failed. Those failures are not diagnosed.

### 2. Choosing the build
`NT_DIRECT=Wow.exe,...` lists program file names (case ignored). A process belongs in the direct build only if its image is 64-bit, is on
the list, and `ntlayer-direct` is next to `ntlayer`. One rule applies both when nekoNT starts and when it launches a child, so a listed
child of an unlisted parent goes direct, and an unlisted child of a direct parent goes back to `ntlayer`. Each direct process logs one line
saying which graphics route it got.

If `ntlayer-direct` cannot start, or the driver cannot load, the program must still run through the bridge, with a log line saying why.

### 3. The guest driver
It stays one `nekovk.dll`; the direct code is 64-bit only, and the 32-bit build is unchanged. When it loads, it asks nekoNT whether this process is direct. If not, nothing changes. If so, it hands the
Windows Vulkan loader a second set of functions:

- generated from `vk.xml`, in their own source files;
- each calls the host driver's function, converting from the Windows to the Linux calling convention;
- the same commands and extensions the bridge advertises, so a program sees the same features and the comparison is fair;
- structs pass unconverted. A generated check must compare the size and every member offset of each carried struct between the Windows and
  Linux compilers, and fail the build on any difference;
- dispatchable handles (instances, devices, queues, command buffers) stay wrapped, because both Vulkan loaders write to a handle's first
  word. Calls unwrap them, including those inside structs and arrays;
- allocation and debug callbacks are dropped, as today, so the driver never calls back into Windows code.

### 4. Crossing into the driver
A driver call counts as being **inside nekoNT**, like a system call:

| Concern | Rule |
|---|---|
| Linux system calls | Trapping is off for the thread during the call and on again after it. |
| Pausing a thread (`SuspendThread`) | Entering marks the thread as out of its own code, with the registers a pauser or stack scanner reads. On return it parks if a pause is pending. So a paused thread finishes its driver call, and releases the call's locks, before stopping. |
| Ending a thread or process | Takes effect on return, as for a system call. A whole-process exit must still finish while another thread is in a long driver call. |
| Stack | The driver runs on a per-thread host stack. Windows stacks default to 1 MB, which shader compilation may exceed. |
| Faults in the driver | Reported as a crash naming the host library, then the process ends. They are not handed to the program's exception handlers. |

nekoNT already does a limited version of this for five Windows services (`nt_direct`), and already parks paused threads this way after
system calls (`ut_user_enter`). Reuse those rather than adding a second mechanism. The common path must not cost a system call.

### 5. Memory
- `vkMapMemory` returns the driver's own pointer. The shared heap and the interception of the driver's memory mappings are not used.
- Windows memory operations must never replace or release a mapping the driver made, and a memory query must not report one as free.
  Audit nekoNT's fixed-address mapping calls for this.

### 6. Windows on screen
Reuse today's window code: the guest-side swapchain, and the zero-copy path to the viewer that `ntgpu` provides, moved into source shared by
`ntgpu` and `ntlayer-direct`. Its fallback that copies into the window must work too. The frame pacing setting `NT_VKPACE` keeps its meaning.

## Stages and gates
Work stops at a failed gate and the result is reported. Nothing before stage 4 needs you to play.

| Stage | Builds | Gate to pass |
|---|---|---|
| **1. Dynamic build** | `ntlayer-direct`, no direct graphics | `tests/gpu_regress.sh`, `tests/w11/`, and the thread, file, shell-path and `seh` tests give the same results as a static build of the same source. |
| **2. Direct calls, no window** | Guest functions, boundary, layout check, memory | `vkfill`, `vkmt` (including thread churn) pass direct. A new test pauses, resumes and reads the context of threads that are making Vulkan calls, without hangs. A memory test finds no overlap with driver mappings. Then **the speed gate** below. |
| **3. Windows** | Presentation | `vkpresent` and the D3D9, D3D11 and D3D12 tests give the bridge's results or better. |
| **4. Programs** | Build selection and child processes | A listed child starts direct from an unlisted parent and the reverse. The fallback works. Then one WoW session. |

Stage 2 includes the window-related instance and device extension handling that DXVK's `dxgi` and `vkd3d-proton` need in order to
start, even though nothing is shown yet.

**Speed gate**, with `offline.py` (its D3D12 test renders offscreen, so it can run before window support). Medians of at least three runs,
direct against the installed bridge:

- no added CPU work per draw: at least **1.5 times** the bridge's FPS;
- `--work 13000`: at least **15% more** FPS.

For scale: Proton is 8.5 times the bridge in the first case and 1.47 times in the second. These thresholds are my proposal.

**In WoW:** the same flight with `/bench 120`, once through the bridge and once direct. If the difference is too small to tell apart from
run-to-run variation, it counts as not clearly faster.

`offline.py`, `tests/gpu_regress.sh` and `bench.py` each gain a way to select the direct build.

## Constraints
- The static `ntlayer`, the bridge path and 32-bit programs behave as before.
- Several files involved have uncommitted work. Build on it as it is and do not revert it. Do not commit unless asked.
- Do not replace the installed nekoNT, `gpu/out`, `gpu/out32`, or the repository's `ntgpu`, `ntlayer` or `ntview-wl`, and do not run
  `gpu/build.sh`. Build into `tools/wowbench/build/`.
- Tests use their own Windows environment, never the installed one.

## Open risks
- The stage 1 failures may have more than one cause.
- Calls made directly from Windows code, on a switched stack, have not been tried.
- A driver call that waits a long time for another paused thread could still hang. The bridge does not expose the program to this.
- `fork` (used to launch child processes) in a process with the driver loaded is untried.
- Only NVIDIA on this machine will be tested.

## Left to the builder
How the dynamic build handles the C library's system calls (the pass-through handler is known to work partly); how the guest reaches the
per-thread boundary state; the generator's layout; names of the new private service operations; the host stack's size; the new tests' form.
