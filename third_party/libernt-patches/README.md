# LiberNT patches

Small fixes NekoNT needs on top of upstream LiberNT (https://github.com/LiberNT/LiberNT), kept as patches instead of a fork.
Run `./apply.sh [path/to/LiberNT]` after checking out / updating LiberNT and before building it (idempotent).

- 0001-wininet-connect-nonblocking: wininet's connect() used FIONBIO inverted (from the Wine sync), so the connect timeout was never applied and
  quitting WoW with an unreachable host waited ~127 s. Drop this patch if upstream takes the fix.
- 0002-msafd-stringtoaddress-byteorder: WSPStringToAddress returned IPv4 address and port in host byte order (127.0.0.1 -> 1.0.0.127), so
  Battle.net's WebServer (boost.asio) could not bind its loopback listener. Drop this patch if upstream takes the fix.
- 0003-iphlpapi-tcptable-overflow: getTcpTable sized its buffer from a first count query and then copied every row of a second query without
  a bound (the ARP/UDP twins clamp), so a TCP table that grew in between overran the heap block. Battle.net's Agent.exe polls
  GetExtendedTcpTable and corrupted its process heap (endless "NewHintEntry->Size > FreeEntry->Size" assertions). Drop if upstream fixes it.
- 0004-comdlg32-pickfolders-real-pidl: IFileDialog's on_default_action built the result pidl with SHSimpleIDListFromPath, whose last element
  is always a plain file, so picking an existing folder with FOS_PICKFOLDERS failed with "The selection contains a non-folder object"
  (Battle.net's Select Folder on E:\Games\World of Warcraft). Existing paths are now parsed with ILCreateFromPathW. Drop if upstream fixes it.
- 0005-kernel32-exitthread-trap: ExitThread ended in `while (TRUE);`, which clang emits as a self-jump (`eb fe`). WoW's wow_loader walks
  kernel32's code from the on-disk image, follows that jump forever and overflows its stack. The unreachable tail is now `__builtin_trap()`
  (ud2), as on Windows. Replaces ntlayer's old in-memory kernel32 patch (patch_kernel32), which could not cover the file read from disk.
  Drop if upstream fixes it.
- 0006-ntdll-amd64-user-qpc: x64 ntdll had no user-mode performance counter (rtl/noperfctr.c), so QueryPerformanceCounter was a system call
  every time. The new rtl/amd64/perfctr.c computes it from the CPU clock with the block NekoNT publishes in KUSER_SHARED_DATA (qpc_math.h);
  without that block it reports "not available" as before. Build for tests with tools/wowbench/build-ntdll.sh, which does not touch the
  LiberNT tree. Drop if upstream gains an amd64 user-mode counter NekoNT can feed.
- 0007-cfgmgr32-registry-without-pnp-service: CM_Locate_DevNode and the device property read asked the Plug and Play service (umpnpmgr) over
  RPC, which NekoNT does not run, so SetupAPI listed no devices at all; WoW then cannot learn the graphics driver version. When the RPC call
  raises, both now answer from the registry's Enum key (where CM_Get_Device_ID_List and SetupAPI read anyway). Unchanged where the service
  runs. Build for tests with tools/wowbench/build-cfgmgr32.sh, which does not touch the LiberNT tree.
- 0008-dnsapi-lookup-without-the-dns-client-service: DnsQuery_W only asked the DNS Client service over RPC, which NekoNT does
  not run, so no name resolved, localhost included. When the RPC reports the service unavailable, localhost is now answered
  directly and other addresses are looked up with the file's own Query_Main (it sends DNS queries to the configured server; it
  does not read the hosts file). Modeled on the fallback in LiberNT's newer dnsapi; drop when the pinned release has it.
- 0009-kernel32-package-queries: kernel32 lacked six app-package functions that WebView2 imports (its updater would not load:
  PackageIdFromFullName). Names are parsed; no package is installed here, so the current-process queries report no package,
  OpenPackageInfoByFullName reports not found and GetPackageApplicationIds rejects every reference. Newer LiberNT exports all
  six; drop when the pinned release has them. Test: tests/pkgname_run.sh. In the published patched DLL archive since revision 2.
- 0010-mswsock-long-dns-hostname: gethostname (and the host-name lookup) read the DNS host name into a 16-character buffer, NetBIOS's
  limit, so a host name of 16 or more characters made it fail with WSAEFAULT and a program asking for its own name got an empty one
  (getaddrinfo 11001). The buffer now holds a DNS name. Test: tests/dns_run.sh with a long host name (it passes at 15 and fails
  at 16 characters without this patch). In the published patched DLL archive since revision 2.
- 0011-ntdll-keep-old-tls-vector: loading a DLL with implicit TLS reallocated the loading thread's TLS vector, freeing the old
  one while compiled code still held it (MSVC thread-safe statics), so OpenTTD 15.3 crashed at startup. The old vector is now
  left alive. Changes both ntdlls; before tools/wowbench/build-ntdll.sh, rebuild ldr/ldrinit.c.obj in the tree.
- 0012-win32k-user32-hooks-across-processes: a global hook living in a DLL never ran in processes other than the one that set it.
  Needed once processes share one win32k (NT_SESSION=1). Changes win32k.sys and both user32s; not yet in the published patched DLL
  archive. Test: tests/xhook_run.sh.
- 0013-rtl-workitem-no-wait-for-pool-thread: RtlpStartWorkerThread waited, holding ThreadPoolLock, for a new pool thread to signal it
  was running; a new thread runs DLL_THREAD_ATTACH under the loader lock, so a caller deadlocked against any thread holding that lock
  while waiting on it (WoW: msafd's non-blocking connect queues its worker). Pool threads are now created suspended, counted by the
  creator, then resumed. Rebuild rtl/workitem.c in the tree before tools/wowbench/build-ntdll.sh (it links it through a private thin librtl.a).
- 0014-win32k-nccalcsize-null-lppos: WM_NCCALCSIZE with wParam TRUE and a NULL lppos faulted when packed for another thread and when
  unpacked. Needed once processes share one win32k (NT_SESSION=1). Changes win32k.sys.
- 0014a backports the lock-free slot list and heap lookup API needed by 0015 from LiberNT 10633174469546d97baf2ee27a1bd15b67051755.
  It keeps one definition of RtlpDisableHeapLookaside across the runtime and loader.
- 0015-rtl-lfh-per-thread-active-blocks: three gaps in the heap front end (sdk/lib/rtl/heaplfh.c) made small allocations from several threads queue
  on the heap lock. (1) A bucket only turned on with more than 16 blocks of its size in use at once, so a size allocated and freed in step never
  reached the front end; it now also turns on once its usage count passes 0xFF00 (about 2000 allocations), as on Windows. (2) User blocks were a
  fixed 4 KB (16 slots of a few hundred bytes), so the active block ran out every few allocations and each refill took the heap lock; each new
  block of a bucket is now twice the last, up to 64 KB. (3) One active block per bucket meant every thread compare-exchanged the same free-list
  word; there are now 8, picked by thread id. A 7-thread HeapAlloc/HeapFree test went from 64 to 340 Mops/s (Proton: 200), one size from 12 to
  377; one thread is unchanged; peak memory fell (57 -> 27 MB, threads no longer pile up). WoW's main thread waited about 2.6 ms a frame on the
  heap lock. Build for tests with tools/wowbench/build-ntdll.sh, which does not touch the LiberNT tree. Drop if upstream does the same.
- 0016-rtl-critical-section-dynamic-spin-recovers: a critical section initialized with spin count 0 gets a dynamic spin count (2000) that dropped by one
  each time an acquirer had to sleep and never rose, so a busy lock reached 0 within a second and then slept on every contention for good. It now
  also grows back by one each time the spin gets the lock, and never drops below 256. 7 threads on one lock: 2.1 M acquisitions/s once decayed (half
  the runs), 4.2-4.75 in every run now (Proton 3.4). Only matters with more than one processor in the PEB (NekoNT reported 1 until 2026-12-19).
  Build for tests with tools/wowbench/build-ntdll.sh. Drop if upstream does the same.
- 0017-combase-apartment-from-16-bit-ipid-tid: an IPID keeps only the low 16 bits of its apartment's thread id (stubmanager.c), but
  apartment_findfromtid compared all 32, so with thread ids above 0xffff (NekoNT's always, Windows' on busy systems) no cross-apartment proxy
  found its stub: every in-process marshal between apartments (CoMarshalInterThreadInterfaceInStream, the GIT) failed with RPC_E_DISCONNECTED.
  Teams hands WebView2 its pages as IStreams through the GIT, so WebView2 got empty bodies and the window stayed black. Only the low 16 bits
  are compared now. Changes combase.dll (both). Test: tests/gitstream_run.sh. Drop if upstream does the same.
- 0018-win32k-sent-message-lparam-copy-across-processes: win32k's own callers send messages whose lParam points at their kernel stack
  (WINDOWPOS, NCCALCSIZE_PARAMS, MINMAXINFO...). With processes sharing one win32k (NT_SESSION=1) each keeps its own kernel stack, so a receiver
  in another process faulted reading them: SetWindowPos on another process's window killed that process, and WebView2's browser died when its
  host resized it. co_MsqSendMessage now copies the data into pool for a receiver in another process and copies back what it wrote (left in
  place after a timeout). Changes win32k.sys. Test: tests/xwin_run.sh ("WM_WINDOWPOSCHANGING from another process"). Needed with NT_SESSION=1.
- 0019-win32k-keyboard-input-for-cross-process-child-windows: WebView2's browser window is a child of the host's window, in another
  process, so Windows attaches the two threads' input. Two gaps lost every key: (1) all threads of the session's CSR process get
  TIF_DONTATTACHQUEUE, and in NekoNT that process is the first application (Teams), so its threads never attached; now only system
  threads (desktop, raw input) and exiting threads refuse. (2) Attached threads each took any keyboard message off the shared queue, so
  the host's loop took the browser's keys; a key for another attached thread's window is now left for it, as mouse messages are.
  (3) A peek updated the key state for messages it left in the queue, so with keys queued a later Shift capitalized earlier letters
  (Chromium peeks for WM_CHAR after each WM_KEYDOWN); the state now changes only for messages taken.
  Changes win32k.sys (input.c, msgqueue.c; applies after 0018). Test: tests/wv2kbd_run.sh. Needed with NT_SESSION=1.
- 0020-rtl-process-heap-list-grows: RtlpAddHeapToProcessList hit ASSERT(FALSE) once a process had PEB MaximumNumberOfHeaps heaps (128 under
  nekoNT) and the thread looped in the assertion prompt forever; Teams' calling engine hung in EngineStart. The array now doubles into new
  memory, as on Windows. Test: tests/manyheaps_run.sh.
- 0021-cfgmgr32-device-notifications-without-pnp-service: RegisterDeviceNotificationW returned NULL because CMP_RegisterNotification
  only asked the Plug and Play service, which nekoNT does not run. Teams' calling engine (its video PnP listener) then abandoned device setup
  and never listed the speaker or microphone. When the RPC raises, the registration is now kept locally (no notifications arrive, as on a
  system whose devices never change) and unregistering frees it. Apply after 0007. Test: Teams Settings > Devices.
- 0022-appcapabilityaccess-capabilities-allowed: a new DLL, Windows.Security.Authorization.AppCapabilityAccess. AppCapability reports
  Allowed for every capability (microphone, webcam, ...); Teams asks before it opens the microphone. Registered by the prefix's
  registry.d/66-appcap.db. Test: tests/appcap_run.sh.

- 0023 backports the Media Foundation camera source to the pinned SDK. Test both architectures with tests/camcap_run.sh.

`newer-base/` is not applied by apply.sh. `nekont-newer-liberNT-work.patch` is NekoNT's other LiberNT work (d2d1, combase/roapi, esent, kernelbase,
shcore, shlwapi, wininet cookies, widl metadata, appxdeploymentclient, virtiogpu, ...) written against a newer LiberNT (main-nt10, upstream commit
ec233ba2a70, which lays win32k out as subsystems/win/win32k); it applies there with `git apply` and is NOT rebased onto the pinned 8e478a2.
Move a piece into a numbered patch (rebased on the pin, exact line numbers) when the pin moves.
