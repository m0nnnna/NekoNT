# Simple build: reuse LiberNT's prebuilt image

Date: 2026-11-30. Status: draft, waiting for approval.

## Intent

Make building NekoNT super easy and simple. Don't repeat work that is already done: pull what we need.

## Goals

- From a fresh clone, with the listed packages installed, `./build.sh` produces a working NekoNT.
- No LiberNT checkout, LiberNT build or LiberNT toolchain is needed to run the build.
- All of LiberNT's user-mode DLLs are kept.
- No path specific to one machine remains in anything `build.sh` runs.

## Not goals

- Running LiberNT's NT kernel, or bringing back a micro VM.
- Rewriting the build in CMake or another build system.
- Trimming the DLL set to what tested programs load.
- Rebuilding the optional Mesa payloads (`payloads/`), or changing how DXVK is picked up.
- Supporting other distributions' package commands in the first version.

## What would make this a failure

- The build succeeds but window programs crash because `win32k.sys` moved.
- A missing file is skipped silently and shows up later as a program failure.
- A feature that works today, such as 32-bit GPU support, disappears without being said.

## What was checked

Image: release `nt10.0-043-2555-g8e478a22a1e` of `LiberNT/LiberNT`, file
`LiberNT-img-clang-amd64-Debug-target0xA00-8e478a22a1e.zip`, SHA-256
`059d153ae68415503461fe171725b32c62b5bd6e1da68ce7142240c7f348fba0`. Nothing from it has been run.

- A 1 GiB disk image with an NTFS system partition. 7-Zip unpacks both layers without root.
- 590 DLLs in `system32`, 195 in `SysWOW64`. The core DLLs, WoW64 DLLs, `win32k.sys`, `ftfd.dll`, `framebuf.dll`,
  `hidparse.sys`, `kbdus.dll`, NLS tables, fonts and the five hives (in `system32/config`) are present.
- No headers, `.a` or `.lib` files.
- The image is an installed tree with no `boot` folder at its top, so it lacks the layout and file list
  (`boot/bootcd.effective.lst`) that `mksysroot.py` reads.
- All six `win32k.sys` offsets in `ntk.inc` point at unrelated places in this image.
- Its `.symz` section holds 5261 symbols (LZMA blocks; Python's standard `lzma` module decodes them). It lists
  `SynchronizeDriver`, `UserEnterShared`, `UserEnterExclusive`, `UserLeave`, `ProcessTimers` and `MasterTimer`.
- Against the release's source: patches 0001 and 0003 to 0007 apply cleanly. 0002 does not apply, and the two
  lines it fixes are unchanged.

Not checked: whether NekoNT runs on this image at all, whether its installed hives work in place of the build's
`boot/bootdata` hives, and whether `SysWOW64` has every DLL today's setup has.

## Approaches

| Approach | For | Against | Result |
|---|---|---|---|
| One script that builds a trimmed LiberNT from source | Patches apply naturally | Repeats work LiberNT already did | Replaced |
| One CMake project for everything | Better rebuild tracking | Rewrites working scripts, still compiles LiberNT | Rejected |
| One script that downloads LiberNT's prebuilt image | No LiberNT compile, hosted by LiberNT | Patched DLLs and `win32k.sys` addresses need handling | **Chosen** |

The user set the rule: use whatever avoids repeating completed work, and pull what we need. They asked for this
design to be written around the prebuilt image.

## Design

Everything below is a proposal unless it is listed under Goals.

### First, prove the image works

Before writing `build.sh`, make a sysroot from the unpacked image by hand and run: `cmd /c ver`, one window test,
one 32-bit program. If this fails for a reason that is not covered here, stop and revisit the design. This runs
downloaded binaries on the host.

### `./build.sh`

A POSIX shell script at the repository root. It calls the existing scripts where they already do the job.

1. **Check requirements.** List every missing tool and library at once, with the Ubuntu `apt` command. It never
   installs anything itself.
2. **Fetch.** Read `third_party/libernt.lock` (release tag, file name, SHA-256, source commit). Download into
   `.cache/` if absent, verify the checksum, unpack. A checksum mismatch stops the build. `.cache/` goes in
   `.gitignore`.
3. **Compile.** `cmlib.o`, `ntlayer`, the Wayland protocol files and `ntview-wl`, `ntgpu`, `nekovk.dll`.
4. **System tree.** Create `sysroot/`.
5. **Verify.** Check every entry in a required-file list. Any missing file stops the build.

Flags: `--manager` (Qt app), `--direct` (the `ntlayer-direct` variant and its drivers), `--tests` (Windows test
programs). A second run reuses the download and the unpacked image.

### System tree

`mksysroot.py` gains an image mode: it takes the unpacked tree, copies the `Windows`, `Program Files`,
`ProgramData` and `Users` folders, and copies the hives from `Windows/system32/config` to `sysroot/hives`.
It keeps its current extras (user folders, `apps/`, `seed/`, tests, GPU drivers, DXVK). The current mode, which
reads a local LiberNT build folder, keeps working for LiberNT development.

It still deletes and recreates `sysroot/c`. Installed programs live there, so `build.sh` keeps an existing tree
unless given `--fresh-sysroot`, and skips the system tree step. The tree records which image and patched-DLL
archive made it. If either differs from the lock file, `build.sh` stops and explains that `--fresh-sysroot`
erases `sysroot/c`.

### `win32k.sys` addresses

`mksysroot.py` reads the `.symz` table from the `win32k.sys` it is installing and writes the six addresses, with
that file's SHA-256, to `sysroot/win32k.syms`. `ntlayer` reads that file when it loads `win32k.sys`.

- A missing or repeated name stops the system tree step.
- A missing file or a hash mismatch makes `ntlayer` refuse to load `win32k.sys` and say why.

This keeps the LZMA decoder out of `ntlayer`. Matching names do not prove matching behaviour, so each function's
signature and `MasterTimer`'s type must be compared with the source at the pinned commit. The same pass must
look for other assumptions about internal layouts, including the `framebuf.dll` hook in `ntk.inc`.

### Patched DLLs

Seven DLLs are affected: `wininet`, `msafd`, `iphlpapi`, `comdlg32`, `kernel32`, `ntdll` and `cfgmgr32`. The
archive holds both the 64-bit and 32-bit copies, except where a patch changes only 64-bit code (0006).

- **Build once, then reuse.** A maintainer script builds them from the pinned commit. They are published as an
  archive on a NekoNT release, with the upstream commit and patches identified for the license terms. The lock
  file pins its checksum, and `build.sh` lays the DLLs over the image.
- Patch 0002 is updated to apply to the pinned commit.
- Until the archive exists, `build.sh` uses the stock DLLs and prints which fixes are missing. Programs that
  need those fixes may fail.
- If LiberNT accepts a patch, drop it from the archive when the pin moves to a release that has it.

Publishing the archive is a separate step that needs the owner's go-ahead.

### 32-bit GPU driver

Compile it with the distribution's i686 MinGW-w64 package, replacing the LiberNT clang toolchain and libraries.
This is untested: the current scripts use clang because the development machine had no i686 MinGW. Try it early.
If it does not work, ship the 32-bit driver in the archive above and rebuild it whenever its sources or the
Vulkan marshalling change. The 32-bit test programs follow the same route.

### Machine-specific paths

Remove them from `gpu/build.sh`, `gpu/build-nekovk.sh`, `run.sh`, `rungui.sh` and the `mksysroot.py` default.

### Moving the pin

Change the lock file, rebuild the patched DLLs, rerun the `win32k.sys` comparison and the checks below.

## How we know it works

On a clean clone on Ubuntu 26.04:

Checks that run Windows test programs use a build made with `--tests`.

1. With packages missing, `build.sh` names all of them and stops.
2. With them installed, `build.sh` finishes, and a second run does not download again.
3. `cmd /c ver` runs. A window test opens and takes input. A 32-bit program runs. The 64-bit and 32-bit Vulkan
   tests render.
4. The existing `tests/w11` comparison shows no new failures against its recorded baseline.
5. A corrupted download and a removed required file each stop the build.
6. `package-release.sh` still produces a tarball.

The README's build section shrinks to the package command and `./build.sh`.

## Left to the builder

Script layout inside `build.sh`, the format of the lock file and the required-file list, and message wording.
