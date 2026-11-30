# ntlayer spike

## Terminal command

`nekont [-v] [-d DIR] <program.exe> [args...]` runs a Windows program in the nekoNT environment with the manager's settings
(`manager/tools/nekont`; installed as `bin/nekont` in a release, symlink it into your PATH). It takes a Linux path
(`nekont ./setup.exe`), a Windows path, or a system32 name (`nekont cmd /c ver`). stderr goes to
`~/.local/state/nekont/logs/terminal.log` unless `-v` is given
(`-vv` adds file opens and unimplemented calls, `-vvv` traces every system call).

Runs LiberNT's real ntdll.dll / kernelbase.dll / kernel32.dll on Linux with no host changes.
NT `syscall` instructions are intercepted with Syscall User Dispatch (SIGSYS) and handled in userspace.

- `ntspike.c`  step 1: load ntdll, call one pure function and one trapped syscall.
- `ntlayer.c`  step 2: run the real loader (LdrInitializeThunk) for an .exe from a sysroot.
- `run.sh`     build + run, e.g. `./run.sh 'C:\windows\system32\hostname.exe'`; log in `run.log`.
- `sysroot/`   symlinks to the built LiberNT DLLs, hostname.exe and NLS tables (rebuild with the ln loop if the build moves).
- `NT_SNAPS=1` turns on the loader's LDR snaps debug output.

Status: `./ntlayer $PWD/sysroot 'C:\windows\system32\hostname.exe'` runs LiberNT's real hostname.exe
end to end on Linux and prints the host name (CRLF, exit 0). Run with NT_QUIET=1 for just the program output.

Stand-ins inside ntlayer.c (all in-process, single-threaded):
- CSRSS: NtAlpcConnectPort/NtAlpcSendWaitReceivePort answer the CSR connect handshake and ClientConnect;
  fake BASE_STATIC_SERVER_DATA (windows dirs, versions, SysInfo).
- Registry: tiny read-only table (Nls\CodePage, Tcpip\Parameters Hostname/Domain); everything else "not found".
- Files: NT paths map case-insensitively onto sysroot/c/.
Next: real handle/section semantics, threads, a registry hive, console (ConDrv), user32/win32k over Wayland.

## cmd.exe attempt (2026-11-13)
Root cause of the silent crash: ntdll's RtlRestoreContext executes `mov fs, [ctx+0x3e]` with SegFs=0, which on Linux
zeroes the FS base. libc (stack-protector canary, TLS) then faults inside our signal handlers, recursively.
Fix: signals enter through an asm stub (`nt_sig_entry`, inside the SUD allowed range) that re-sets FS (libc TLS) and GS
(TEB) bases with arch_prctl before any C code runs; SEGV on a gs-prefixed access at a tiny address just retries.
`ptr.c` is the ptrace tracer used to find it (`./ptr ./ntlayer <sysroot> <exe>`; single-steps after NtCreateFile).

cmd.exe now runs to a clean failure: user32's DllMain calls NtUserProcessConnect (win32k), gets STATUS_NOT_IMPLEMENTED,
and cmd.exe's delay-load of user32 raises 0xc06d007e. Next: a win32k stand-in.

## Status (2026-11-13)
Run: `python3 mksysroot.py` (sysroot from LiberNT's own image file list), then
`./ntlayer $PWD/sysroot 'C:\windows\system32\cmd.exe' /c <command>`; `NT_QUIET=1` hides the syscall trace.

Works: hostname.exe; cmd.exe /c with echo, set, cd, type, dir (volume header, listing, free space), %VAR% expansion,
`&`/`&&`, `if errorlevel`, exit codes, and launching other programs (`cmd /c hostname`, nested `cmd /c cmd /c ...`).
Verified 100/100 runs over 4 scenarios (hostname, nested echo, 3-level cmd, dir) with ASLR on.

How processes work: NtCreateProcessEx/NtCreateUserProcess fork+exec a new `ntlayer` (NT_CHILD=1, control socketpair on
fd 100). The child builds its PEB/TEB and says hello, then serves remote-VM commands (alloc/free/protect, initial
thread context) until NtResumeThread; process exit status travels back over the socket. NtReadVirtualMemory /
NtWriteVirtualMemory to a child use process_vm_readv/writev. A console-alloc request (CONSOLE_HANDLE_*) is cleared
so children inherit stdio instead of starting conhost.

Memory: every allocation is tracked (resvs[]); commit is only allowed inside a reservation, otherwise
STATUS_CONFLICTING_ADDRESSES; NtQueryVirtualMemory reports per-allocation regions (the kernel merges adjacent
anonymous mappings, so /proc/self/maps alone gave wrong sizes and corrupted heaps depending on ASLR).

Known gaps (see the later sections for what has since been fixed): win32k calls return
STATUS_INVALID_SYSTEM_SERVICE (user32 loads in lockdown mode; NT_WIN32K=1 routes them to the handler, which has
nothing yet); single-threaded; registry is a tiny read-only table; no Windows 11 baseline comparison tests yet.

## GUI: hosting LiberNT's real win32k.sys (in progress)
Build is now `gcc -O1 -g -w -static -no-pie -o ntlayer ntlayer.c` (static: libc and our asm sit in one contiguous
text segment, which is exempted from Syscall User Dispatch; only PE code is trapped, so the old ALLOW/BLOCK
toggling around C helpers is no longer needed).

`NT_WIN32K=1` enables it. On the first win32k syscall (id >= 0x1000, e.g. user32's NtUserProcessConnect) ntlayer
loads `win32k.sys` + `ftfd.dll` + `hidparse.sys` as PE modules (relocated, imports resolved), runs the real
DriverEntry, then the process and thread create callouts, and routes every win32k syscall through the real
service table (892 services) with the user-mode arguments. `ntk.inc` is the ntoskrnl shim: ~150 functions
(pool, events, sections via memfd so kernel/user views alias, a small object manager on top of our handle table,
Ps/Ke/Ex/Mm/Ob), data exports (object types, MmUserProbeAddress...), Rtl/Zw resolved from our own ntdll, and
named traps for anything unimplemented (`NT_LISTSTUBS=1` lists them; calls are logged and return 0).
Binary patches/emulation needed: the kernel alias of KUSER_SHARED_DATA (0xFFFFF780...) is rewritten to
0x7ffe0000 in the image; CR8/CR reads (inline KeGetCurrentIrql) are emulated in the fault handler.

Result so far: DriverEntry returns 0; user32 initializes against it (NtUserProcessConnect, NtGdiInit, class
registration all succeed); gui1.exe (tests/gui1.c, built with mingw) gets as far as CreateWindow, which fails with
"Thread is not attached to a desktop". `NT_W32K_SESSION=1` additionally runs NtUserInitialize (the winsrv step),
which starts the font engine and the WDDM bridge.

Remaining for a first visible window:
1. Session init like winsrv/winlogon: NtUserInitialize, create WinSta0 + Default desktop, attach threads.
2. Video: win32k's InitVideo needs HARDWARE\DEVICEMAP\VIDEO + a display miniport (`\Device\Video0`, IOCTL_VIDEO_*)
   for framebuf.dll, or an internal DDI driver; the framebuffer then gets presented through X11/Wayland.
3. Fonts: ObReferenceObjectByHandle on section handles (file-backed ksec) + font registry keys.
4. KeUserModeCallback <-> NtCallbackReturn (kernel->user callbacks; currently a logging stub).
5. Blocking waits (KeWaitFor*, GetMessage), timers and more than one thread.
6. Input: keyboard/mouse from the host into win32k's input queue.

### Video + desktop + threads (first window rendered)
`NT_WIN32K=1 NT_W32K_SESSION=1 NT_FBDUMP=out.raw ./ntlayer $PWD/sysroot 'C:\windows\system32\gui1.exe'` runs a mingw-built
Win32 GUI program against LiberNT's real win32k.sys, user32 and gdi32 on Linux; the framebuffer (1024x768 BGRA) is dumped on
exit/watchdog (see docs/first-window.png: classic frame, gradient caption, caption buttons).

How it fits together (ntk.inc):
- **Session start** happens after user32 has called NtUserInitializeClientPfnArrays (win32k needs hModClient): NtUserInitialize,
  RegisterLogonProcess (via user32), CSR API port registration (NtUserSetInformationThread class 10), NtUserCreateWindowStation
  ("WinSta0"), SetProcessWindowStation, NtUserCreateDesktop("Default"), SetThreadDesktop, SwitchDesktop. The kernel reports
  session 1 (win32k treats session 0 as non-display).
- **Video**: `\Device\Video0` miniport emulation (IOCTL_VIDEO_*) over a memfd framebuffer, registry device map, framebuf.dll
  loaded through NtSetSystemInformation(SystemLoadGdiDriverInformation).
- **Threads**: real pthreads under one baton (only the baton holder runs; handoff in KeWait*/KeDelay/ntk_yield). Each NT thread has
  its own TEB (ETHREAD pointer at TEB+0x188), alt signal stack and SUD enablement; the signal stub restores the running thread's
  FS/GS from globals swapped at handoff. CSRSS system threads (desktop thread, raw input thread) are started by the
  kernel->CSRSS LPC shim (UserpCreateSystemThreads) running user32!CreateSystemThreads on a new thread, as csrss does.
- **Kernel timers** (KeSetTimer + DPC) are polled at every scheduling point; **KeUserModeCallback** is a direct call into
  Peb->KernelCallbackTable with NtCallbackReturn implemented as a longjmp back to the waiting kernel frame.

### Fonts, text, exceptions (this round)
- **Text renders** (docs/window-with-text.png): file objects and file-backed sections now work for the font engine
  (ObReferenceObjectByHandle on file handles, MmCreateSection with a file), ftfd.dll/FreeType loads fonts from C:\Windows\Fonts.
- **Structured exception handling works** for user mode and for win32k: SIGSEGV/SIGFPE/SIGILL in PE code are turned into a
  KUSER_EXCEPTION_STACK frame (CONTEXT, ContextEx[4], EXCEPTION_RECORD, alignment, MACHINE_FRAME at +0x590) and delivered to
  ntdll's KiUserExceptionDispatcher; NtContinue restores XMM state; kernel modules register their .pdata with
  RtlAddFunctionTable; the TEB stack limits follow the alt stack while a syscall handler runs. tests/seh1.c (clang mingw)
  catches a null write, RaiseException and a divide by zero. (Note: clang only emits SEH scopes around calls.)
- Allocator fixes: kernel-pool Rtl string helpers (RtlCreateUnicodeString etc.) so ExFreePool matches; the dispatch selector is
  saved/restored per thread; real kernel locks (resources, push locks, fast mutexes) yield while contended.
- (superseded by item 14: the raw-input thread now runs; `NT_LEGACY_INPUT=1` brings back the parked-RIT mode.)

### Fills, intermittent crashes, determinism (2026-11-13, session 2)
Client-area fills, FillRect, PatBlt, opaque text, WM_ERASEBKGND and the caption icon now render (docs/gui1-client-fill.png,
docs/gui2-fill-matrix.png; tests/gui2.c draws one of each primitive). GUI runs are byte-identical over 5 runs (md5 of the framebuffer).
Root causes, in the order they were found (each one was invisible to the console regressions):
1. **NT PIDs/TIDs must be multiples of 4.** win32k stores `pid|1` as the GDI handle-table owner and gdi32's GdiValidateHandle compares
   `owner & ~1` with TEB.ClientId. With a Linux pid that happened to be odd every user-mode GDI call (SelectObject, GetCurrentObject,
   SetBkColor, GetPixel, GetObjectType) failed validation, so brushes stayed the default white brush and user32 could not load its
   cursors. That was the "intermittent" behaviour: odd pid = no fills, even pid = the cursor crash below. `NTID(x)` = Linux id * 4 now
   feeds TEB.ClientId, Ps*Id, NtQueryInformation* and RegisterLogonProcess.
2. **Kernel pool must live above MmUserProbeAddress.** win32k asserts (`NT_ASSERT(ptr > MmUserProbeAddress)`) that captured cursor
   data is kernel memory. The assert is an `int 0x2c` in a cold block; our trap handler resumed after it, which falls through the other
   cold blocks into the next function (-> NULL deref in IntSetCursorData). Pool is now a private arena at 0x7ff800000000
   (`kp_alloc`/`kp_free` in ntk.inc, size-class free lists), `MmUserProbeAddress` = 0x7ff7ffff0000, ntlayer re-execs itself with
   `personality(ADDR_COMPAT_LAYOUT)` (bottom-up mmap) so user allocations stay far below, and the NT main thread runs on its own
   16 MB stack in low memory (the Linux stack is at the top of the address space and failed probes).
3. `ExRaiseStatus`/`ExRaiseAccessViolation` used to `_exit(93)`. They are now stubs that tail-jump to ntdll's RtlRaiseStatus so probe
   failures reach win32k's SEH handlers (e.g. a bad pointer makes NtUser* fail with STATUS_ACCESS_VIOLATION instead of killing us).
   Unwinding into host C code zeroed the FS base (RtlRestoreContext does `mov fs, SegFs`); that one instruction is NOPed in ntdll.
4. **GDI batching.** gdi32 queues PatBlt/FillRect/ExtTextOut in TEB.GdiTebBatch (GdiBatchCount at TEB+0x1740). NT's system-call
   dispatcher flushes it through win32k's BatchFlushRoutine (W32CALLOUT_DATA+0x30) before the next GUI service; `ntk_syscall` does the
   same now. Before this, only unbatched calls (Rectangle, BitBlt, SetPixel) reached the framebuffer.
5. FAST_MUTEX.Owner is maintained (win32k asserts on it; this was the 15k-line `g_FreeTypeLock` assert spam).

Tooling added: `NT_BP="win32k.sys:<rva>:name,framebuf.dll:<rva>:name"` is an int3 function tracer (entry args, return rax;
`NT_BPDEREF=1` also dumps 24 qwords behind each pointer-looking argument). RVAs = `llvm-nm symbols/<mod>` address minus ImageBase
0x10000 (the nm addresses include the image base, the sysroot binaries use the same layout). `bp.sh`, `bp2.sh`, `bp3.sh`, `bp4.sh`
are ready-made trace scripts (fill path, cursor path, cursor data dump). Careful: the nm addresses of symbols/*.dll/.sys include the image base, so subtract 0x10000 (using them raw put every breakpoint in the wrong place). `tests/gui3.c` prints GDI validation state (PEB gdi table, handle entries,
GetCurrentObject/GetPixel results) to stderr via WriteFile and is the quickest way to tell "kernel drew nothing" from "user mode
never got that far".

6. **Desktop heap commit failure (`0xFFFFFFEA`, "No Menu!!" for heap errors) was a dispatch bug, not a heap bug.** The CR8/CR
   read emulation in the SEGV handler returned without re-arming Syscall User Dispatch (`sud_selector = BLOCK`), so the next NT
   `syscall` ran natively on Linux with an NT service number and returned -EINVAL. Any `<SEGV>` line right before an unexplained
   syscall failure is the tell. Every handler return path must leave the selector at BLOCK.
7. **The desktop wallpaper was painted but never reached scan-out.** framebuf.dll draws into a shadow surface and publishes it from
   win32k's periodic `SynchronizeDriver(GCAPS2_SYNCTIMER)` (run by the raw input thread on NT) and on GdiFlush. The host now calls
   it (`ntk_sync_driver`, win32k.sys RVA 0x113780) every 16 ms at scheduling points once the session is up, and 8x with
   SYNCFLUSH before every framebuffer dump. Any future presenter (X11/Wayland) must do the same flush before reading `ntk_fb`.
   `NT_FBINIT=1` fills the framebuffer with 0x90 instead of 0x40, which is how to tell "painted gray" from "never painted".
   docs/gui1-with-desktop.png is the current best result.

8. **Host window (X11/XWayland).** `gcc -O2 -o ntview ntview.c -lX11`, then run ntlayer with `NT_PRESENT=1`: ntlayer forks `./ntview`
   (looked up next to the ntlayer binary, or `NT_VIEWER=<dir>`) with the framebuffer memfd inherited; ntview maps it read-only and
   XPutImage's it at 60 Hz when it changes (the 16 ms `SynchronizeDriver` tick above keeps scan-out current). Closing the window
   terminates ntlayer; ntview dies with ntlayer (PDEATHSIG). docs/ntview-window.png is the window's content read back with XGetImage.
   Native Wayland (wl_shm) would be a drop-in replacement for ntview.c; the XWayland path works on this Wayland session today.

9. **Keyboard and mouse.** ntview forwards X11 motion/buttons/wheel/keys over a socketpair (16-byte `{type,a,b,c}` records; keys as PC
   scancodes = evdev keycode - 8 with the grey keys remapped, autorepeat release/press pairs collapsed). ntlayer reads them in
   `ntk_input_pump` (called from the scheduling-point tick, only on the app's "main" thread, because NtUserSendInput requires a thread on
   the interactive desktop) and injects them with the real `NtUserSendInput`, so win32k does all hit-testing, focus, WM_*MOUSE*/WM_KEYDOWN and
   TranslateMessage. This replaces the (still parked) raw-input thread for now. A keyboard layout is a prerequisite ("No keyboard layout!"
   otherwise): the registry table has `Keyboard Layouts\00000409` (Layout File = kbdus.dll) and the session setup calls
   NtUserLoadKeyboardLayoutEx(00000409) like winlogon would. Injected events carry LLMHF_INJECTED. `NT_INJECT_TEST=1` replays a fixed
   sequence (move, click, 'A', move) after 3 s with no X server, `NT_INPUTLOG=1` logs each injection; `tests/gui6.c` visualises them
   (docs/input-through-ntview.png was produced with synthetic XSendEvent events to the ntview window only).

10. **WM_TIMER / SetTimer work; gui*.exe now exit by themselves (rc=0).** Two separate bugs:
    - KUSER_SHARED_DATA's clocks never advanced (GetTickCount() was 0, so win32k's EngGetTickCount-based timers never expired). A host
      thread (`kusd_clock_thread` in ntlayer.c) now updates TickCount (15.625 ms units, matching TickCountMultiplier 0x0fa00000),
      InterruptTime and SystemTime every 4 ms.
    - win32k's MasterTimer KTIMER is serviced by the (parked) raw input thread. `ntk_master_timer` runs the RIT's handler
      (UserEnterShared/ProcessTimers/UserLeave, then the display sync) on the app thread when the KeSetTimer shim has signalled it.
      ProcessTimers also reads `pEThread->Tcb.Win32Thread` (ETHREAD+0x1c8) directly, so `PsSetThreadWin32Thread` now stores it there;
      before that, the first expiring window timer dereferenced NULL.
    tests/gui7.c counts WM_TIMER ticks of a 200 ms timer and prints them (5 ticks, ~203 ms apart, clean exit). `NT_TIMERLOG=1` logs KeSetTimer.

11. **Console and pipes.** `console.inc` implements the Wine/LiberNT ConDrv ioctl protocol (sdk/include/wine/condrv.h; kernelbase calls them through
    NtDeviceIoControlFile) on top of the host tty: a handle is a console handle iff its host fd is a tty (redirected stdio stays a plain file, like on
    Windows), and handle NULL / ProcessParameters->ConsoleHandle means the first tty. Supported: GET/SET_MODE (line/echo input toggles the tty's
    ICANON/ECHO, restored at exit), READ_CONSOLE(_CONTROL)/READ_FILE (UTF-8 -> UTF-16, CRLF), READ_INPUT (synthesised key-down records), GET/SET_INPUT_INFO
    (code page 65001), GET/SET_TITLE (OSC 0), BEEP, FLUSH, WRITE_CONSOLE/WRITE_FILE, GET/SET_OUTPUT_INFO (size from TIOCGWINSZ, cursor tracked from writes,
    attributes -> SGR, cursor visibility), FILL_OUTPUT (a full-screen fill is `cls` = ESC[2J). Verified on a pty with tests/ptyrun.py: `set /p`,
    `cls`, `color`, `title`, `mode con`, `pause`, `ver`. Not done: SCROLL, PEEK/GET_INPUT_COUNT accuracy, aliases/history, mouse/window input,
    screen-buffer reads (READ_OUTPUT), `mode con` keyboard-rate query (it asks a keyboard device).
    Pipes: NtCreateNamedPipeFile + opening `\Device\NamedPipe\<name>` map to host pipe()/socketpair() (CreatePipe works), so `a | b` pipelines run.
    Handle inheritance: NtCreateProcessEx children inherit handles flagged inheritable (OBJ_INHERIT / DuplicateHandle with inherit) by passing
    `NT_INHERIT=<handle>:<fd>,...` and keeping the host fds open across exec; handle numbers stay the same, so the child's parameter block (stdio handles
    written by the parent through NtWriteVirtualMemory) just works. An un-inheritable pipe end is closed in the child, so readers see EOF.

12. **"No Menu!!" and a whole class of silent kernel->user callback corruption.** `NtCallbackReturn` handed the kernel the *pointer* to the callee's
    result (a local in the abandoned user-stack frame) and then longjmp'ed back; the kernel read it only after running more code on that stack, so
    callbacks that return data (LoadMenu: the HMENU came back as a stray pool pointer) returned garbage. `ntk_cb_return` now copies the result into a
    per-depth buffer, like NT. Effects: GetSystemMenu works (7 items, tests/gui8.c), and the NT mouse cursor is now rendered into the framebuffer
    (it is drawn by win32k via DrvMovePointer/software cursor), so docs-style screenshots show the arrow at the pointer position.
    Note: gui1/gui7 framebuffer hashes changed because of that (arrow cursor and a working system menu); they are still deterministic.

13. **Windows 11 comparison tests (tests/w11/).** `w11_api.c` is a plain-Win32 test of the behaviour we implemented: class/window error codes
    (1410/1407), window geometry and visibility, WM_PAINT, SetTimer/KillTimer cadence, GDI on memory DCs (default brush, SelectObject return, SetBkColor,
    PatBlt/FillRect/BitBlt/Set/GetPixel, GetObjectType, deleted handles), SendMessage/PostMessage ordering, system menu, CreatePipe/ReadFile/WriteFile with
    ERROR_BROKEN_PIPE (109), tick/system clocks. Each check prints `CHECK <id> PASS|FAIL expect=<..> actual=<..>` so runs are compared per check:
    `tests/w11/run_ntlayer.sh` runs it under ntlayer (-> results/ntlayer.txt), `compare.py` diffs against `results/win11.txt` and classifies every check
    (both-pass / ntlayer-only-fail / win11-only-fail / both-fail = expectation bug / unverified). **A real Windows 11 baseline now exists** (tests/w11/results/win11.txt): Windows 11 IoT Enterprise LTSC 2024 (24H2), installed unattended in a
    QEMU/KVM VM (`vm/run-vm.sh`: OVMF, 8 GB, SATA, e1000e; Autounattend.xml and the exe on a virtual floppy; the guest writes results to COM1 ->
    vm/serial.txt). Account: local `tester`, member of Administrators, run from Win+R, i.e. a **non-elevated** administrator token. TPM/Secure Boot checks are bypassed
    in the answer file, the install is not activated. Per-check result of `compare.py`: **72 both-pass, 0 differences**. Re-running the reference:
    `NOISO=1 vm/run-vm.sh &` (boots the installed disk; vvfat snapshots the floppy at boot, so restart after rebuilding the exe), wait ~90 s for the desktop,
    then `vm/mon.py "sendkey meta_l-r"; vm/type.py 'A:\w11_api.exe \\.\COM1'; vm/mon.py "sendkey ret"`, and extract the `CHECK`/`SUMMARY` lines from
    vm/serial.txt (OVMF also logs to that serial port). Screenshots: `vm/mon.py "screendump x.ppm"`. vm/w11.qcow2 is ~10 GB; delete vm/ to reclaim the space.
    What the baseline taught us: (1) our first "GetObjectType of a deleted handle is 0" expectation was wrong on Windows: DeleteObject is batched in user
    mode, so right after the call the old type is still reported (varying per object, timing dependent). The test now calls GdiFlush() first and records the
    unflushed value as an `INFO` line only (Windows: 2, ntlayer: 0, not compared). (2) The "empty win11.txt" from the first attempt was a GUI-subsystem exe
    with `2> file`; the test is a console build that also writes its own results file.
    Current ntlayer result: 61/61 (stable over repeated runs). It found three real gaps, now fixed: (a) ReadFile on a pipe whose writers all closed
    returned success/0 bytes instead of ERROR_BROKEN_PIPE (STATUS_PIPE_BROKEN), and a write to a pipe with no reader would have killed us with SIGPIPE
    (now ignored; STATUS_PIPE_CLOSING); (b) WM_TIMER only fired while the app blocked in a kernel wait, never in a PeekMessage/Sleep loop: the host
    tick (timers, input injection, display sync) now also runs, rate-limited, on every win32k syscall; (c) one wrong expectation of ours
    (GetTickCount resolution is one ~15.6 ms tick, so Sleep(120) can read 105 ms).

14. **Real raw input thread + virtual class devices + Raw Input API (2026-11-14).** The parked RIT is gone: win32k's own `RawInputThreadMain` now runs
    (as a baton thread like the other CSRSS threads) and does what it does on NT: owns MasterTimer/ProcessTimers, display sync, and reads input *devices*.
    LiberNT's win32k already contains the full RawInput implementation (rawinput.c, input.c, hidinput.c); what was missing was the device side, now in
    `inputdev.inc`: `IoRegisterPlugPlayNotification` fails (win32k falls back to `\Device\KeyboardClass0` / `\Device\PointerClass0`), `NtOpenFile` on those
    names returns a handle whose FILE_OBJECT has a real `Event` (offset 0x98), `NtReadFile` keeps one asynchronous read pending per device
    (STATUS_PENDING, completed into the caller's buffer and iosb by `idev_poll` at every scheduling point, which also signals `FILE_OBJECT.Event`, the
    object the RIT waits on), `NtDeviceIoControlFile` answers KEYBOARD/MOUSE_QUERY_ATTRIBUTES (3 buttons, 101 keys), indicators, ignoring SET_*;
    `IoGetDeviceInterfaces` returns one keyboard and one mouse interface link so `GetRawInputDeviceList` sees them. Host events (ntview socket,
    `NT_INJECT_TEST`) become KEYBOARD_INPUT_DATA / MOUSE_INPUT_DATA records (type 4 = relative move, new). Input no longer goes through NtUserSendInput
    on the app thread; `NT_LEGACY_INPUT=1` restores the old injection path + parked RIT. The app thread now also hands the baton over every ~1 ms on win32k
    syscalls so the RIT runs even for PeekMessage loops. `ntview`: **Right Ctrl toggles relative mouse capture** (grab + hidden cursor + re-centre, sends
    type-4 deltas; `NT_MOUSE_CAPTURE=1` starts captured), which is what games using RawInput/relative mouse need.
    Tests: `tests/w11/rawin.c` (41 checks: RegisterRawInputDevices errors/flags/NOLEGACY/REMOVE, GetRegistered..., device list/info/name, WM_INPUT mouse
    relative delta + buttons + wheel, keyboard make/vkey/break, RAWINPUT sizes) driven with SendInput so it is self-contained on both systems;
    `tests/w11/run_rawin.sh` -> results/rawin_ntlayer.txt, `compare.py rawin` diffs against results/rawin_win11.txt. ntlayer-only
    `tests/rawin_hw.c` (run with `NT_INJECT_TEST=1`) proves the hardware path end to end: relative (5,-3) arrives as WM_INPUT lLastX/lLastY, click, key A,
    plus the legacy WM_MOUSEMOVE/WM_LBUTTONDOWN/WM_KEYDOWN. Result on ntlayer: 39/41; both failures are `RegisterRawInputDevices(count 0)` which win32k
    accepts (returns TRUE). **Windows 11 baseline recorded (results/rawin_win11.txt): 41/41; Windows fails a zero-device registration with ERROR_INVALID_PARAMETER (87), so the 2 ntlayer failures are a real LiberNT win32k difference** (NtUserRegisterRawInputDevices in rawinput.c lacks the check; LiberNT must not be modified from here, so it is reported, not fixed). compare.py rawin: 39 both-pass, 2 ntlayer-only-fail.
    Regressions after the change: hostname.exe, `hostname & dir`, seh1 (3x caught=1), w11_api 72/72 all still green. `rungui.sh <exe> [args]` runs a GUI test.

15. **Real application 1: Notepad (LiberNT's own `notepad.exe`), 2026-11-14.** It starts, paints (title, menu, status bar, caret), takes typed text,
    opens the Save As common dialog, and saves a file (`tests/notepad.sh` -> PASS, screenshot docs/notepad-saved.png). Getting there found six real gaps:
    (a) **kernel->user callbacks and the GDI batch.** win32k draws caption/menu text by calling back into user mode (`UserExtTextOutW` -> gdi32
    `ExtTextOutW`), which only *queues* the text in the TEB batch; the kernel then restores and deletes the font it selected, so the batch ran later
    with a dead font handle (`RealizeFontInit` NULL, `IntExtTextOutW` FALSE): title bars and menus were blank. NT flushes the batch before every system
    service of a GUI thread, `NtCallbackReturn` included; `ntk_gdi_flush()` now runs at the top of every win32k service and at NtCallbackReturn.
    (b) **A real registry (`registry.inc`, `mkreg.py`).** The old 8-entry table is replaced by an in-memory registry seeded from LiberNT's own hive INFs
    (hivesys/hivesft/hivecls/hivedef/hivesys_amd64 + comreg_code.inf: ~14,000 entries -> `sysroot/registry.db`, built by `mkreg.py`) with NT semantics:
    NtOpenKey(Ex)/CreateKey/QueryKey (Basic/Node/Full/Name)/EnumerateKey/EnumerateValueKey/QueryValueKey (Basic/Full/Partial, BUFFER_OVERFLOW vs
    BUFFER_TOO_SMALL)/SetValueKey/DeleteKey/DeleteValueKey, CurrentControlSet aliased to ControlSet001, NtQueryObject (basic + key name) for advapi's
    HKCR handling. Control Panel/Desktop defaults (colours, metrics) now come from the registry (title bar is the flat navy of hivedef.inf).
    Writes live in the process only. `NT_REG_SAVE=<file>` dumps everything created since start-up at exit; **`regsvr.sh dll...`** runs `regsvr32 /s`
    under ntlayer and stores the COM registrations in `sysroot/registry.d/regsvr.db` (loaded after registry.db): windows.storage, shell32,
    explorerframe, comdlg32, shdocvw, propsys (~950 entries; ShellFSFolder etc. are not in the INFs, DllRegisterServer writes them).
    (c) **`NtCreateFile` with FILE_DIRECTORY_FILE created a 0-byte regular file instead of a directory** (shell profile folders `C:\Users\Default\...`
    failed to be created -> desktop folder bind returned E_ACCESSDENIED -> the file dialog could not resolve paths). Fixed (mkdir).
    (d) `NtQueryObject` unimplemented; (e) the "too many unimplemented" guard (400) was far too low for real programs (now 20000 and `NT_UNIMPL=1`
    prints each unimplemented service the first time it is hit: NtQueryInformationProcess 0x34, NtOpenThreadTokenEx, NtDuplicateToken,
    NtQueryInformationToken class 1, semaphores, NtApphelpCacheControl, NtQueryDebugFilterState... all tolerated by Notepad but real gaps);
    (f) key injection for tests: `NT_INJECT_KEYS="23,12,..."` taps scancodes (hex, `+`/`-` hold/release, `w` wait 2 s) from 6 s on.
    Still visibly wrong in Notepad: the Save As dialog's folder list is empty and its controls look disabled (shell folder enumeration still fails:
    `CDesktopFolder EnumObjects for desktop fs folder failed`), no desktop wallpaper in the dumped frame, IME `HKL not found` errors.
    Not yet checked against Windows 11 (Notepad itself differs: this is LiberNT's Notepad, so only API behaviour can be compared).

16. **Real application 2: Notepad++ 8.9.9.1 portable, 2026-11-14.** Downloaded (with permission) from the official release into `apps/npp` (copied to `C:\npp` by
    mksysroot.py; third-party, not part of the repo's sources). `tests/npp.sh`: starts, shows the full UI (menus, rebar toolbar, tab bar, status bar, line
    numbers, current-line highlight), accepts typed text, opens the shell **Save As common dialog with the real shell namespace** (Desktop/My Documents/Network/
    This PC tree, folder listing) and saves `C:\nppout.txt` (PASS, docs/npp-saved.png, docs/npp-save-dialog.png). Findings, in the order they were hit:
    semaphores/mutants were missing (`NtCreateSemaphore` made WININET's DllMain fail -> loader abort); `NtSetInformationFile` was a no-op, so `fseek/ftell`
    saw 0-byte files ("Load langs.xml failed"); `NtFlushBuffersFile` missing (FlushFileBuffers -> "Incorrect function"); **`PsSetProcessWindowStation`/
    `PsGetProcessWin32WindowStation` were stubs and EPROCESS.Win32WindowStation (amd64 offset **0x2C8**, found by scanning win32k.sys for the
    `IoGetCurrentProcess()->field` loads; the 0x2B8 asserted in ndk/pstypes.h is the ARM64 layout) was never set, so **every SetWindowsHookEx failed with
    ERROR_INVALID_HANDLE** (Notepad++: "DockingManager::init : SetWindowsHookEx() function return null"); profile/shell folders did not exist (SHGetFolderPath
    fails for missing folders, programs then fall back to relative paths: mksysroot now creates `C:\Users\Default\...`, `Temp`, ProgramData) and the logon
    **environment block** (APPDATA, LOCALAPPDATA, USERPROFILE, TEMP, PATHEXT, ComSpec, ProgramFiles, ...) was missing (ntlayer.c now sets the usual set;
    COMPUTERNAME follows the host name); `%MODULE%` in `comreg_code.inf` is the section's DLL (mkreg.py substitutes it; before, COM in-proc servers pointed at
    the literal "%MODULE%"); the **FileSaveDialog/ShellFSFolder CLSIDs are written by DllRegisterServer, not by the INFs** -> `regsvr.sh windows.storage.dll shell32.dll
    explorerframe.dll comdlg32.dll shdocvw.dll propsys.dll` once after a fresh checkout (stores to sysroot/registry.d/regsvr.db; mksysroot.py does not touch it);
    `RtlSetCurrentDirectory_U` failed with ERROR_FILENAME_EXCED_RANGE because the CurrentDirectory buffer in the process parameters was exactly as long as the
    initial path (now MAX_PATH).
    **Notepad++ renders its editor through Direct2D/DirectWrite by default; with LiberNT's d2d1 -> wined3d -> OpenGL stack the Scintilla view stays blank (it
    validates its paint but nothing reaches the screen; see the NtGdiDdDDI* adapter enumeration in the trace).** `seed/c/.../Notepad++/config.xml`
    (`<GUIConfig name="MISC" writeTechnologyEngine="0">`) selects GDI, which paints correctly. The Direct3D path is the next heavy item (games need it too).
    `tests/nppplugin/wintree.c` is a tiny Notepad++ plugin that dumps the window tree (class, style, visibility, update rect, clip box, Scintilla technology)
    to `C:\wintree.txt`: that is how the blank view was diagnosed (drop `wintree.dll` into `apps/npp/plugins/wintree/`).
    More Win32 gaps found on the way and fixed with Windows 11 comparison tests (`tests/w11/fileops.c`, 62 checks): `NtCreateFile` with FILE_DIRECTORY_FILE
    made a regular file; CREATE_ALWAYS/OVERWRITE did not truncate and CREATE_NEW did not fail on an existing file; no copy-up (a write to a system file would
    have gone through the sysroot symlink into the LiberNT build tree, now the symlink is replaced by a copy first); `NtQueryAttributesFile`/`NtQueryFullAttributesFile`
    returned no times/sizes (GetFileAttributesEx gave garbage sizes), `FileAttributeTagInformation` (class 35) was answered as `FileNetworkOpenInformation`
    (-> DeleteFile/RemoveDirectory/MoveFile all failed with ERROR_BAD_LENGTH), rename (FileRenameInformation), FileEndOfFile, FileDisposition (delete now / on close),
    FilePosition were no-ops, OBJECT_PATH_NOT_FOUND vs OBJECT_NAME_NOT_FOUND (ERROR_PATH_NOT_FOUND 3 vs FILE_NOT_FOUND 2). `tests/w11/hooks.c` (hooks), `shellpaths.c`
    (shell folders + environment). `tests/w11/run_suite.sh <name>` runs any of them under ntlayer; `compare.py <name>` compares with `results/<name>_win11.txt`.
    Status vs the Windows 11 baseline for the new suites: see "Windows 11 baselines" below.


17. **Direct3D 11 / Direct2D / DirectWrite / OpenGL on a software renderer, 2026-11-14.** Notepad++ now renders through its *default* Direct2D/DirectWrite path
    (docs/npp-direct2d.png); the GDI config workaround of item 16 is gone. The whole 3D path runs in user mode on **Mesa LLVMpipe** (CPU rasteriser, GL 4.6) and needs
    these pieces, all verified by tests (`gl1` 14/14, `d3d11` 21/21, `d2d1` 26/26 on ntlayer):
    (a) **LiberNT's pinned LLVMpipe release payload** (`libernt-mesa-llvmpipe-26.2.2-1-amd64.zip`, SHA-256 verified against `submodules/mesa-llvmpipe-payload.cmake`, downloaded with
    permission to `apps/mesa_dl`, extracted to `apps/mesa_x`; `mksysroot.py` symlinks `mesa_llvmpipe.dll`/`vulkan_lvp.dll` into system32; `mkreg.py` registers the WGL ICD
    `OpenGLDrivers\MSOGL` -> mesa_llvmpipe.dll). Environment: `LP_NUM_THREADS=0` (llvmpipe renders on the calling thread), `MESA_GLTHREAD=false`, no shader cache.
    (b) **`dxgkrnl.inc`: a minimal dxgkrnl behind win32k's WDDM bridge.** win32k attaches to `\Device\DxgKrnl`, exchanges the interface table (version 8) over an IRP and then sends
    every D3DKMT request through the table's IRP-free `RxgkIntPfnDispatchKmtIoctl`; the shim now provides the device, a real-layout fake IRP (IoSetCompletionRoutine pokes it) and the
    dispatcher. One virtual software adapter (LUID {0x4e544c59,0}): enumerate/open (LUID, GDI name, HDC, device name)/close, QueryAdapterInfo (adapter type = render+display+
    software, driver description, segment sizes, driver version; "no D3D11 UMD" so wined3d/OpenGL is used), CreateDevice/DestroyDevice, SetVidPnSourceOwner; everything else
    STATUS_NOT_SUPPORTED (`NT_DXGLOG=1` logs the rest; `NT_NODXG=1` removes the device). LiberNT's real dxgkrnl.sys (115k lines) is not hosted.
    (c) Process/system information the allocators and wined3d read: `NtQuerySystemInformation` SystemBasicInformation was all zeros (page size/allocation granularity ->
    LLVM divided by zero), SystemPerformanceInformation/ProcessQuotaLimits/ProcessVmCounters for GlobalMemoryStatusEx.
    (d) **Virtual memory semantics**: MEM_RESERVE over an existing reservation now fails with STATUS_CONFLICTING_ADDRESSES (LLVM's JIT allocator retries elsewhere; before it got
    overlapping blocks and its code pages were later flipped read-only), MEM_COMMIT of mapped memory succeeds, NtProtectVirtualMemory is applied faithfully (PAGE_READONLY is
    read-only, PAGE_EXECUTE_READ is not writable), the reservation table holds 32768 ranges.
    (e) wined3d command stream thread: `HKCU\Software\Wine\Direct3D\csmt=0` (no in-process user threads yet, see open problems).
    (f) DirectWrite builds its system font set only if the Fonts key's **LastWriteTime** is newer than epoch 0 and enumerates `HKLM\...\CurrentVersion\Fonts` values:
    keys now report a LastWriteTime and `mkreg.py` writes the Fonts values (name from each font's name table, 59 fonts) to `registry.d/12-fonts.db`.
    Windows 11 baselines for gl1/d3d11/d2d1: see "Windows 11 baselines".

18. **In-process user threads (`threads.inc`), 2026-11-14.** `CreateThread` works. Every NT thread is a real pthread (own TEB, NT stack from kernel32, signal alt stack, SUD enabled per
    thread), but all of them run under the single **baton** that already serialised the win32k kernel threads: exactly one thread executes NT code at a time and the baton changes hands in
    blocking waits, delays, yields and on a ~2 ms time slice checked at every syscall (`ut_preempt`), so threads are concurrent but never parallel and ntlayer's shared tables need no
    locks. A thread that spins on memory without ever making a syscall still starves the others. Implemented: `NtCreateThread` (TEB created in the creator, kernel32 reads
    TebBaseAddress and writes the activation-context stack pointer into it) and `NtCreateThreadEx`, `NtTerminateThread` (NULL / -2 = self; the last thread exits the process; `ThreadAmILastThread`
    answers properly: the old code left the output buffer untouched, so every ExitThread ended the process), Suspend/Resume/Open/QueryInformationThread, `NtAlertThreadByThreadId` /
    `NtWaitForAlertByThreadId` (SRW locks, condition variables), **keyed events** (contended critical sections), real blocking `NtWaitForSingleObject/MultipleObjects` for events, semaphores,
    **mutants with owners and recursion** (ERROR_NOT_OWNER 288) and thread handles, `NtDelayExecution`/`NtYieldExecution` that hand the baton on. A thread's first win32k call runs the
    win32k thread callout and attaches it to the session desktop (`NtUserSetThreadDesktop`), otherwise user32 dereferences a NULL `ClientInfo.pDeskInfo`. Fixes needed on the way:
    `PEB.CriticalSectionTimeout` (offset 0xC0) was 0, so every contended critical section timed out immediately; `NtQueryDebugFilterState` is answered (it was called thousands of
    times and the "too many unimplemented" guard, now 5,000,000, killed Notepad++); mksysroot no longer copies the 47 MB Mesa payload into C:\ (it lives in `payloads/`).
    `tests/w11/threads.c` (40 checks: create/join/exit codes, ids, events, mutex ownership, semaphores, 4 threads x 2000 critical-section increments, TLS, SRW + condition variable,
    16 threads x 1000 interlocked increments, wait-any/all, suspended start, Sleep ordering) passes 40/40 on ntlayer. **The two single-thread workarounds are gone**: wined3d runs with its
    multithreaded command stream (csmt default) and llvmpipe with its default thread count; gl1 14/14, d3d11 21/21, d2d1 26/26, Notepad++ (54 threads at start-up) all still pass.
    Notepad++'s file-save test needs more wall-clock slack now (`tests/npp.sh` waits longer).

19. **Real application 3: OpenTTD 15.3, a real game (2026-11-14).** Official Windows build + OpenGFX 8.0 (downloaded with permission from cdn.openttd.org into `apps/openttd`, copied to
    `C:\openttd\...` by mksysroot). `tests/ottd.sh`: boots to the title screen (docs/openttd-title.png), accepts mouse clicks injected through the new raw-input devices, opens the World
    Generation dialog, generates a 256x256 map (a worker thread) and runs the game: toolbar, towns, terrain, the date advancing from 1 Jan 1950, money counting (docs/openttd-running.png).
    **No ntlayer changes were needed beyond what items 14-18 added**; the only thing missing in the harness was mouse clicks in `NT_INJECT_KEYS` (`M<x>:<y>` move, `L`/`R` click).
    OpenTTD tries its OpenGL video driver first and reports "no compatible GPU found. Hardware acceleration disabled" (it rejects the llvmpipe renderer) and falls back to its software
    blitter through GDI, as it would on a machine without a GPU. Direct3D 9 (what most older games use) is covered by `tests/w11/d3d9.c` (26 checks: adapter caps, device, clear,
    readback, fixed-function draw, Present, texture, vertex buffer, pixel shader 2.0): 26/26 on ntlayer.
    Sound: virtual wdmaud device (audiodev.inc) behind mmdevapi; waveOut verified (tests/audwave), DirectSound/WASAPI untested. Output via pw-cat/aplay; `NT_AUDIO_WAV=<file>` captures to WAV, `NT_AUDIO=none` disables, `NT_AUDIO_TRACE=1` traces. Unverified: networking (WS2_32), game speed (CPU-only renderer, cooperative threads).

### Windows 11 baselines (recorded 2026-11-14, same VM as above)
`compare.py <suite>`: **fileops 62/62 both-pass, shellpaths 54/54 both-pass (1 unverified line), hooks 15 both-pass + 2 ntlayer-only-fail + 2 expectation bugs** (Windows: null proc -> 1427
ERROR_INVALID_HOOK_FILTER... i.e. 1427, bad hook id -> 1426; the test now expects those). The 2 real differences: `SetWindowsHookEx(WH_MOUSE, proc, NULL, 0)` (global hook
without a module) fails on Windows with ERROR_HOOK_NEEDS_HMOD (1428) but succeeds in LiberNT's win32k (NtUserSetWindowsHookEx lacks the check; LiberNT is read-only here, reported).
Rawin: 39/41 as above. **gl1 14/14, d3d11 21/21, d2d1 26/26, threads 40/40, d3d9 26/26: all both-pass, 0 differences** (Windows 11 VM: Basic Render Driver/WARP; ntlayer: LLVMpipe).

Open problems (updated):
0. Threads are cooperative (one runs at a time, 2 ms slices at syscalls): no parallel speed-up, and a thread spinning without syscalls starves the rest; thread suspension/termination of a *running* thread is only honoured at its next syscall.
1. tests/w11 covers only what was built so far (72 checks, all matching Windows 11); the parity rule asks for a test per feature, so each future fix should
   extend w11_api.c and re-run both sides.
2. Input gaps: no HID gamepad/joystick devices (only the virtual keyboard and mouse), relative-mouse capture untested with a real X server (the wire path is tested), no clipboard/IME; rawin results for Windows 11 still to be recorded (see item 14).
3. Registry is a small read-only table; ConDrv gaps listed above.
4. Any NT_ASSERT that fails falls through its cold block; treat it as an environment bug.
