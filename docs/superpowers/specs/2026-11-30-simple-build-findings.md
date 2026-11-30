# Findings: NekoNT on the prebuilt LiberNT image

Date: 2026-11-30. Host: Ubuntu 26.04.1, kernel 7.0.0-43. Image: release `nt10.0-043-2555-g8e478a22a1e` (Oct 14).

## Smoke test

`sysroot` made with `mksysroot.py --image`; `ntlayer` compiled from `f4f0260`. Command:
`NT_QUIET=1 timeout 60 ntlayer <sysroot> 'C:\windows\<dir>\cmd.exe' /c ver`

| `<dir>` | Exit | Output |
|---|---|---|
| `system32` | 0 | `Microsoft Windows [Version 10.0.19045.1]` |
| `SysWOW64` | 98 | Access violation in `msvcrt.dll` during `DLL_PROCESS_ATTACH`; `c0000142` |

No window or GPU test has been run.

## Cause of the 32-bit failure

1. The fault is in `msvcrt.dll!_env_init+0x4f`, reading through the pointer returned by `GetEnvironmentStrings`.
2. `ntlayer` leaves the 32-bit parameters' `Environment` and `EnvironmentSize` unset and expects `wow64.dll` to fill them.
3. In the release's source, `init_reactos_wow64_environment` (`dll/win32/wow64/process.c`) returns at once when
   `params32->Environment` is 0. It only edits an environment that is already there.
4. At `ec233ba` the same function clears both fields and builds the environment from the 64-bit one. Upstream commit
   `25b26debdda` (2026-11-12, "Give a 32-bit process the environment it inherits") is the latest to touch that file
   before `ec233ba`.

So NekoNT depends on LiberNT behavior newer than the pinned release.

## Experiment (not committed)

A scratch copy of `ntlayer.c` set both fields from the 64-bit environment before the 32-bit loader started
(the size is at +0x3f0 in the 64-bit parameters; the 32-bit fields are at +0x48 and +0x290).

| Command | Exit | Output |
|---|---|---|
| `SysWOW64\cmd.exe /c ver` | 0 | version line |
| `SysWOW64\cmd.exe /c set PROCESSOR_ARCH` | 0 | `PROCESSOR_ARCHITECTURE=x86`, `PROCESSOR_ARCHITEW6432=AMD64` |
| `system32\cmd.exe /c ver` | 0 | version line |
| `system32\cmd.exe /c set PROCESSOR_ARCH` | 0 | `PROCESSOR_ARCHITECTURE=AMD64` |

From the newer source, the newer `wow64.dll` discards these fields and rebuilds them, so the change should be
harmless with it. That has not been run.

## Fix and rerun

The owner approved the fix. `ntlayer.c` now fills both fields. `tests/wow64_env_run.sh <ntlayer> <sysroot>` covers
32-bit programs run directly and started by 64-bit and 32-bit parents. Before the fix its four 32-bit checks failed;
after it all five pass, and both `cmd /c ver` runs of the smoke test exit 0. The gate is passed.

There may be other places where NekoNT depends on LiberNT changes newer than Oct 14; the console tests cannot show that.

## Task 4: windows

**Audit against the release's source: the six names and the `framebuf` layout match.** `SynchronizeDriver(FLONG)`,
`UserEnterShared`, `UserEnterExclusive` and `UserLeave` are `VOID FASTCALL` (the last three take nothing);
`BOOL FASTCALL ProcessTimers(BOOL)`; `MasterTimer` is a `PKTIMER`. Every `PD_*` offset matches `framebuf.h`, as does
the 0x140 allocation size (computed from the structure).

**A second dependency on newer LiberNT.** With the name lookup in place, `notepad.exe` crashed during start-up in
`win32k.sys!IntFixWindowCoordinates+0x96`. The release's `window.c:1928` reads
`PsGetCurrentProcess()->Peb->ProcessParameters`; the compiled code takes `Peb` from +0x2e0 of the process record.
NekoNT's stand-in record leaves that field empty. The function at `ec233ba` no longer has that line.

This is a layout assumption outside the audit's list, so the plan's rule applies: stop before changing behavior.

**Experiment (not committed):** a scratch copy of `ntk.inc` also stored the PEB address at +0x2e0. `notepad.exe` then ran
until the 40 s time limit. Screen dumps (no host window) show its window, and scripted key presses typed `hello`.
No real Wayland window, 32-bit window or GPU program has been run.

**Tamper check on the repository build:** after appending one byte to `win32k.sys`, `ntlayer` refused to load it,
naming the file and `mksysroot.py`. The file was restored.

## Task 4: fix and rerun

The owner approved the fix. `ntk.inc` stores the PEB address at +0x2e0 of its process record. `tests/gui_smoke_run.sh`
failed with the crash above before the fix; after it, 64-bit and 32-bit `notepad.exe` both draw a window and take
scripted typing on NekoNT's virtual screen. **A real Wayland window has not been confirmed by a person.**

**Pin-move checklist:** recheck the +0x2e0 `EPROCESS.Peb` offset, the `PD_*` offsets and the six function declarations.

## Task 7: GPU drivers with MinGW

i686 MinGW-w64 (GCC 13) builds the 32-bit driver. Its two exports match the 64-bit driver's, undecorated, and its imports
are all in `SysWOW64`. The nine cast warnings are on the driver's own surface and swapchain pointers held in 64-bit
handles. Two further problems in built trees were found and fixed:

1. Only `mkreg.py` wrote the registry entries for NekoNT's driver, so a built tree had none. `mksysroot.py` now writes them.
2. The image's hive lists its software driver, and LiberNT's `vulkan-1` uses the first driver that negotiates. So
   `ntlayer` now moves the other entries behind NekoNT's, in memory.

On Intel Iris Xe with `NT_GPU=1`, `vkfill` and `vkpresent` pass 64- and 32-bit (`vkpresent` checks window pixels,
before and after a resize; no host window). With `NT_GPU` unset the 64-bit tests use the image's software driver. The
32-bit tests then find no driver, because the image has no 32-bit software driver. `d3d12.exe` was not built (no
MinGW g++). The `--direct` variant builds but was not run.

## Task 9: acceptance

Fresh clone, in a folder with a space in its path, real MinGW compilers.

| Spec check | Result |
|---|---|
| 1. Missing packages are all named | Pass (`tests/build_sh_test.sh`; the real run named exactly the two missing compilers) |
| 2. Build finishes; second run does not download | Pass |
| 3. `cmd /c ver`, window with input, 32-bit program, Vulkan 64 and 32 | Pass on NekoNT's virtual screen. No person has checked a real Wayland window |
| 4. `tests/w11` against its baseline | **67 pass, 5 fail** (below). No `results/win11.txt` in the repository, so no per-check comparison; the development log records all 72 matching Windows 11 |
| 5. Corrupted download; removed required file | Both stop the build |
| 6. `package-release.sh` | Pass, with the fix for the host-file leak |

`--manager` and `--direct` build. `run_ntlayer.sh` saves no results file when a check fails, because the test program's
exit status stops its `&&` chain; the results were read from `sysroot/c/w11_out.txt`.

### Overlapped windows were misplaced (fixed, see the last section)

Failing: `user.GetWindowRect.left/top/width/height` and `user.GetClientRect.smaller_than_window`. A window asked for at
50,60 300x200 is created at 0,0 658x498 and `GetSystemMetrics` reports a 640x480 screen, with `NT_SCREEN=1024x768`.
`SetWindowPos` afterwards and `WS_POPUP` windows work.

Probable cause, **not proven**: the release's `win32k` resets such a window to 0,0 800x600 when no monitor is attached
(`IntFixWindowCoordinates`), and during start-up `EngpPnPTargetRelationRequest` fails (0xc000009a) because NekoNT lacks
`IoBuildSynchronousFsdRequest`. No change was made.

## Branch review

One independent review of `b3ee798..a6e78e1` (a first attempt on another model stopped on a usage limit with no result).
No critical findings. Fixed afterwards, each with a test that failed first except the README line:

- The stale `win32k.syms` message only offered remaking the tree. It now offers rewriting that file first.
- `--fresh-sysroot` kept `registry.journal`. It is now set aside under a dated name.
- Releases copied the developer's used `sysroot/c`. `package-release.sh` now makes a fresh tree from the image. The
  resulting tarball, unpacked, ran `cmd` and both `notepad` windows.
- README now says 32-bit Vulkan programs need the GPU bridge.

Not a problem on checking: the app manager's QML modules are dependencies of `qt6-declarative-dev`.

Deferred minor points: image-mode links are copied as links; `7z -snld` is unexplained; `win32k.syms` addresses are not
checked against the image size; the +0x2e0 offset is applied to any `win32k.sys`; `reg_vk_bridge_first` reorders only the
64-bit key and has small fixed limits; `run.sh`, `rungui.sh` and the `tests/w11` runners break in paths with spaces;
`tests/ottd.sh` keeps a machine path; disk space is checked only before unpacking; an interrupted first build asks for
`--fresh-sysroot` with its data-loss warning; publishing the overlay will force `--fresh-sysroot`; `mksysroot.py` runs
without `python3 -I`.

## Window placement: cause and fix

**The probable cause recorded above was wrong.** The failing `EngpPnPTargetRelationRequest` is harmless here: its caller
ignores the result. Breakpoints on `win32k` showed the real order. It sets up the display on demand
(`co_IntGraphicsCheck`), during the first window's creation but after `IntFixWindowCoordinates` has placed that window.
No monitor is attached yet, so the window goes to 0,0 800x600. Screen metrics read 640x480 until then. Creating a
throwaway popup first made the next window land correctly, which confirmed it.

Fix: after session start, `ntlayer` calls `co_IntGraphicsCheck(TRUE)` by name (a seventh entry in `win32k.syms`; its
declaration, `BOOL FASTCALL`, was checked at the pinned commit). Because every `win32k` process now publishes a desktop,
the viewer is started only after the program itself asks for a window or a DC. `build.sh` rewrites a kept tree's
`win32k.syms` when `win32k.sys` is unchanged.

`tests/winpos_run.sh` (64- and 32-bit placement and metrics, viewer started only for a drawing program) failed before
the fix. `w11_api` now passes **72 of 72**. No person has checked a real Wayland window.

## Task 8: the patched DLL archive

Downloads (owner approved): LiberNT's source archive for the pinned commit (it records that commit id; SHA-256
`6fc5ea3e1bd7a3cab0537d803201ccd6dd492a831c6a46d7b423ef2dba337f04`) and `llvm-20261015-ubuntu-22.04-x86_64.tar.xz`
(matches its published SHA-256). LiberNT's toolchain installer was not run. Configure and build ran with networking
blocked (`unshare --net`) and a private `HOME`.

**Two faults in applying the patches, both reporting success:**

1. From a folder inside another git repository, `git apply` skipped every file. `apply.sh` now stops git at the
   folder's parent.
2. `git apply` moved one of 0007's three changes into `CM_Get_Device_Interface_Alias_ExW`, which has the same lines
   (the build failed there). `apply.sh` now refuses any change that does not fit at its stated lines, and checks all
   patches before applying any. 0003, 0004, 0006 and 0007 are rebased; every change was checked to be in its intended
   function. **The earlier "all seven apply" results did not show that.**

`tools/build-libernt-overlay.sh` then made `nekont-libernt-overlay-8e478a2.zip` (3.3 MB, 13 DLLs, SHA-256
`6fc0f1d41c72f99e54dd451b5a5f939b5375f40970bd20a756993074a3316ef9`; a rebuild may not give the same bytes). Each DLL has the
CPU type, export names and imported DLLs of the image's own. In a test clone with a `file://` lock, the tree held all 13,
and the host tests, window, placement, 32-bit and Vulkan tests passed, with `w11_api` 72 of 72.
**No patched behavior has been tested.** The archive is not published; `OVERLAY_URL` is still empty.

## Open: no networking in built trees

`socket(AF_INET, SOCK_STREAM, IPPROTO_TCP)` fails with 10022, 64- and 32-bit, with stock and patched DLLs. `msafd.dll` is
never loaded; `ws2_32` finds no entry under `WinSock2\Parameters\Protocol_Catalog9\Catalog_Entries`. In LiberNT's source
those entries come from `media/inf/nettcpip.inf`, which the old setup loaded with `mkreg.py`; `mksysroot.py` does not.
The image has `Windows/inf/nettcpip.inf`. **Not proven:** that loading it fixes sockets. No earlier test opened one, so
neither the acceptance run nor the review caught this. Other entries `mkreg.py` supplied have not been compared either.

## Networking: sockets fixed, name lookup still broken

**Sockets**, two causes, both fixed (owner approved):

1. No Winsock providers (above). Confirmed by loading the image's `nettcpip.inf` entries into a scratch tree: `socket()`
   then worked. In image mode `mksysroot.py` now writes them to `registry.db`, which fills only what the hives lack, as
   `mkreg.py` did. The INF parser moved to `tools/infreg.py`; `mkreg.py`'s output is unchanged (byte-identical on the
   pinned source's INFs). A tree used before this has an empty provider list that `ws2_32` saved in `registry.journal`,
   so `build.sh` now treats older trees as stale; `--fresh-sysroot` sets the journal aside.
2. `bind()` then failed. The release's `tdilib` asks `\Device\Tcp` for a size with no buffer and fails on any error
   status; LiberNT's `tcpip.sys` returns success with the size (`info.c`, `InfoCopyOut`); `ntlayer` returned
   `STATUS_BUFFER_OVERFLOW`. It now answers as the driver does. The newer client accepts either (read, not run).

`tests/net_run.sh` (loopback only), 64- and 32-bit: TCP, `bind`/`listen`, UDP and the TCP table pass.
With `--patched` it also checks patch 0002: **wrong with the image's `msafd` (1.0.0.127 port 24580), correct with the
patched one.** It is the only patched behavior tested so far.

**Open: name lookup.** `tests/net_run.sh` fails at `resolve-localhost`; `github.com` and the host's own name fail too
(11001), numeric addresses work. The release's `DnsQuery_W` only calls `R_ResolverQuery` (the DNS Client service). At
`ec233ba`, `DnsQuery_W` falls back to a direct query when that service is unavailable, which `ntlayer.c` relies on (see
its networking comment). Not established: the upstream commit that added the fallback, and whether the fallback alone
resolves `localhost`.

## Name lookup: fixed with the patched DLLs

Owner approved an eighth patch. Two causes:

1. The release's `DnsQuery_W` only asks the DNS Client service (the call returns 1722, `RPC_S_SERVER_UNAVAILABLE`).
   Patch 0008 falls back to the file's own `Query_Main` and answers `localhost` itself. A DLL change.
2. Even then no query was sent: `getprotobyname("udp")`, which the resolver library needs, failed, because
   `Tcpip\Parameters\DatabasePath` was missing and the pinned `ws2_32` then builds the path from uninitialised memory.
   It is in the image's `nettcpip.inf` section `[tcpip_AddReg]`, under `HKR`. `mksysroot.py` now enters that section.
   No DLL change; with the stock DLLs protocol and service names now work too.

The archive now holds 15 DLLs (SHA-256 `1cf89215a7d5d5744d5db6cc9eee1e5249316b4b3c9bd5c56bfc477e4145b0d1`; both `dnsapi` copies export the same names as the image's).
With it, `tests/net_run.sh --patched` passes 64- and 32-bit, including `tests/dns_run.sh` (private network, stand-in DNS
server, which was never asked for `localhost`). One real lookup of `github.com` returned an address. The other tests
passed with the archive, `w11_api` 72 of 72. With the stock DLLs the socket tests pass and name lookup still fails.
Still untested: patched behavior of 0001 and 0003 to 0007. The archive is not published.

## Release preparation (nothing published)

Audit of the archive before sharing it: no build-machine paths in the DLLs. Fixed: `SOURCE.txt` named the wrong NekoNT
commit, no license texts, no build scripts or change date. The final archive (NekoNT `1a1594d`) is
`nekont-libernt-overlay-8e478a2.zip`, SHA-256 `67156915281b5b18f7083b94aec295f0d24e7bb7f6b59e7455f070eb7151ef40`; its 15
DLLs are byte-identical to the tested ones and its scripts to that commit. The build folder differs from a fresh copy of
the pinned source only by the eight patches (and `configure.sh`'s `.rosconfig` folder). Release files and notes are in
`.cache/libernt-release/` (not in git). `OVERLAY_URL` is still empty.

## Published

The owner approved publishing. Pre-release `libernt-overlay-8e478a2-1` on `m0nnnna/NekoNT` (2026-11-30), not marked
latest, holds the DLL archive, the LiberNT source archive and `SHA256SUMS`; its tag is on `main` (`b3ee798`). All three
were downloaded again from their public links without signing in and match their checksums. The branch is not pushed.
`OVERLAY_URL` is still empty: connecting `build.sh` to the release is a separate change.

## build.sh uses the published DLLs

`third_party/libernt.lock` names the pre-release. A fresh clone of `b56428a` ran `./build.sh` with no cache and no GitHub
token: it downloaded both files, which match their checksums. Host tests pass with networking blocked (their copies of
the lock file name no real archive).

The machine went down during the test run on that clone. Afterwards the repository passed `git fsck`, the release files
matched their checksums, and the clone was rebuilt with `--fresh-sysroot` (4 CPU cores, low priority). On it: network
tests with `--patched`, 32-bit environment, window, placement and viewer tests, Vulkan bridge and `vkpresent` 64- and
32-bit on Intel Iris Xe, one real lookup of `github.com`, and `package-release.sh` (patched `dnsapi` inside, no drive
links, journal or test programs) all passed.

**Intermittent:** the first `w11_api` run after that rebuild failed `user.WM_TIMER.count_at_100ms_in_550ms` (0 ticks,
3 to 5 expected). It passed in 33 further runs: 8 on 4 cores, 10 on one core, 10 unrestricted and 5 more with the
registry journal set aside. Cause unknown; nothing was changed.

## Commit IDs

Before the branch was first pushed, its commits' author and committer were changed, at the owner's choice, to the
address `main` uses. Files, dates and messages are unchanged, but the commit IDs differ, so IDs written above are the
old ones. The published DLL archive's `SOURCE.txt` names NekoNT commit `1a1594d`; that commit is now `bc4819a`. The
archive carries its own patches and build scripts.

## Fresh clone from GitHub, and a real window

`simple-build` at `280f9e3`, cloned from GitHub without signing in, on the development machine (required packages already
installed, so setting up a new computer was not tested). `./build.sh` finished in 59 s, both downloads included, and left
`git status` clean. The README's console command, the 32-bit environment and `tests/net_run.sh --patched` passed.

**Real Wayland window:** `notepad.exe` was opened on the desktop with `NT_PRESENT=1`. The owner confirmed that the window
appeared and accepted typing. This replaces the earlier notes that no person had checked a real window. The mouse, menus,
moving, resizing and closing were not confirmed one by one, and no 32-bit program, GPU program or app-manager window has
been checked by a person.

**Open: `ping.exe` fails silently** (exit 1, no output), with `localhost` and with `127.0.0.1`, so name lookup is not
needed to trigger it. `tests/net_run.sh` does not exercise it. Cause not investigated.

## Second independent review

Covered `39f7a28..b44bebf`, the work the first review had not seen. No critical findings; verdict "with fixes". Both
important findings were confirmed here.

**1. Packages carried the patched DLLs without LiberNT's license texts or source notice. Fixed.**
`package-release.sh` now puts the license texts, `SOURCE.txt`, the patches and build scripts under `licenses/libernt/`,
writes `licenses/NOTICE.txt`, stops if the DLL archive lacks them, and tells the maintainer to offer LiberNT's source
beside the package. `tests/package_release_test.sh` covers this (failed first, then passed), and a package made from the
real archive held the files. The terms of the other payloads (DXVK, vkd3d-proton, VC++ runtime, Mesa) were not looked at.

**2. Every process that loads `user32` now sets up and paints the display. Kept for now (owner's decision, 2026-11-30);
reducing the memory would be a separate change with its own window tests.**
Resident memory of a 64-bit `user32` program that creates no window, three runs each, virtual screen. "Before" is the
source just before "ntk: set up the display before the program's first window".

| Screen | Before | Now |
|---|---|---|
| 1920x1080 | 28 MB | 53 MB |
| 2560x1440 | 28 MB | 72 MB |
| 3840x2160 | 28 MB | 125 MB |

- At 2560x1440 the difference is three separate screen-sized buffers (`ntfb` and two `ntsec` sections), 14.4 MB each,
  confirmed by proportional set size. Start-up to ready took 0.08-0.10 s, against 0.06-0.08 s before.
- The change bought a real fix: before it, such a program was told the screen was 640 wide (2560 now), and the first
  window was not placed where asked.
- The buffers are not blank. Each holds the painted desktop: colour `0x101010` and 3117 other pixels in a 177x42 corner
  area (upside down in one buffer). Returning their pages after setup would erase that, so NekoNT would have to repaint
  when the program first draws.
- In a throwaway build at 2560x1440, returning the three buffers gave 29.5 MB in two runs and 43.6 MB in a third, so
  something can paint one again. **Window behavior with this is not tested.** Test runs that picked the buffers by size
  and position were invalid: they also erased win32k's own memory pools, and at the tests' 1024x768 screen the choice
  matched different mappings.

**Smaller points from this review, not fixed:**
- The `\Device\Tcp` size query in `ntlayer.c` copies a cut-off result while reporting the size needed; LiberNT's driver
  copies nothing. A comment there about retrying is out of date.
- DNS error codes differ from Windows: an unknown name returns 2, a non-address query 1722, and `DnsQuery_A` for the
  IPv6 address of `localhost` reports out of memory.
- The DLL build script does not require a clean source tree.
- Existing app-manager prefixes get no updates, and the `win32k.syms` error names tools that releases do not include.
- Test cleanup is incomplete in places, and the viewer-start rule is tested 64-bit only.

## Section leak (branch `fix-win32k-section-leak`)

**Found while looking at the display memory above, and fixed.** `ntlayer`'s `win32k` never gave back section memory:
`MmUnmapViewOfSection`, `MmUnmapViewInSessionSpace` and `MmUnmapViewInSystemSpace` did nothing, and dropping the last
reference to a section freed nothing. This dates from the first import (`b0a11d0`), so `main` has it. `win32k` makes a
section for every large bitmap, including the temporary one it paints the desktop into. At 1920x1080, each 1000x1000
compatible bitmap made and deleted kept 3.8 MB, and each desktop repaint 7.9 MB, plus an open file each time.
`CreateDIBSection` did not leak.

Now sections count their references and views are unmapped. That temporary desktop bitmap was also the third
screen-sized buffer above. Idle `user32` program with no window, final build, three runs each:

| Screen | Before the fix | After |
|---|---|---|
| 1920x1080 | 53 MB | 45 MB |
| 2560x1440 | 72 MB | 58 MB |
| 3840x2160 | 125 MB | 93 MB |

It was 28 MB before the display change. The two buffers left are the screen and the display driver's shadow of it.
Giving those back (for example with a black desktop, so that they hold only zeros) is not done or tested.

**Tested**, in a tree built on this branch, on NekoNT's virtual screen: `tests/gdi_leak_run.sh` (new; failed first,
64- and 32-bit: 60 more mappings and about 200 MB after 30 more rounds; passes now), 32-bit environment, window and
viewer tests, typing, display mode switch 64- and 32-bit, Vulkan bridge, `vkpresent` 64- and 32-bit on Intel Iris Xe
(same log as the old build when both have the same `ntgpu`), network (`netloop` 64- and 32-bit), `w11_api` 72 of 72 in
five runs, `tests/w11/threads` 40 of 40 in three runs. **Not tested:** a real desktop window, long sessions, DXVK or
vkd3d-proton games, the app manager. Code that used a view after unmapping it worked by accident before and would now
fault. The change has had no independent review.

**Separate, found here: each new thread kept about 0.19 MB** after it exited, even one that did nothing. Fixed on
branch `fix-thread-exit-leak`, below.

## Thread exit (branch `fix-thread-exit-leak`)

Exited threads now give back their memory. A review of the first version found two uses of freed thread records
(`ETHREAD`), both fixed: `win32k` drops its reference to a thread after the thread has gone, and a terminated thread got
no `win32k` exit callout, so its windows stayed and messages to them read its record. Records are now reference
counted, and terminated threads get the callout.

**Retested** on NekoNT's virtual screen, 64- and 32-bit, with freed records made inaccessible: separate stress programs
(not in the repository) ended threads normally, in crowds, and by force while sending, receiving, running a window
procedure, holding the clipboard, capture, timers and a hook, and at random moments while making windows. No access to a
freed record, and every record was freed. A copy with thread counting removed was caught. A real window, games and long
sessions are **not tested**. From 20 to 950 threads, actual memory grew about 3 MB.

- `tests/thread_leak_run.sh` allowed 64 MB more reserved address space. One more of glibc's 64 MB heap areas appears at
  no fixed thread count (it did not repeat up to 950 threads), which failed 2 of 6 cases. It now allows 72 MB: it still
  fails all four leak cases without the fix, and both 32-bit ones when only 32-bit thread stacks are left reserved.
- `tests/thread_gone_run.sh` fails without the cleanup of terminated threads. With thread counting removed, only its
  32-bit crowd case failed; **its 64-bit crowd case can miss that bug.**
- All other repository tests listed for the section leak passed again.

**Still open:** terminating a thread that waits in `GetMessage` hangs (also before these changes). `SendMessage` to a
thread that exits without reading it hung before and with the first version, and the session that made the fix reports it
still does; not retested on the final version. That session also reports, not checked here: `CreateThread` fails after
about 1,023 threads, and `TerminateThread` reports the wrong exit code.
