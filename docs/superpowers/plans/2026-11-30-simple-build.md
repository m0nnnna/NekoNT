# Simple Build Implementation Plan

> **For agentic workers:** REQUIRED SUB-SKILL: Use superpowers:subagent-driven-development (recommended) or superpowers:executing-plans to implement this plan task-by-task. Steps use checkbox (`- [ ]`) syntax for tracking.

**Goal:** From a fresh clone, `./build.sh` produces a working NekoNT without compiling LiberNT.

**Architecture:** `build.sh` downloads one pinned LiberNT image, unpacks it, compiles NekoNT with the existing scripts and creates `sysroot/` from the unpacked tree. The system tree step reads `win32k.sys`'s symbol table and writes the addresses NekoNT needs to `sysroot/win32k.syms`, which `ntlayer` checks and loads. Patched LiberNT DLLs come from a separate pinned archive laid over the image.

**Tech Stack:** POSIX sh, Python 3 standard library (`lzma`, `hashlib`, `unittest`), C (gcc), MinGW-w64, 7-Zip.

**Spec:** [docs/superpowers/specs/2026-11-30-simple-build-design.md](../specs/2026-11-30-simple-build-design.md)

## Global Constraints

- Pin: release `nt10.0-043-2555-g8e478a22a1e`, file `LiberNT-img-clang-amd64-Debug-target0xA00-8e478a22a1e.zip`, SHA-256 `059d153ae68415503461fe171725b32c62b5bd6e1da68ce7142240c7f348fba0`, source commit `8e478a22a1e8f8a22bab17131f3184a7b4548c3d`.
- All LiberNT user-mode DLLs are kept. No LiberNT checkout, build or toolchain is needed by `build.sh`.
- Nothing `build.sh` runs contains a path specific to one machine.
- `build.sh` never installs packages. Ubuntu is the only distribution with package commands.
- A missing required file stops the build. An existing `sysroot/c` is erased only with `--fresh-sysroot`.
- Publishing anything (release archive, upstream patch, push) needs the owner's go-ahead.
- `.gitignore` ignores by default and re-includes by type. Run `git status --short` before each commit to see that new files are tracked.
- Work on a branch `simple-build`, not `main`.
- Image contents are untrusted downloads. Run Python that reads them with `-I`.
- In commands, `<S>` is a temporary directory outside the repository (the session scratchpad).

## Review Focus

1. Interrupted or partial download or unpack: the next run redoes it and never uses the partial result (Task 5).
2. Repository path containing spaces: the build succeeds (Task 6).
3. `./build.sh` rerun after programs were installed into `sysroot/c`: they are still there (Task 6).
4. `win32k.sys` replaced after the tree was made: `ntlayer` refuses with a message naming the file and the fix (Task 4).
5. Not enough disk space for the unpacked image: the build stops before unpacking and states the space needed (Task 5).

---

## File Structure

| File | Responsibility |
|---|---|
| `tools/win32k_syms.py` (new) | Read `.symz`; write `win32k.syms` |
| `mksysroot.py` | Add image mode, required-file check, stamp |
| `third_party/sysroot-required.txt` (new) | Files that must exist, one per line, relative to `sysroot/` |
| `w32ksyms.inc` (new) | Load and check `win32k.syms` in C |
| `ntk.inc` | Use loaded addresses |
| `third_party/libernt.lock` (new) | The pins |
| `tools/fetch-libernt.sh` (new) | Download, verify, unpack |
| `tools/check-deps.sh` (new) | Report all missing requirements |
| `build.sh` (new) | Run the steps in order |
| `gpu/build.sh`, `gpu/build-nekovk.sh` | i686 MinGW; runtime and test builds separated |
| `tools/build-libernt-overlay.sh` (new) | Maintainer: build the patched DLL archive |

---

### Task 1: `win32k.sys` symbol extractor

**Files:**
- Create: `tools/win32k_syms.py`
- Test: `tests/win32k_syms_test.py`

**Interfaces:**
- Produces: `read_symbols(pe_path: str) -> list[tuple[int, str]]` (RVA, name, sorted); `write_syms(pe_path: str, out_path: str) -> None`, raising `SymsError`; CLI `python3 tools/win32k_syms.py <win32k.sys> <out>`, exit 1 with the message on `SymsError`.
- Produces the file format, seven lines: `sha256 <64 hex>`, then `<name> 0x<rva hex>` for `SynchronizeDriver`, `UserEnterShared`, `UserEnterExclusive`, `UserLeave`, `ProcessTimers`, `MasterTimer`, in that order.

**Format notes:** The PE section `.symz` starts with a 44-byte header: `<IHH7I` (magic `0x5A4D5953`, version 2, header size, symbol/line/file block counts, symbol/line/file counts, max unpacked size), then 5 LZMA property bytes at offset 36 and 3 reserved. Block records `<IIII` (first RVA, data offset, packed size, unpacked size) start at header size; symbol blocks come first. Each block is raw LZMA1: decode with `FORMAT_RAW` and `lc=p%9, lp=(p//9)%5, pb=p//45`, `dict_size=max(u32 at offset 37, 4096)`, `max_length=unpacked`. A block holds repeated (LEB128 RVA delta, NUL-terminated name); the running RVA starts at the block's first RVA.

- [ ] **Step 1: Write the failing test.** The test builds a minimal PE with a `.symz` section itself (helper `make_pe(symbols: list[tuple[int,str]]) -> bytes`, packing with `lzma.compress(..., format=lzma.FORMAT_RAW, filters=[{"id": lzma.FILTER_LZMA1, "lc": 3, "lp": 0, "pb": 0, "dict_size": 1<<17}])`, property byte 3), so it needs no download. Tests and assertions:
  - `test_reads_symbols`: `read_symbols(p) == [(0x1000, "A"), (0x1090, "SynchronizeDriver")]`
  - `test_writes_six_names_and_hash`: line 1 equals `"sha256 " + hashlib.sha256(data).hexdigest()`; lines 2 to 7 are the six names in order with their RVAs
  - `test_missing_name_fails`: omit `UserLeave`; `assertRaisesRegex(SymsError, "UserLeave")`; the output file does not exist
  - `test_repeated_name_fails`: `UserLeave` at two RVAs; `assertRaisesRegex(SymsError, "UserLeave")`
  - `test_no_symz_section`: `assertRaisesRegex(SymsError, r"\.symz")`
- [ ] **Step 2:** Run `python3 -m unittest tests/win32k_syms_test.py -v`. Expected: FAIL, module not found.
- [ ] **Step 3:** Implement the two functions and the CLI. Malformed input (short header, wrong magic or version, bad block bounds) raises `SymsError`.
- [ ] **Step 4:** Run the tests. Expected: 5 pass. Then run the CLI on the real `win32k.sys` from an unpacked pinned image. Expected: `SynchronizeDriver 0xfbc30`, `UserEnterShared 0x905a0`, `UserEnterExclusive 0x90100`, `UserLeave 0x90290`, `ProcessTimers 0xa4cd0`, `MasterTimer 0x23b8f8`.
- [ ] **Step 5:** Commit: `tools: read win32k.sys addresses from its symbol table`.

### Task 2: `mksysroot.py` image mode and required files

**Files:**
- Modify: `mksysroot.py`
- Create: `third_party/sysroot-required.txt`
- Test: `tests/mksysroot_test.py`

**Interfaces:**
- Consumes: `win32k_syms.write_syms`.
- Produces: `python3 mksysroot.py --image <unpacked fs dir> [--out <sysroot dir>] [--stamp <text>]`. The positional LiberNT build-folder form keeps working and now requires the folder (no machine-specific default). `--out` defaults to `<repo>/sysroot`. `--stamp` is written to `<out>/.nekont-image`.
- Exit status is non-zero, listing every missing entry, if any line of `sysroot-required.txt` is absent. Lookup ignores case.

Image mode copies (real files, not links) `Windows`, `Program Files`, `ProgramData`, `Users` to `<out>/c`, and the five hives from `Windows/system32/config/` to `<out>/hives/`. A missing hive is an error. Both modes then apply the existing extras and write `<out>/win32k.syms`.

`sysroot-required.txt` lists: under `c/Windows/system32/`, `ntdll.dll kernel32.dll kernelbase.dll user32.dll gdi32.dll win32u.dll wow64.dll wow64win.dll wow64cpu.dll cmd.exe win32k.sys ftfd.dll framebuf.dll kbdus.dll vulkan-1.dll c_1252.nls l_intl.nls drivers/hidparse.sys`; under `c/Windows/SysWOW64/`, `ntdll.dll kernel32.dll kernelbase.dll user32.dll gdi32.dll cmd.exe vulkan-1.dll`; `hives/{system,software,default,sam,security}`; and `win32k.syms`. If the image lacks an entry (`vulkan-1.dll` was not checked), stop and ask the owner rather than deleting the line.

- [ ] **Step 1: Write the failing tests** against a fake image tree in a temp dir (empty files for every required entry; `win32k.sys` made with Task 1's `make_pe`):
  - `test_image_mode_copies_files_and_hives`: exit 0; `c/Windows/system32/ntdll.dll` is a regular file, not a link; `hives/system` has the source's bytes
  - `test_missing_files_all_reported`: remove two required files; non-zero exit; both names in stderr
  - `test_missing_hive_fails`: non-zero exit; stderr names the hive
  - `test_stamp_written`: `.nekont-image` content equals the `--stamp` value
- [ ] **Step 2:** Run `python3 -m unittest tests/mksysroot_test.py -v`. Expected: FAIL on the unknown `--image` argument.
- [ ] **Step 3:** Implement. Keep the repo-relative extras (tests, `apps/`, `seed/`, Mesa, GPU, DXVK); only the destination follows `--out`.
- [ ] **Step 4:** Run both test files. Expected: all pass. Then run image mode on the real unpacked image with `--out` in the scratchpad. Expected: exit 0.
- [ ] **Step 5:** Commit: `mksysroot: build from the prebuilt image and check required files`.

### Task 3: Gate: does the image work at all?

Runs downloaded LiberNT binaries on the host with the user's access. The owner approved this with the spec.

**Files:**
- Create: `docs/superpowers/specs/2026-11-30-simple-build-findings.md`

**Interfaces:** Consumes Task 2's real-image tree. Produces a recorded pass or fail for each command.

- [ ] **Step 1:** Compile into the scratchpad: `third_party/libernt-cmlib/build.sh <S>/cmlib.o`, then `gcc -O1 -g -w -static -no-pie -Wl,-Ttext-segment=0x7b000000 -o <S>/ntlayer ntlayer.c <S>/cmlib.o`.
- [ ] **Step 2:** Run `NT_QUIET=1 timeout 60 <S>/ntlayer <S>/sysroot 'C:\windows\system32\cmd.exe' /c ver`. Expected: a version line, exit 0.
- [ ] **Step 3:** Run the same with `C:\windows\SysWOW64\cmd.exe`. Expected: a version line, exit 0.
- [ ] **Step 4:** Record commands, output and exit codes in the findings file. If either fails for a reason this plan does not cover (for example the installed hives), **stop** and take the findings back to the owner. Do not continue to Task 4.
- [ ] **Step 5:** Commit: `docs: record the prebuilt image smoke test`.

### Task 4: `ntlayer` uses `win32k.syms`

**Files:**
- Create: `w32ksyms.inc`, `tests/w32k_syms_host.c`
- Modify: `ntk.inc` (`ntk_sync_driver`, `ntk_master_timer`, `ntk_load`, `ntk_boot`)
- Modify: the findings file

**Interfaces:**
- Consumes: Task 1's file format.
- Produces: `struct w32k_syms { unsigned sync_driver, enter_shared, enter_excl, leave, process_timers, master_timer; };` and `static int w32k_syms_load(const char *syms_path, const char *win32k_path, struct w32k_syms *out, char *err, size_t errlen);` returning 0, or -1 with `err` set. `w32ksyms.inc` depends only on libc and carries its own SHA-256.

- [ ] **Step 1: Write the failing host test.** `tests/w32k_syms_host.c` includes `../w32ksyms.inc`, writes temp files and asserts: a valid pair returns 0 with `sync_driver == 0xfbc30`; SHA-256 is right for a 3-byte `abc` file (`ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad`) and for a file longer than 64 KiB compared with `sha256sum`'s value for the same fixed pattern; a changed `win32k` file returns -1 and `err` contains the path and `mksysroot`; a missing syms file, a missing name, and a zero or non-hex address each return -1.
- [ ] **Step 2:** Run `gcc -Wall -o <S>/w32k_syms_host tests/w32k_syms_host.c`. Expected: compile failure, no such include.
- [ ] **Step 3:** Implement `w32ksyms.inc`. Re-run the test. Expected: exit 0.
- [ ] **Step 4: Audit against source at the pinned commit** (read with `gh api`). For each of the six names record in the findings file its declaration and whether NekoNT's cast matches: `SynchronizeDriver` takes one `u32` of flags; the two enter functions and `UserLeave` take nothing; `ProcessTimers` takes and returns `u32` as `ntk.inc` assumes; `MasterTimer` is a pointer to a `KTIMER`. Also compare the `PD_*` offsets used by `ntk_shadow_hook` and any other `win32k`/`framebuf` structure offsets in `ntk.inc` with the pinned headers. **Any mismatch: stop and report it** before changing behavior.
- [ ] **Step 5:** Wire it in. `ntk_boot` loads `<sysroot>/win32k.syms` against the host path of `win32k.sys` before calling DriverEntry; on failure print `[ntk] <err>`, set `ntk_booted = -1` and return. Replace all six constants. `grep -nE 'w \+ 0x' ntk.inc` must print nothing.
- [ ] **Step 6:** Rebuild into the scratchpad with the viewer (Wayland commands from README step 3). Run `gui1.exe` if MinGW is installed, otherwise `notepad.exe`, with `NT_WIN32K=1 NT_W32K_SESSION=1`. Expected: a window opens, typing or clicking has an effect, and the log has no `win32k.syms` error. A person confirms what is on screen.
- [ ] **Step 7:** Append one byte to a copy of the tree's `win32k.sys` in place of the original, run again. Expected: the refusal message naming the file. Restore it.
- [ ] **Step 8:** Record results; commit: `ntk: find win32k functions by name instead of fixed offsets`.

### Task 5: Lock file and fetch

**Files:**
- Create: `third_party/libernt.lock`, `tools/fetch-libernt.sh`, `tests/fetch_libernt_test.sh`
- Modify: `.gitignore` (add `.cache/`; re-include `third_party/libernt.lock` and `third_party/sysroot-required.txt`)

**Interfaces:**
- Produces: the lock file as sh assignments `LIBERNT_URL`, `LIBERNT_ASSET`, `LIBERNT_SHA256`, `LIBERNT_COMMIT`, `OVERLAY_URL`, `OVERLAY_SHA256` (the last two empty for now).
- Produces: `tools/fetch-libernt.sh <lock> <cache dir>`. Prints only the unpacked filesystem directory, `<cache>/<sha256>/fs`, on stdout.

Rules: download to `*.part`, verify, then rename. A mismatch deletes only that `.part` file and exits 1. Unpack into `fs.part` (7-Zip: zip, then disk image, then partition `1.ntfs`) and rename to `fs` when complete. A leftover `*.part` is removed and redone. Require 3 GiB free in the cache filesystem before unpacking, overridable for tests with `NEKONT_MIN_FREE_KB`. Delete the intermediate disk and partition images afterwards. Use quoted, non-empty variables (`"${x:?}"`) in every removal.

- [ ] **Step 1: Write the failing test.** It makes a tiny zip fixture and a `file://` lock, with `NEKONT_SKIP_PARTITIONS=1` meaning "the zip's contents are the filesystem". Assert: first run exits 0 and prints a directory holding the fixture file; second run succeeds after the source file is removed; wrong checksum exits 1 and leaves no `fs`; a planted `*.part` and `fs.part` with junk are replaced; `NEKONT_MIN_FREE_KB=999999999999` exits 1 with the required space in stderr and no `fs`.
- [ ] **Step 2:** Run `sh tests/fetch_libernt_test.sh`. Expected: FAIL, script missing.
- [ ] **Step 3:** Implement with `curl -fL`.
- [ ] **Step 4:** Run the test. Expected: pass. Run once against the real lock into `.cache/`. Expected: `fs/Windows/system32/ntdll.dll` exists.
- [ ] **Step 5:** Commit: `build: fetch and unpack the pinned LiberNT image`.

### Task 6: Requirement check and `build.sh`

**Files:**
- Create: `tools/check-deps.sh`, `build.sh`, `tests/build_sh_test.sh`

**Interfaces:**
- Consumes: Tasks 2 and 5.
- Produces: `tools/check-deps.sh [--manager] [--direct] [--tests]`, exit 1 after listing every missing item and one `sudo apt install ...` line. `./build.sh [--manager] [--direct] [--tests] [--fresh-sysroot]`; unknown flag exits 2.
- Stamp text: `<LIBERNT_SHA256> <OVERLAY_SHA256 or "none">`.

Base requirements and packages: `gcc` and static libc (`build-essential`, `libc6-dev`), `python3`, `git`, `curl`, `7z` (`7zip`), `pkg-config`, `wayland-scanner` (`libwayland-bin`), `libwayland-dev`, `wayland-protocols`, `libvulkan-dev`, `x86_64-w64-mingw32-gcc` (`gcc-mingw-w64-x86-64`), `i686-w64-mingw32-gcc` (`gcc-mingw-w64-i686`). `--tests`: `g++-mingw-w64-x86-64`. `--direct`: also `glslangValidator` (`glslang-tools`). `--manager`: CMake 3.21+, Qt 6.5+ development packages (take the package names from a machine where the manager configures, and verify with `dpkg -S`).

- [ ] **Step 1: Write the failing test.** With `PATH` set to a temp directory of links missing `7z` and `gcc`, `check-deps.sh` exits 1 and its output contains both `7zip` and `build-essential`. `./build.sh --bogus` exits 2. With a prepared `sysroot/` holding a matching stamp and a file `c/keep.txt`, the system tree step (run alone via `NEKONT_ONLY=sysroot`) exits 0 and `keep.txt` remains; with a different stamp it exits 1, mentions `--fresh-sysroot`, and `keep.txt` remains. The test works in a copy of the scripts under a temp directory whose name contains a space.
- [ ] **Step 2:** Run `sh tests/build_sh_test.sh`. Expected: FAIL, scripts missing.
- [ ] **Step 3:** Implement. Order: check, fetch, compile (`cmlib.o`, `ntlayer` with the README's command, the eight Wayland protocols from README step 3, `ntview-wl`, `gpu/build.sh`), system tree, verify. A `sysroot/c` with no stamp counts as a mismatch. With `--tests`, copy `tests/*.exe` into a kept tree's `c/Windows/system32`. When `OVERLAY_URL` is empty, print the seven DLLs and that their fixes are missing. Generate Wayland files only when absent or older than their XML, and do not rewrite tracked `*-code.c` files if unchanged.
- [ ] **Step 4:** Run the test. Expected: pass.
- [ ] **Step 5:** Commit: `build: add build.sh and a requirement check`.

### Task 7: 32-bit GPU driver with i686 MinGW, and no machine paths

Needs both MinGW compilers; the owner installs them.

**Files:**
- Modify: `gpu/build.sh`, `gpu/build-nekovk.sh`, `run.sh`, `rungui.sh`, `tools/wowbench/build-ntdll.sh`, `tools/wowbench/build-cfgmgr32.sh` (the last two only if `build.sh` calls them)

**Interfaces:** `gpu/build.sh` produces `ntgpu`, `gpu/out/{nekovk.dll,nekovk_icd.json}` and `gpu/out32/{nekovk.dll,nekovk_icd.json}`; test programs only when `NEKONT_TESTS=1`. A failed 32-bit compile fails the script.

- [ ] **Step 1: Spike first.** Compile `gpu/nekovk.c` with `i686-w64-mingw32-gcc -O2 -Wall -shared -static-libgcc -Wl,--kill-at -Igpu/out/inc ... -lgdi32 -luser32`. Check with `i686-w64-mingw32-objdump -p`: the exports have no `@N` suffix and match the 64-bit DLL's export names; every imported DLL exists in the image's `SysWOW64`. **If it cannot be made to meet both checks, stop** and take the spec's fallback (driver in the overlay archive) back to the owner.
- [ ] **Step 2:** Replace the clang/ReactOS-SDK blocks in both scripts. Move test-program lines behind `NEKONT_TESTS`; `build.sh --tests` sets it.
- [ ] **Step 3:** `run.sh` and `rungui.sh` use `cd "$(dirname "$0")"`.
- [ ] **Step 4:** Run `grep -rnE '/home/mino|rosbe' build.sh tools/check-deps.sh tools/fetch-libernt.sh mksysroot.py gpu/*.sh run.sh rungui.sh`. Expected: no output.
- [ ] **Step 5:** Run `./build.sh --tests`, then `vkfill.exe` and `vkfill32.exe` under `./ntlayer`. Expected: both report success. Also run `vkpresent.exe` and `vkpresent32.exe`; a person confirms they render.
- [ ] **Step 6:** Commit: `gpu: build the 32-bit driver with MinGW; remove machine paths`.

### Task 8: Patched DLL overlay

**Files:**
- Create: `tools/build-libernt-overlay.sh`, `tests/overlay_test.sh`
- Modify: `third_party/libernt-patches/0002-msafd-stringtoaddress-byteorder.patch`, `tools/fetch-libernt.sh`, `mksysroot.py`, `build.sh`

**Interfaces:**
- Produces: maintainer command `tools/build-libernt-overlay.sh <LiberNT checkout at LIBERNT_COMMIT> <outdir>`, writing `nekont-libernt-overlay-<commit7>.zip` with `Windows/system32/*.dll`, `Windows/SysWOW64/*.dll`, `SOURCE.txt` (upstream URL, commit, patch names, NekoNT commit) and the patches.
- `mksysroot.py --overlay <dir>`: copies those DLLs over the image files; an overlay DLL with no counterpart in the image is an error.
- `tools/fetch-libernt.sh --overlay <lock> <cache>`: same verification rules; prints nothing and exits 0 when `OVERLAY_URL` is empty.

DLLs: `wininet msafd iphlpapi comdlg32 kernel32 ntdll cfgmgr32`, both bitnesses. For patch 0006, which changes only 64-bit code, the 32-bit `ntdll.dll` stays stock.

- [ ] **Step 1:** Rebase patch 0002 onto the pinned commit, changing only context. Verify all seven with `apply.sh` on a clean checkout at that commit. Expected: seven `applied` lines. Getting the checkout downloads source: ask the owner first.
- [ ] **Step 2: Write the failing test** with a fake overlay: after `mksysroot.py --image ... --overlay ...`, the overlaid DLL has the overlay's bytes; an unknown DLL name fails; an empty `OVERLAY_URL` gives empty output and exit 0. Run it. Expected: FAIL on unknown `--overlay`.
- [ ] **Step 3:** Implement the `--overlay` paths and have `build.sh` pass them. Re-run. Expected: pass.
- [ ] **Step 4:** Write the maintainer script (applies patches to the checkout, configures amd64 and WoW64 debug builds, builds only those DLL targets, packs). Run it. It needs LiberNT's toolchain, which is a download: ask first. Expected: a zip with 13 DLLs (7 in `system32`, 6 in `SysWOW64`). If a patched DLL list per bitness differs from this at the pinned commit, record why.
- [ ] **Step 5:** Test the archive locally through a `file://` lock. Leave `OVERLAY_URL` empty in the committed lock file and ask the owner about publishing.
- [ ] **Step 6:** Commit: `build: lay NekoNT's patched LiberNT DLLs over the image`.

### Task 9: Optional flags, packaging, README and acceptance

**Files:**
- Modify: `build.sh`, `manager/tools/package-release.sh`, `README.md`

**Interfaces:** `--manager` runs the two CMake commands from the README. `--direct` runs `tools/wowbench/build-nekont.sh` and `gpu/build-nekovk.sh`.

- [ ] **Step 1:** Implement the two flags. Run `./build.sh --manager --direct`. Expected: `manager/build/nekont-manager`, `tools/wowbench/build/ntlayer-direct` and `tools/wowbench/build/nekovk/{x64,i386}/nekovk.dll` exist.
- [ ] **Step 2:** `package-release.sh` also ships `sysroot/win32k.syms` (it copies the whole `sysroot`; verify it is inside the tarball) and its error messages point to `./build.sh`. Run it. Expected: a tarball.
- [ ] **Step 3:** Replace README "Building from source" steps with the Ubuntu package command and `./build.sh`, listing the flags, the `--fresh-sysroot` data loss, and any fixes still missing.
- [ ] **Step 4: Acceptance** on a fresh clone of the branch in a new directory, running the spec's six checks in "How we know it works". For the corrupted download, use a `file://` lock; for the removed file, delete a required file from a copy of the unpacked image. For `tests/w11`, no `results/` directory is in the repository, so there may be no Windows 11 baseline: run `run_ntlayer.sh`, report each FAIL, and say that "no new failures" could not be compared. Record every result in the findings file, including any not run.
- [ ] **Step 5:** Run all host tests: `python3 -m unittest tests/win32k_syms_test.py tests/mksysroot_test.py`, `sh tests/fetch_libernt_test.sh`, `sh tests/build_sh_test.sh`, `sh tests/overlay_test.sh`, and the Task 4 host test. Expected: all pass.
- [ ] **Step 6:** Commit: `build: optional parts, packaging and README for build.sh`.
