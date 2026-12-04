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
