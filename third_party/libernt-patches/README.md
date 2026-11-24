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
