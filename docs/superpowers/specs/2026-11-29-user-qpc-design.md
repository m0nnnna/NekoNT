# Reading the Windows timer from the CPU clock

## Why
Windows programs read a high-precision counter (`QueryPerformanceCounter`) very often. Real 64-bit Windows normally answers it inside the
program, from the CPU's clock. Under nekoNT it goes to the kernel path, which costs a trapped system call.

- In the last WoW counter run, the main thread made about 29,000 trapped timer requests a second, about 180 per frame at 163 FPS.
- Offline, one trapped request costs about 1.84 us in `ntlayer-direct`. That puts the cost near 0.33 ms of a 6.1 ms frame. **Estimate.**
- nekoNT's in-memory shortcut (`nt_direct_patch`) does not help these: in WoW's process the patched `NtQueryPerformanceCounter` stub ran at
  first and later had its original instructions again. We infer WoW's protection restored it. We did not see it happen.
- LiberNT's `kernel32.QueryPerformanceCounter` uses the fast route only when `SharedUserData->QpcData` is 1. Otherwise it calls
  `NtQueryPerformanceCounter` itself. On x64, `ntdll`'s fast route is a placeholder (`rtl/noperfctr.c`) that always says "not available".

**Not known:** which code in WoW makes these calls. The profile samples fit `kernel32`'s route but do not show the caller.

## Goals
1. In a 64-bit program, `QueryPerformanceCounter` and `RtlQueryPerformanceCounter` finish inside Windows DLLs, with no system call.
2. The counter never goes backwards, whichever route reads it.
3. nekoNT keeps working with either the old or the new `ntdll`.

**Success:** offline, a call costs under 0.1 us with the in-memory shortcut turned off, and the tests below pass. In WoW, trapped timer
requests mostly disappear. Any FPS gain is reported as measured; it is not a pass condition.

**It has failed if:** the counter ever goes backwards, a program misbehaves where it did not before, or WoW rejects or crashes with the new
`ntdll`.

**Not in this work:** 32-bit programs (they keep today's route); other clocks (tick count, system time); re-applying or hiding any in-memory
patch that a program has removed; changing `nt_direct_patch`; shipping the new `ntdll` in a release or the installed nekoNT.

## Approaches considered
| Approach | Trade-off |
|---|---|
| **A. `ntdll` reads the CPU clock (chosen by you)** | Behaves as Windows does, and the code is part of `ntdll`. nekoNT has to keep the conversion matched to the Linux clock. |
| B. `ntdll` calls Linux's clock function through an address nekoNT supplies | Same clock as today with no conversion, but Windows threads run code outside any Windows DLL, and a Linux clock-source change turns it into a real system call. |

Putting the in-memory patch back after a program removes it was ruled out: that is tampering against the program's protection.

## Design
Everything below is my proposal, apart from choosing the CPU clock.

### Shared data
nekoNT already maps `KUSER_SHARED_DATA` at `0x7ffe0000`, one page per process.

| Where | What |
|---|---|
| `QpcFrequency` (`+0x300`) | 10,000,000, as today |
| `QpcData` (`+0x3c6`) | 1 while the fast route is on, otherwise 0. This is the value LiberNT's `kernel32` already checks. |
| nekoNT block at `+0xe00` (unused today) | `magic`, `sequence`, `base_tsc`, `base_qpc`, `base_fraction`, `scale`, `max_age` (CPU ticks) |

The counter is `base_qpc + ((tsc - base_tsc) * scale + base_fraction) >> 64`, computed in 128 bits. The standard Windows fields (a bias and a
shift) cannot express a 10 MHz result from this CPU clock, hence the private block. `magic` stops this code doing anything on a real LiberNT
kernel, which has no such block.

### Reading (new `dll/ntdll/rtl/amd64/perfctr.c`)
1. Return "not available" unless `QpcData` is 1 and `magic` matches.
2. Read `sequence`; retry while it is odd. Read the fields, then `lfence; rdtsc`. Retry if `sequence` changed.
3. **Return "not available" if `tsc - base_tsc`, taken as unsigned, is above `max_age` (100 ms).** This covers a stalled updater, sleep and
   resume, and a CPU clock that was reset.
4. Compute the counter.

`RtlpArchQueryPerformanceFrequency` returns 10,000,000 under the same checks. `rtl/noperfctr.c` stays for x86. "Not available" makes
`RtlQueryPerformanceCounter` fall back to the system call, as it does now.

### One source for every reader
A host function, `qpc_now()`, applies the same formula to the same block. Every counter handed to Windows code comes from it: `ut_qpc`, the
`NtQueryPerformanceCounter` fallback in `ntlayer.c`, and `KeQueryPerformanceCounter` in `ntk.inc`. When the fast route is off, it returns the Linux clock, never below the floor. nekoNT's internal timeouts keep using the Linux clock
directly.

**Only the clock thread writes the block** (changed with the plan's approval). For a block that is too old, `qpc_now()` returns the larger of
the Linux clock and that same limit (see "Keeping it matched"), then rechecks `sequence`; the next update starts from at least that.
There is no writer lock, so nothing can deadlock inside a signal handler, and the clock thread blocks all signals so that no handler runs on
it part way through a write.

New processes start nekoNT afresh (the `fork` in `ntlayer.c` is followed by an `exec`), so each one runs its own clock thread. Test settings'
names are the builder's choice.

### Keeping it matched
nekoNT's existing 4 ms clock thread updates the block, and nothing else writes it.

- **Publishing:** make `sequence` odd, then a full memory fence, then read the CPU clock, write the fields, and make it even. A reader that
  accepted the old fields therefore read the CPU clock before the new base.
- **Normal update:** the new base is the old formula's value now, fraction included, so there is no step. The new `scale` is the CPU rate
  measured over the last second, adjusted to remove the difference from the Linux clock over about 100 ms. The adjustment is limited to
  0.1%.
- **Difference over 1 ms with nekoNT behind:** step forward.
- **Block older than `max_age`:** new base is the larger of the Linux clock and the most a reader can have been given: the old base plus
  how far the Linux clock has moved since (plus 0.2% and 2 us), never past the old formula's value at `base_tsc + max_age`. Readers only use
  the block while the machine is awake, so the counter cannot go backwards, and after sleep it stays next to the Linux clock. (Changed after
  review: using the 100 ms limit alone left it about 100 ms ahead after a resume, with programs milliseconds apart for about 100 s.) Any
  lead is then removed by running slightly slow.
- **Start:** the fast route stays off until the rate has been measured over at least 100 ms. Turning it on starts from the Linux clock.
  Start-up is not delayed.

### When it stays off
- Linux's clock source (`/sys/devices/system/clocksource/clocksource0/current_clocksource`) is not `tsc`. It is rechecked once a second.
- The CPU does not report an invariant CPU clock (CPUID `80000007h`, EDX bit 8).
- `NT_NOUSERQPC=1`.

When it turns off during a run, `QpcData` becomes 0 and `qpc_now()` never returns less than the last value the fast route could have given.

### Separate programs
Each process keeps its own block. Two processes can differ by their matching error. The aim is under 2 us while their clock threads run on
time. Windows promises one counter for all programs, so this is weaker; a program that passes counter values to another through shared memory
could see a difference of that size. If the two-process test exceeds 2 us, the next step is one block shared by all processes, which needs
its own design change.

### Building `ntdll`
- The change is a new patch, `third_party/libernt-patches/0006-ntdll-amd64-user-qpc.patch`, in the existing series.
- **`sysroot/` links into LiberNT's current build output, and the installed `ntdll` is identical to that file.** The new `ntdll` must be built
  somewhere else, and the existing output's checksum must be the same before and after. LiberNT's other uncommitted files stay as they are.
- Tests use it only in `tools/wowbench/build/testprefix`.
- For the WoW run, `bench.py` gets an option that swaps it into your prefix for one run and restores the old file afterwards, as it does for
  the graphics DLL.
- Mixing is safe: an old `ntdll` with new nekoNT falls back to the system call, and a new `ntdll` with old nekoNT finds `QpcData` 0.

## Tests
New `tests/qpc.c`, written first, run with `NT_NODIRECT=1` so the in-memory shortcut cannot pass them:

| Test | Pass |
|---|---|
| Cost per `QueryPerformanceCounter` | under 0.1 us (about 1.84 us today) |
| Order across threads: each reading compared with the newest published by any thread, mixing the Windows function and the system call, 60 s | never backwards |
| Order across two processes passing readings through shared memory | worst backwards difference reported, under 2 us |
| Match with the Linux clock: with `NT_QPCCHECK=1`, nekoNT prints the largest difference seen at each update | under 2 us on an idle machine |
| Stale block: the updater paused for 1 s by a test setting | readers fall back; never backwards |
| Clock source changes during a run (a test setting points at a file the test rewrites) | fast route turns off and on; never backwards |
| `NT_NOUSERQPC=1`, a 32-bit program, and old `ntdll` with new nekoNT | the counter works and advances at 10 MHz within 0.1% |

Then the existing graphics tests, direct and bridge. The bridge's known slow exit is expected.

Sleep and resume is not tested automatically; the stale-block test covers the same code.

## WoW check
One run with `NT_SYSSTAT=1` on the same flight master view. For timer requests that still trap, the counters add **who called**: the module
and offset of the return address. One run then answers both questions:

- Trapped timer requests mostly gone: the change reaches WoW's calls. Report the FPS.
- Still many, called from WoW's own modules: it calls the system function directly. This change cannot help those, and we stop there.

One run with counters on compares only with the earlier 163.5 FPS run, and a single pair does not settle a gain this small.

## Risks
- **Anti-cheat:** the change is an ordinary part of `ntdll` and patches nothing in a running program. How WoW's protection treats a changed
  `ntdll`, or the in-memory patches nekoNT already makes, is unknown. The risk is to your account.
- **Timing bugs** can be rare and look unrelated: stutter, network or audio trouble. `NT_NOUSERQPC=1` turns the route off to compare.
