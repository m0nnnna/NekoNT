# NekoNT

<p align="center">
  <img src="docs/images/nekont.webp" alt="The NekoNT mascot, a cat-eared character in a blue sailor-style dress, shown from the back and front above the NekoNT name" width="720">
</p>

**Run Windows programs on Linux, using a real NT user space on top of your normal Linux kernel.**

NekoNT loads the Windows-side system libraries from [LiberNT](https://github.com/LiberNT/LiberNT) (a ReactOS-derived project),
including `ntdll.dll`, `kernel32.dll` and `win32k.sys`. It catches their NT system calls and answers them from an ordinary Linux
process. There is no virtual machine and no kernel module.

> [!WARNING]
> NekoNT is experimental. Compatibility varies by program. Only run software you trust. Programs can access your Linux files.

## Install on Ubuntu 26.04 LTS

Use an **amd64** computer and a **Wayland** desktop. [Download NekoNT 1.0.0 for Ubuntu](https://github.com/m0nnnna/NekoNT/releases/download/v1.0.0/nekont_1.0.0_amd64.deb).
Open the downloaded file in App Center
or run these commands from a terminal.

```sh
cd ~/Downloads
sudo apt install ./nekont_1.0.0_amd64.deb
```

Open **NekoNT** from the applications menu. Choose **Add app**, scroll to **Built-in apps**, add **Notepad** and
select **Launch** to try it. The first launch creates a private Windows drive in `~/.local/share/nekont/prefix`
by default. Allow about 1.5 GB for the package and the first drive, plus space for your programs.

For your own apps, choose a setup file or a portable executable. The Ubuntu build excludes the Microsoft VC++
redistributable and the local Steam copy of DXVK and vkd3d-proton. Apps that require them may fail.

To upgrade, close running apps and install the newer .deb the same way. To uninstall, run `sudo apt remove nekont`.
Your library, settings and Windows drive stay in your home directory.

## What it does

- **Windows programs as Linux processes:** 64-bit and 32-bit (WoW64) programs, with threads, child processes, a registry and a console.
- **Real windows on Wayland:** each Windows window gets its own desktop window, with keyboard and mouse input and mouse capture for games.
- **Your GPU:** Vulkan calls go to the host driver. DXVK and vkd3d-proton can be switched on for Direct3D.
- **Audio and networking:** sound plays through the host, and sockets use the Linux network stack.
- **Camera capture:** Windows Media Foundation can use supported Linux V4L2 cameras. Set `NT_CAMERA=none` to disable camera access or `NT_CAMERA=pattern` to use generated color bars.
- **An app manager:** a Qt app to install, add and launch programs, plus a `nekont` command for the terminal.

## What has run

| Program | Notes |
|---|---|
| `cmd.exe` and console tools | LiberNT's own builds |
| Notepad++ | Editing and saving, including the common file dialogs |
| OpenTTD | Starts and plays |
| Battle.net and World of Warcraft | Run on the development machine, in limited testing |

This is a record of what has worked during development, not a compatibility promise. Other versions and other hardware may
behave differently. Anti-cheat systems have not been assessed, so **using NekoNT with online games is at your own risk**,
including the risk to your account.

## How it works

```
 Windows program (.exe)
          │
 LiberNT user space:  kernel32 · kernelbase · user32 · gdi32 · ntdll
          │  NT system calls, trapped with Linux Syscall User Dispatch
 ntlayer:  handles, memory, threads, files, registry, and a host for LiberNT's win32k.sys
          │
          ├── ntview-wl ──► Wayland compositor   (windows and input)
          ├── ntgpu     ──► host Vulkan driver   (GPU)
          └── Linux kernel                       (files, network, processes)
```

Much of the NT kernel side is NekoNT's own stand-in code, **not the real NT or LiberNT kernel**. The registry is the exception:
it uses LiberNT's hive engine, copied into [`third_party/libernt-cmlib`](third_party/libernt-cmlib).

For GPU work there are two paths:

- **Bridge (default):** `ntgpu` replays the program's Vulkan calls in a separate process. It works for 64-bit and 32-bit programs.
- **Direct driver (opt-in, 64-bit):** the `ntlayer-direct` build calls the host Vulkan driver from inside the program's process,
  which lowers the cost of each call. Select programs by setting `NT_DIRECT` to their `.exe` names.

## Building from source

`build.sh` downloads one pinned, prebuilt [LiberNT](https://github.com/LiberNT/LiberNT) image and NekoNT's
[patched LiberNT DLLs](third_party/libernt-patches/README.md), compiles NekoNT and makes the
Windows system tree. The 1.0 source archive includes the verified DLL zip in its build cache.
For a Git checkout, the build fetches [overlay revision 4](https://github.com/m0nnnna/NekoNT/releases/tag/libernt-overlay-8e478a2-4) automatically.

The new DLLs and registrations are installed when a Windows drive is first created. Existing drives retain their own files.
Use a separate `XDG_DATA_HOME` for a fresh test without changing your usual drive.

> [!NOTE]
> This build is new and has only been run on one Ubuntu 26.04 machine.

You need x86-64 Linux with Syscall User Dispatch (kernel 5.11 or later), a Wayland desktop, a Vulkan driver for GPU use, and
about 4 GB of free disk space. On Ubuntu:

```bash
sudo apt install build-essential libc6-dev python3 git curl 7zip pkg-config libwayland-bin libwayland-dev wayland-protocols libvulkan-dev gcc-mingw-w64-x86-64 gcc-mingw-w64-i686
```

```bash
./build.sh
```

If anything is missing, the script lists all of it and stops. It installs nothing itself. Then try it:

```bash
NT_QUIET=1 ./ntlayer "$PWD/sysroot" 'C:\windows\system32\cmd.exe' /c ver
```

| Option | What it adds | Extra Ubuntu packages |
|---|---|---|
| `--manager` | The Qt app manager (CMake 3.21+, Qt 6.5+) | `cmake qt6-base-dev qt6-declarative-dev` |
| `--direct` | The direct Vulkan driver variant, in `tools/wowbench/build/` | `glslang-tools` |
| `--tests` | The Windows test programs | `g++-mingw-w64-x86-64` |
| `--fresh-sysroot` | Makes the system tree again (see below) | |

> [!CAUTION]
> Your installed programs live in `sysroot/c`. A later `./build.sh` keeps that tree. `--fresh-sysroot` **erases it**, so copy
> what you want to keep first. Registry changes made by those programs are set aside as `sysroot/registry.journal.old-<time>`.
> If the pinned image changes, the build stops and asks for this flag.

Known limits:

- **LiberNT fixes:** the patched DLLs replace the image's `ntdll`, `kernel32`, `wininet`, `msafd`, `iphlpapi`, `comdlg32`,
  `cfgmgr32`, `mswsock` and `dnsapi` (`win32k` and `user32` too, from the next archive) ([what each patch does](third_party/libernt-patches/README.md)). They are an experimental
  pre-release: only the `msafd` address fix and name lookup (`dnsapi`) have been tested directly.
- **Name lookup:** lookups go to your DNS server; `localhost` and this computer's name are answered directly. From the code,
  other entries you add to the tree's `hosts` file are not read, and only address lookups work.
- **Optional, for DXVK and vkd3d-proton:** a Proton-GE install named `Proton-GE Latest` in Steam's `compatibilitytools.d`,
  present when the system tree is made.
- **32-bit Vulkan needs the GPU bridge:** the image has no 32-bit software Vulkan driver, so a 32-bit Vulkan program finds a
  driver only with `NT_GPU=1` (the app manager's GPU setting).
- **Older setups:** a system tree or app-manager prefix made from your own LiberNT build, before `build.sh`, has no
  `win32k.syms`, so this version will not run window programs in it. `ntlayer` also now assumes the pinned image's internal
  layout.

For LiberNT development, `python3 mksysroot.py /path/to/LiberNT/output-Clang-amd64-debug` still makes a tree from a local
build, but only the pinned image is known to work with this version of NekoNT.

Maintainers build the patched DLL archive with
[`tools/build-libernt-overlay.sh`](tools/build-libernt-overlay.sh) from LiberNT's source at the pinned commit.

### Package for Ubuntu

Use a clean checkout on Ubuntu 26.04 amd64 with the build dependencies above, including those for
`--manager` and `--direct`. Install `dpkg-dev` and `desktop-file-utils` as well. The pinned overlay includes the Media Foundation camera
backport and AppCapabilityAccess for both architectures. The latter reports Windows capabilities as allowed.
Only run trusted programs. Use `NT_CAMERA=none` to turn camera support off.

```sh
./build.sh --direct
manager/tools/package-ubuntu.sh
tests/ubuntu_package_test.sh dist/nekont_1.0.0_amd64.deb
```

The test needs the runtime dependencies installed. It simulates APT installation, extracts the package in a temporary
directory, runs a Windows console program and starts the manager offscreen. Before publishing, also test installation,
app launches and removal on a clean Wayland desktop. Publish the .deb, checksums and matching source archives together.

[`manager/tools/package-release.sh`](manager/tools/package-release.sh) bundles the manager, the binaries and a system tree into
a tarball. The tree is made fresh from the pinned image: nothing from your own `sysroot`, `apps` or `seed` folders is shipped,
apart from the COM registrations in `sysroot/registry.d/regsvr.db`.

The package's `licenses/` folder holds LiberNT's license texts, the patches and a notice saying where the source is; the script
needs the patched-DLL archive for these. When you publish a package, offer LiberNT's source archive beside it (the script prints
its name). The notice does not cover files you add from elsewhere, such as DXVK and vkd3d-proton from a Proton-GE install, the
Visual C++ runtime or Mesa payloads: check their terms yourself.

## The `nekont` command

In a packaged build, `nekont` runs a program using the app manager's settings:

```
nekont [-v] [-d DIR] <program.exe> [args...]
```

The program can be a Linux path (`nekont ./setup.exe`), a Windows path, or a system program name (`nekont cmd /c ver`).
Logs go to `~/.local/state/nekont/logs/terminal.log` unless you pass `-v`. Use `-vv` to add file opens and unimplemented calls,
or `-vvv` to trace every system call.

## Repository layout

| Path | Contents |
|---|---|
| `ntlayer.c`, `*.inc` | The NT layer: loader, system calls and subsystem stand-ins |
| `ntview-wl.c` | Wayland window viewer |
| `gpu/` | Vulkan bridge, direct driver and code generators |
| `manager/` | Qt app manager and the `nekont` command |
| `third_party/` | LiberNT's hive engine and NekoNT's LiberNT patches |
| `tests/` | Windows test programs and test scripts |
| `tools/` | Benchmarks and system tree utilities |
| `docs/` | [Development log](docs/DEVELOPMENT-LOG.md), design documents and plans |

The development log is a set of raw working notes. Parts of it are out of date.

## Support NekoNT

If you found the project useful and want to aid in making it even better, become a supporter and donate some
cat food today! 🐾 Tip, support monthly, send something from the wishlist or donate crypto at
**[mino.cat/donate](https://mino.cat/donate/)**, or use the **Sponsor** button at the top of this page.

## License

NekoNT is licensed under the [GNU General Public License v3.0](LICENSE). Code taken from LiberNT keeps its own license headers;
see [`third_party/libernt-cmlib/README.NekoNT`](third_party/libernt-cmlib/README.NekoNT) for its origin and terms.

NekoNT is an independent project. It is not affiliated with or endorsed by Microsoft, Blizzard Entertainment, or the makers of
any other software named here. Product names are trademarks of their owners.
