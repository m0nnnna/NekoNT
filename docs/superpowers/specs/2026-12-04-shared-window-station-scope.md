# Scope: windows that more than one process can see

Date: 2026-12-04. Status: scope only, nothing built.

## Why

Teams stops because its WebView2 browser process cannot attach to Teams' window. Every nekoNT process loads its own
copy of win32k, so each has its own window station, desktop, handle table and window list. A test with two processes
(`xw.c`, written in the session scratchpad and since deleted) gave, in process B for a window made in process A:
`IsWindow=0`, `GetWindowThreadProcessId` -> 0, `SetParent` -> error 87. WebView2 creates its window as a child of the
host's HWND, so it fails there. Teams log: `EndCreateController ... 0x80010108` (RPC_E_DISCONNECTED), repeated with
4/8/12 s back-off; the browser shuts its profile down about 0.5 s after it starts.

Other things that need the same ability: any WebView2 app (Teams, new Outlook, Xbox app, many launchers and
installers), `SetParent`/`EnumWindows`/`FindWindow` between programs, `SendMessage` between processes, shared clipboard
and drag and drop, `AttachThreadInput`, out-of-process COM servers with windows. Programs that keep all their windows in
one process (Battle.net's CEF, Firefox, WoW, Notepad++) are unaffected, which is why nothing has hit this yet.

## What the code looks like today (checked)

- Each process runs `win32k.sys` in-process (ntk.inc): `NtUserInitialize`, `NtUserCreateWindowStation`,
  `NtUserCreateDesktop` and the display setup run in every child (seen in every child's log).
- The kernel emulation assumes one process: `PsLookupProcessByProcessId` always returns the local EPROCESS
  (ntk.inc:670); kernel locks (`ntk_locks`) and the baton (`ntk_baton`, a plain pthread mutex) are per process; the
  kernel pool (`KPOOL_BASE` 0x7ff800000000, 16 GB) is `MAP_PRIVATE`; each process has its own framebuffer memfd and
  presenter (`ntview-wl`).
- Good news: win32k's own writable globals are small (`.data` is 16 KB). Nearly all its state lives in the kernel pool,
  the desktop heap and the session/shared-info section views, which are already `memfd` mappings placed at fixed
  addresses. `htab`, the kernel pool and the win32k image sit at the same address in every process.
- 20 call sites in win32k use `KeAttachProcess`/`KeStackAttachProcess` (window.c, message.c, hook.c, desktop.c,
  winsta.c, job.c, ime.c): those touch another process's memory and would need `process_vm_readv`/`writev` or a
  mapping.
- 22 `KeUserModeCallback` sites: win32k calls into user mode on the current thread (window procedures, hooks).

## Options

### A. One shared win32k state ("a real session") - recommended if we do it at all

Make the pieces win32k keeps in memory shared between every process of the prefix, so all processes see one window
station, desktop, window list and message queues, as on Windows.

Work items:
1. Shared kernel pool: back `KPOOL_BASE` with a memfd, `MAP_SHARED`, same address in every process; allocator state
   (`kp_next`, free lists) and its lock move into the shared region.
2. Shared win32k data: load the win32k image's `.data`/`.bss` from a memfd mapped shared; the first process initialises
   it (DriverEntry, `NtUserInitialize`, window station, desktop, display), later processes only attach and run the
   per-process callouts (`ProcessCallout`/`ThreadCallout`).
3. Process-shared synchronisation: baton -> `PTHREAD_PROCESS_SHARED` mutex in shared memory; `ntk_locks` owner = (pid,
   tid) and wake-ups through futex words in shared memory (today `ntk_wake_th` uses a per-thread futex or eventfd);
   `ntk_do_wait` on KEVENTs that live in the shared pool must wake across processes.
4. Process and thread identity: EPROCESS/ETHREAD per process allocated in the shared pool; `PsLookupProcessByProcessId`,
   `PsLookupThreadByThreadId`, `ObReferenceObjectByHandle` and `ObReferenceObjectByPointer` must find objects of other
   processes (they can only return pointers; the pointers are valid everywhere because the pool is shared).
5. Cross-process messaging: win32k already queues messages per thread and signals events; with 1-4 done a posted
   message reaches the other process. `SendMessage` to another process's window must be run by the owner thread inside
   its `GetMessage`/`PeekMessage` (win32k's normal path), so the callback executes in the owner process: no new code if
   the owner thread is waiting in win32k, but a thread in a long compute loop is as blocked as on Windows.
6. The `KeAttachProcess` sites: replace the attach with copies through `process_vm_readv/writev` (or a shared mapping)
   in the emulation of the Mm/Ke helpers win32k calls (probe-and-copy, `MmCopyVirtualMemory`).
7. Per-process mappings: the desktop heap, shared info and GDI shared handle table are mapped per process at addresses
   the first process picked; later processes map the same memfd at the same address (already how `ntk_map_sec` works
   for one process; needs the address recorded in the shared region).
8. One display: only the first process owns the framebuffer and the presenter; later processes attach to the same
   framebuffer memfd. The seamless window list then shows windows from all processes in one place (it already lists
   "visible top-level windows" from the one win32k), and input goes to whichever window is under the pointer.
9. Lifecycle: a process that dies must release its locks, threads, windows and hooks (win32k's own thread/process
   cleanup callouts), without taking the session down. A crashed process must not leave the baton held (robust mutex).
10. DXGK/GDI side: `d3dkmt` and the WDDM stubs keep per-process adapter handles; they need per-process state kept in
    process memory, not in the shared pool (open question: which win32k GDI/DX tables are process-owned).

Rough size: new code is mostly in ntk.inc/threads.inc/ntlayer.c (shared allocator, sync primitives, object lookup,
attach replacement, session attach/init), perhaps 1,500-2,500 lines, plus fixes that only appear when two processes
really interact. Estimate: 3-6 weeks of work for someone who knows this code, high uncertainty (items 5, 9 and 10 are the
risky ones). Every GUI program's start-up path changes, so regression risk is high: gui_smoke, Notepad++, Firefox,
Battle.net/WoW, OpenTTD and the thread/leak tests all need re-running throughout.

Cheapest proof before committing (about 3-5 days): items 1-3 and 8 only, two processes: A makes a window, B calls
`IsWindow`, `GetWindowThreadProcessId`, `SetParent`, `PostMessage` on it. If that works, the rest is volume; if win32k's
start-up cannot be shared that simply, stop.

### B. Fake just enough for WebView2 (window proxying)

Keep per-process win32k. In the browser process, translate a foreign HWND into a local proxy window; make the presenter
embed the browser's surface in the host window; route input and size changes by hand.

- Pro: no change to win32k's state model.
- Con: Chromium uses a long tail of window APIs on its host window (`GetAncestor`, `GetWindowRect`, `ScreenToClient`,
  `SetWindowPos` with the foreign parent, focus and activation, DPI queries, hooks); each needs a hand-written
  forwarder and the proxy is wrong whenever the host moves or resizes. The embedded surface needs cross-process
  composition in `ntview-wl`. Helps only WebView2; does nothing for the general problem. Estimate 2-4 weeks, likely to
  keep needing patches. Not recommended.

### C. Avoid the cross-process window

Ask Teams for a mode that does not parent across processes (WebView2 composition hosting). That mode renders through
DirectComposition and shared DXGI surfaces, which is the same cross-process problem for textures and needs real
composition output (the current `windows.ui.composition` DLL draws nothing). Teams also decides the mode (log shows
`visual=0`). Not a way out.

### D. Forward every NtUser/NtGdi call to one win32k server process

One process owns win32k; clients send their syscalls to it. Needs argument marshalling for several hundred calls with
pointers and structures, and window procedures still run in the client, so callbacks need IPC too. More work than A with
no advantage. Not recommended.

## Recommendation

If Teams and WebView2 apps matter for compatibility, do A, starting with the 3-5 day spike above and stopping there for
a decision. If they do not, leave this and note it as the known limit: programs whose windows all live in one process
work, programs that need two processes to share windows do not.

## What is already done that this builds on

- Section handles honour `bInheritHandle` (CreateProcessAsUser works), `NtUnmapViewOfSection` only unmaps at a view's
  base, win32k's Zw* allocations go through the normal memory handler (commits `aaf26bb`, `0f9ab59`, `a5ab600`).
- Debug aids: `NT_PROCLOG`, `NT_EXITTRACE`, SIGUSR2 thread dump (baton owner, kernel locks), Teams' own log, Chromium
  logging through `NTENV_WEBVIEW2_ADDITIONAL_BROWSER_ARGUMENTS`.

## Progress (branch `shared-session`)

Switch: `NT_SESSION=1` (default off; nothing changes without it). The first process creates the session arena, children
inherit it as `NT_SESSION_FD`; checked with `NT_PROCLOG=1` ("created"/"joined the shared arena").

Done and tested (gui_smoke 64/32-bit, thread_leak, unmap_inner pass with and without the switch; the two-process test
xw.exe shows the child "joined"):
1. The kernel pool arena (KPOOL_BASE, 16 GB) is a `MAP_SHARED` memfd with an allocator header (shared free lists and a
   spin lock) at its start (`kphdr` in ntk.inc). Kept across `spawn_child`'s close_range.
2. EPROCESS, ETHREAD, object bodies and their names are allocated in that arena in a session (`ntk_salloc`).
3. The kernel-lock table (`ntk_locks`: ERESOURCEs, push locks, fast mutexes, including win32k's USER lock) lives in the
   arena header, owners are tokens (pid << 32 | tid), table and owner changes are guarded by a spin lock, and a lock
   whose owner process is gone is taken over.

Still to do, in this order (each found by reading the code, not yet tried):
4. Session registry in the arena header, with a three-state "win32k initialised" flag (0 none, 1 initialising, 2 ready,
   decided by compare-and-swap, so it is whichever process first needs win32k, not the arena's creator): `ntk_ssdt`,
   `ntk_ssdt_limit`, `ntk_sspt`, `ntk_callouts` (copy of the 0x88-byte table), the list of loaded kernel modules with
   their bases (win32k.sys, ftfd.dll, hidparse.sys, framebuf.dll, kbdus.dll), the named kernel objects (`ntk_named`, the
   window station and desktop), the framebuffer memfd and its address.
5. Share each kernel module's writable sections: right after `ntk_load` map them over from the session memfd (first
   process copies its bytes in; later processes only map). Load modules at the same bases in every process (force the
   base from the registry). Put the stub page (`ntk_stubs`) at a fixed address so unresolved-import stubs agree.
6. Attach path for a second process in `ntk_boot`/`ntk_session_start`: load the modules, replay the registry, do not
   run DriverEntry, `NtUserInitialize`, `NtUserCreateWindowStation`/`Desktop` or the display setup; run only the process
   and thread callouts, then open WinSta0 and Default by name (`NtUserOpenWindowStation`, `NtUserSetProcessWindowStation`,
   `NtUserOpenDesktop`, `NtUserSetThreadDesktop`) and keep the handles.
7. Process identity: `PsGetProcessId`, `PsGetThreadProcessId`, `PsGetThreadId` and `PsLookupProcessByProcessId` /
   `PsLookupThreadByThreadId` currently answer for the calling process only (`ntk.inc`: `NTID(getpid())`, always the local
   EPROCESS). They must read the pid and tid from the EPROCESS/ETHREAD instead (store them in the shared objects), and
   the two lookups must search a process/thread table in the arena. Without this `GetWindowThreadProcessId` is wrong.
8. Sections win32k creates (desktop heap, shared info, GDI table) are `ksec` objects with a process-local fd and
   process-local mapping list; they need a session-wide name (an `shm_open` file) so another process can map the same
   bytes at the same address, and the `ksec` struct itself in the arena.
9. Framebuffer: map the session's framebuffer memfd at a fixed address in every process; only one process runs the
   presenter (`ntk_viewer_up`) and publishes the window list.
10. Replace the `KeAttachProcess`/`KeStackAttachProcess` stubs with real cross-process access for the 20 call sites
    (`process_vm_readv/writev`, or a mapping), starting with window.c/message.c/hook.c.
11. Process exit: process callout exit, thread exits, and release of locks and windows owned by the process.

Test after 6 (the real spike goal): `xw.exe` process B sees `IsWindow=1`, a real thread id and process id, and
`SetParent` succeeds; then post a message from B and see it arrive in A's window procedure.

### Update: steps 4-8 built (same branch)

A second process now attaches to the first process's win32k instead of starting its own (`NT_SESSION=1`). Test
`xw.exe` (window in process A; child B calls `IsWindow` and `GetWindowThreadProcessId` on it): B gets
`IsWindow=1` and A's real process and thread id, where before it got 0, 0, 0.

What was added:
- Session registry in the arena header (`struct kreg`): win32k state flag (0/1/2, compare-and-swap, so the first
  process that needs win32k brings it up), service table, callout table, module list with bases, named objects,
  framebuffer address, a process and thread identity table, section allocator state.
- `ntk_share_data`: each kernel module's writable sections are copied into the session file by the first loader and
  mapped from it by every process; modules load at the registry's addresses.
- Attach path (`ntk_boot`, `ntk_session_start`): load the same modules, replay the registrations, skip DriverEntry and
  display setup, run the process and thread callouts, open `WinSta0`/`Default` by name, map the session framebuffer
  at its fixed address (`NTK_FB_ADDR`); the attached process neither presents nor publishes the window list.
- Identity: EPROCESS/ETHREAD carry pid/tid/eprocess at +0x1000/+0x1008/+0x1010; `PsGetProcessId`,
  `PsGetThreadId`, `PsGetThreadProcessId`, `PsGetThreadProcess`, `PsLookupProcessByProcessId`,
  `PsLookupThreadByThreadId` read them; user-thread ETHREADs are allocated in the arena.
- Sections: anonymous sections live in a 4 GB section area of the session file mapped at `KP_SECVA` in every process, so
  kernel (session/system space) views have the same address everywhere and user views map the same bytes; freed ranges
  are punched out and reused. File-backed kernel views get fixed addresses from a table (`reg.fv`) that attaching
  processes replay. KEVENT and FILE_OBJECT blocks that win32k keeps pointers to come from the arena.
- Kernel LUID: `SeQueryAuthenticationIdToken` answers 0 (the window station user LUID is 0 here), so a second
  process is interactive on WinSta0.
- Object lookup by session-relative path (`\Sessions\1\Windows\WindowStations\WinSta0`) falls back to the leaf name.

Open at this point (found by running the test):
- B crashes in `CreateWindowA` (even for its own window): an access violation in ntdll's activation-context code
  (`RtlDeactivateActivationContextUnsafeFast`) on a pointer in A's address space, while win32k is inside the call.
  Most likely a window or class field that win32k stores as a user-space pointer of the creating process (the window's
  `pActCtx`, the client delta of the desktop heap, or a client-side callback table entry) and that B reads with A's
  value. Next: print `ClientInfo.ulClientDelta`, `CallbackWnd.pActCtx` and the desktop heap mappings in B.
- Still not done: `KeAttachProcess` sites (step 10), process exit cleanup (step 11), robust handling when the process that
  started win32k exits (its timers, input threads and display claim go with it), one shared presenter for windows
  of all processes.

### Update 2: the spike goal is met

`tests/xwin_run.sh` (two processes, `NT_SESSION=1`): the second process finds the first one's window (`IsWindow`,
owner pid/tid), creates its own window, `SetParent`s it onto the first process's window (`GetAncestor` returns it),
posts a message and sends one with `SendMessageTimeout` (result 99): both arrive in the first process's window
procedure. gui_smoke 64/32-bit pass with the switch off and on; unmap_inner, pipeinherit, thread_leak pass.

Found on the way and fixed:
- The window station's atom table was allocated from the creating process's private heap (ntdll's atom table), so the
  second process read an address of the first one when looking up a class atom. In a session the seven atom table
  functions win32k imports are provided by ntk.inc and keep the table in the shared arena.
- win32k's parse routines read an ACCESS_STATE that `ObOpenObjectByName` did not pass (NULL dereference at
  `IntCheckParsedObjectAccess`); it now passes one that grants the requested access.
- `ET_*` identity fields, `SeQueryAuthenticationIdToken` (LUID 0), session-relative object names (leaf match).

Teams with `NT_SESSION=1`: the WebView2 children attach to the session (8 attached in one run) but Teams now stops earlier
in its own composition setup: `ICompositionGraphicsDevice::CreateDrawingSurface` (slot 6) needs a drawing surface object
(`ICompositionDrawingSurface`, `ICompositionDrawingSurfaceInterop` with BeginDraw/EndDraw). ICompositor2's factory methods
(`CreateMaskBrush`, lights, backdrop brush, ...) are accepted by "sink" objects in tools/wuc. So the cross-process window
blocker is solved at the win32k level; what is left for Teams is composition (drawing surfaces, effects) and checking that
the WebView2 browser stays up once its parent window is visible to it.

Still open for the session itself: step 10 (`KeAttachProcess` sites: WM_COPYDATA, clipboard, hooks and DDE between
processes), step 11 (cleanup when a process exits, and what happens when the process that brought win32k up exits first:
its raw-input thread, timers and display claim), one presenter showing windows of all processes, default-on policy
(`NT_SESSION` is opt-in today; the manager would set it), and 32-bit processes (WoW64 views must stay below 2 GB).

### Update 3: hardening (same branch)

- TEBs in a session come from a shared TEB area (`KP_TEBVA`, 1 GB of the session file, 16 KB slots, freed slots reused), so
  the user pointers win32k keeps into another process's TEB (`pClientInfo`, written by several of the `KeAttachProcess` sites)
  are valid in every process. Not for WoW64 threads (their TEBs must be below 4 GB); 32-bit processes work in a session
  (gui_smoke 32-bit passes) but a 32-bit thread's CLIENTINFO is not visible to other processes.
- A handle to a session process resolves to that process's EPROCESS (`ObReferenceObjectByHandle`) and EPROCESS carries its
  W32PROCESS at +0x298 (win32k reads `Process->Win32Process` directly; this tree's offset is the header's 0x288 + 0x10).
- Lifecycle tests `tests/xlife_run.sh` pass: the process that brought win32k up can exit while a second one keeps creating
  windows and pumping messages; a second process can exit and the first one goes on creating windows and enumerating.
  Locks held by a process that died are taken over (token owners with a pid check).
- Regression: gui_smoke 64/32, thread_leak, thread_exit, pipeinherit, selfhandle, unmap_inner pass with `NT_SESSION` off and on.

Known gaps, not done:
- `NtUserWaitForInputIdle` on a child returns WAIT_FAILED with or without a session (a process handle other than the current
  process's did not resolve before; in a session it resolves only once the child has started win32k, and
  `ZwQueryInformationProcess` called from win32k is the ntdll stub, which must be replaced with a kernel-side version first).
- The `KeAttachProcess` sites that touch another process's heap or code (hook.c: reading a hook's module name, ime.c, window.c
  combo box info when the window is in a WoW64 process) still run as no-ops.
- When the process that started win32k exits, its raw-input thread, timers and display claim end with it (the windows and
  messages of the others keep working, which the lifecycle test shows, but host input to the remaining windows needs a new
  owner: the presenter and input thread belong to the first process).
- One presenter for all processes' windows is untested visually (the first process presents; the attached ones do not spawn a
  viewer and do not publish the window list).
- `NT_SESSION` is opt-in. The manager would set it for apps that need two processes to share windows (WebView2).

### Update 4: presenter handover and exit cleanup (2026-12-05)

- The presenting process is recorded in the session registry. When it is gone, the first surviving process to notice takes
  over the viewer, the window list and host input. Drawing by any process now starts the viewer.
- A process that exits through NtTerminateProcess on itself runs win32k's thread and process exit callouts, so its windows
  no longer stay behind in the session.
- `tests/xlife_run.sh` checks both.

Still open: processes that are killed or crash (no callouts run); windows of other threads of an exiting process; the
presenter's window list is only refreshed while it makes calls or waits in the message loop (a launcher blocked in
WaitForSingleObject does not refresh it); none of this has been seen with a real host window yet.

## Update 5: cleanup for killed and crashed processes (2026-12-05)

The presenting process now looks for session processes whose Linux process is gone and runs win32k's thread and process exit callouts for them, answering as the
dead thread while each runs. `tests/xlife.c` mode K covers it (a killed child's window goes away).

A process killed inside a win32k call leaves `THREADINFO.ReferencesList` pointing at its private kernel stack, which crashed the survivor; the list is dropped
before the callout (offset hardcoded: `TI_REFLIST`).

Still open:
- A process killed while holding win32k's global lock (or a session kernel lock) would likely stall the session. Not tested.
- Only the presenter cleans up, and only while it makes calls or waits in a message loop.
- If the presenter itself is killed, the takeover process cleans up after it (not tested separately).

## Update 6: processes killed inside win32k (2026-12-05)

A new stress test (xlife `S`) kills a process that is busy in win32k, 12 times per run. It crashed 3 of 3 times before this work; 14 of 14 runs passed after it.

- Locks held by a dead process are taken over: exclusive holds (a killed, unreaped process counts as dead), shared holds (holder pids are now recorded) and the two internal spin locks.
- A GDI object locked by the dead thread has its owner and count cleared when its lock is taken over, and the dead thread's lock counts are cleared before its exit callout.
- Cleanup reads and writes the dead process's user memory (GDI attribute pools); those pages are backed with zeroes while it runs.

Still open: state win32k was halfway through changing when the process died is not repaired. At most 8 shared holders per lock are tracked. Not tested against real applications.

## Update 7: features across processes

NtAddAtom/NtFindAtom/NtDeleteAtom use one atom table in the session (they were per process, so GetProp by name failed on another process's window); NtQueryInformationAtom (basic) added. tests/xwin covers WM_COPYDATA, window text, window properties, registered messages and the clipboard across two processes. Not yet covered: hooks, DDE, IME.

Hooks and DDE (tests/xhook): WinEvents, low-level keyboard hooks and DDE worked as they were. Global DLL hooks set by another process were skipped by win32k (co_HOOK_CallHooks); fixed in LiberNT win32k hook.c, and user32 no longer calls the owner's address when the DLL does not load (other bitness). Needs the rebuilt win32k.sys, both user32.dll and a regenerated win32k.syms. IME not covered yet.

Open: tests/xlife mode S hangs in about 1 run of 10 (also with the old DLLs).

Update 8: the intermittent `xlife S` hang was a leaked shared klock hold (count 1, no holder recorded): a process killed between the two updates. The holder list is now the only record, one store per acquire/release (session header grew to 2 MB). The SIGUSR2 dump now says which klock the signalled thread waits for. After the fix: 78 stress runs without a hang; one further suite run stopped at round 8 of 12 and did not recur (cause not examined).

Update 9: raw input after a presenter handover (2026-12-06). win32k's raw input thread (RIT) lived in the first process, so the process taking over switched host input to NtUserSendInput and no RIT was left (WoW started from Battle.net never got mouse-look). The new presenter now waits until the old one is cleaned up, clears `ghMouseDevice`, `ghKeyboardDevice` and `ptiRawInput` under the user lock, sets ST_RIT in `gdwPendingSystemThreads` and starts its own RIT (thread "rit"; its thread callout runs at its first win32k call, because ClientThreadSetup needs a system call frame). Host input keeps going to the class devices meanwhile. If the RIT is not reading both devices 5 s later, or win32k.syms lacks those names (rewrite it with tools/win32k_syms.py), or the process is WoW64, it falls back to NtUserSendInput as before. xlife mode R covers it. Not done: the dead process's device handles are not closed; `gptiDesktopThread` is not restarted.
