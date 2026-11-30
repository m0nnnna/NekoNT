# nekovk: hold the bridge lock for less time

## Why
WoW runs at about 50 FPS under nekoNT and about 165 FPS under Proton-GE (unmatched routes, SM5 against SM6, so the size of the gap is
approximate). A wait trace (`tools/wowbench/results/20261129-025300-profile`) showed:

- WoW's six job workers each make about 38,000 short lock waits a second and spend about 40% of their time in them. Almost all are on
  `cs` in `gpu/nekovk.c`. The main thread spends about 20% of its time in waits on `cs`, and about 41% waiting for the workers (earlier trace).
- Every Vulkan command takes `cs`. It is held while the command is turned into bytes, and through the whole round trip for calls that
  need a reply.
- `cs` is created with no spin count, so a thread that finds it held goes straight to a keyed-event sleep.

## Goals
1. Less time spent waiting on `cs`.
2. More FPS on the matched flight, or clearly less CPU at the same FPS.
3. The host still replays commands in the order it does today.

**Not in this change:** per-command-buffer queues; reusing `GetPhysicalDeviceMemoryProperties2` results (a separate, later change);
anything about SM5, ray tracing or the monitor count.

**It has failed if:** lock waits drop but neither FPS nor CPU use improves, or it renders wrongly, crashes or hangs where today's code
does not.

## Constraints
- One shared request queue stays. Its append order is the host's replay order.
- `gpu/nekovk.c` has uncommitted work. Build on it as it is and do not revert it.
- Test builds do not replace the installed nekoNT or `gpu/out`.

## Approaches considered
| Approach | Trade-off |
|---|---|
| **A. Encode outside the lock, spin before sleeping (chosen)** | Small, keeps ordering, covers drawing commands and descriptor updates. Every command still takes the lock, adds one copy, and spinning costs CPU. |
| B. One queue per command buffer | Could remove far more locking, but is a bigger change with ordering and object-lifetime risks, and does not cover `vkUpdateDescriptorSets`. |
| C. Several queues replayed in parallel | A redesign of the guest and `ntgpu`. Not justified by what is known. |

You chose A. B is reconsidered only if waits on `cs` stay high after A.

## Design

### 1. Encode queued commands privately
For commands that are only queued (226 generated thunks that send with `vkb_post` or `vkb_postk`; none reads a reply):

1. Encode the record into a buffer owned by the calling thread, without `cs`.
2. Take `cs`; apply the existing "nothing in flight, start over" reset; copy the sealed record to the end of the shared queue; apply the
   existing size threshold and `vkb_kick` rules (queue submissions still kick at once); release.

- A record that does not fit the private buffer takes today's locked path. It is never dropped because of the private buffer.
- Calls that need a reply, and the hand-written commands in `nekovk.c`, keep today's path.
- Wrappers that already hold `cs` around a generated call (descriptor pool reset, destroy and free) keep holding it. The lock is
  recursive, so their record is still appended before the descriptor set ids they release can be reused.
- The private path must not touch the shared writer (`tw`), the reply arena or the queue offsets outside `cs`.

**Why order is preserved:** one thread's records are appended in call order. If the program makes call A happen before call B on
another thread, A has returned, so A is already appended. Calls the program does not order have no required order today either.

### 2. Spin before sleeping
Create `cs` with a spin count. LiberNT's `RtlEnterCriticalSection` already retries that many times before it waits, on machines with
more than one CPU.

### Switches
Both parts can be turned off in the same build, so each can be measured on its own:

| Guest variable | Effect |
|---|---|
| `NEKOVK_LOCKENC=1` | encode under the lock, as today |
| `NEKOVK_SPIN=<n>` | spin count; `0` is today's behaviour |

Set them from the host with the `NTENV_` prefix, for example `bench.py run nekont --set NTENV_NEKOVK_SPIN=0`. The starting default is
private encoding on and a spin count of 4000. The final defaults come from the measurements.

**Changed after measuring (2026-11-29):** the default spin count is `0`, not 4000: spinning showed no gain in `tests/vkmt`. In WoW,
"old" is today's installed DLL (`bench.py run nekont --bridge installed`), because the new build with both switches off did not
measure like it in the stress test. The share of thread time waiting on `cs` turned out not to track speed there (it moves between
locks while run time stays the same), so run time was used.

## Test build and benchmark
`nekovk.dll` is loaded from the Windows environment's `system32`. The test DLL is built into `tools/wowbench/build/`. For a nekoNT run,
`bench.py` puts it into the environment and restores the original afterwards, the same way it handles the DXVK DLLs. Lock names in
`bench.py waits` must be read from the DLL that was actually loaded.

## Verification
**Before any WoW run:**
- A new test with at least six threads that record command buffers and update descriptor sets at the same time, and check the rendered
  pixels. It must pass with the switches both off and on, 64-bit and 32-bit.
- A forced small private buffer, so the locked fallback is exercised by the same test.
- The existing Vulkan, D3D9, D3D11 and D3D12 tests and `tearcheck` give the same results as today's DLL.
- With the wait tracer on, the new test shows less waiting on `cs` than with both switches off.

**In WoW:** the same flight, `/bench 120 spintest`, in the order old, new, new, old, where "old" is the new build with
`NEKOVK_LOCKENC=1` and `NEKOVK_SPIN=0`. Compare average FPS, 1% and 0.1% lows, hitches and CPU. Then one traced run for the share of
waits on `cs`. If one part alone could explain the result, measure each switch separately.

**Keep it** if FPS improves by more than the difference between the two runs of the same setting, or CPU use clearly falls with no loss
in FPS or lows, and nothing breaks. Otherwise the switches default to today's behaviour.

## Left to the builder
The private buffer's size and allocation; how the generator splits the queued thunks; how the 32-bit build gets its per-thread buffer;
the test's scene; spin counts to try after 4000.
