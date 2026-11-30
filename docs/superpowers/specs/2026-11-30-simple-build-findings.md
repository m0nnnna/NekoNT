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
