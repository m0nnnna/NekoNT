# NekoNT

<p align="center">
  <img src="docs/images/nekont.webp" alt="The NekoNT mascot, a cat-eared character in a blue sailor-style dress, shown from the back and front above the NekoNT name" width="720">
</p>

**Run Windows programs on Linux, using a real NT user space on top of your normal Linux kernel.**

NekoNT loads the Windows-side system libraries from [LiberNT](https://github.com/LiberNT/LiberNT) (a ReactOS-derived project),
including `ntdll.dll`, `kernel32.dll` and `win32k.sys`. It catches their NT system calls and answers them from an ordinary Linux
process. There is no virtual machine and no kernel module.

> [!WARNING]
> NekoNT is experimental. It is developed and tested on one machine, there are no packaged releases yet, and building it takes
> manual work. Expect programs to fail.

## What it does

- **Windows programs as Linux processes:** 64-bit and 32-bit (WoW64) programs, with threads, child processes, a registry and a console.
- **Real windows on Wayland:** each Windows window gets its own desktop window, with keyboard and mouse input and mouse capture for games.
- **Your GPU:** Vulkan calls go to the host driver. DXVK and vkd3d-proton can be switched on for Direct3D.
- **Audio and networking:** sound plays through the host, and sockets use the Linux network stack.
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

These steps come from the development setup and **have not been tried on a second machine**. Some scripts still contain paths
specific to that machine, so you may need to edit them.

### Requirements

- x86-64 Linux with Syscall User Dispatch (kernel 5.11 or later; older kernels lack it)
- A Wayland desktop, and a Vulkan driver for GPU use
- GCC, Python 3 and Git
- MinGW-w64 (`x86_64-w64-mingw32-gcc` and `g++`)
- Wayland client libraries, `wayland-scanner` and `wayland-protocols`
- Vulkan headers, loader and registry (`vk.xml`)
- A built amd64 [LiberNT](https://github.com/LiberNT/LiberNT) tree
- For the app manager: CMake 3.21+ and Qt 6.5+
- Optional, for DXVK and vkd3d-proton: a Proton-GE install named `Proton-GE Latest` in Steam's `compatibilitytools.d`

### 1. Prepare LiberNT

Apply [NekoNT's patches](third_party/libernt-patches/README.md) to your LiberNT checkout, then build LiberNT:

```bash
third_party/libernt-patches/apply.sh /path/to/LiberNT
```

If a patch is reported as `CANNOT apply`, upstream LiberNT has probably changed since the patch was written.

### 2. Build the core

```bash
third_party/libernt-cmlib/build.sh
```

```bash
gcc -O1 -g -w -static -no-pie -Wl,-Ttext-segment=0x7b000000 -o ntlayer ntlayer.c cmlib.o
```

### 3. Build the window viewer

Generate the Wayland protocol files, then compile:

```bash
P=$(pkg-config --variable=pkgdatadir wayland-protocols)
for spec in \
  stable/xdg-shell/xdg-shell:xdg-shell \
  stable/viewporter/viewporter:viewporter \
  stable/presentation-time/presentation-time:presentation-time \
  stable/linux-dmabuf/linux-dmabuf-v1:linux-dmabuf-v1 \
  unstable/xdg-decoration/xdg-decoration-unstable-v1:xdg-decoration \
  staging/xdg-activation/xdg-activation-v1:xdg-activation-v1 \
  unstable/relative-pointer/relative-pointer-unstable-v1:relative-pointer \
  unstable/pointer-constraints/pointer-constraints-unstable-v1:pointer-constraints
do
  wayland-scanner client-header "$P/${spec%%:*}.xml" "${spec##*:}-client.h"
  wayland-scanner private-code "$P/${spec%%:*}.xml" "${spec##*:}-code.c"
done
```

```bash
gcc -O2 -w -Wno-incompatible-pointer-types -o ntview-wl ntview-wl.c *-code.c -lwayland-client -lpthread
```

### 4. Build the GPU parts

```bash
gpu/build.sh
```

This builds `ntgpu`, the 64-bit Vulkan driver `nekovk.dll` and several test programs. The 32-bit driver is built only if the
script finds its i686 toolchain. Edit the `CC32` and `L` paths in the script to match your system.

To build the direct-driver variant as well, run `tools/wowbench/build-nekont.sh`. It writes its own copies of the binaries to
`tools/wowbench/build/`. The matching driver DLLs come from `gpu/build-nekovk.sh`, which also needs the 32-bit toolchain.

### 5. Create the Windows system tree

Pass the path of your LiberNT build output:

```bash
python3 mksysroot.py /path/to/LiberNT/output-Clang-amd64-debug
```

> [!CAUTION]
> This deletes and recreates `sysroot/c`. Do not keep anything of your own in it.

### 6. Try it

```bash
NT_QUIET=1 ./ntlayer "$PWD/sysroot" 'C:\windows\system32\cmd.exe' /c ver
```

### App manager (optional)

```bash
cmake -S manager -B manager/build -DCMAKE_BUILD_TYPE=Release
```

```bash
cmake --build manager/build
```

[`manager/tools/package-release.sh`](manager/tools/package-release.sh) bundles the manager, the binaries and the system tree into
a tarball.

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

The development log and [`PLAN.md`](PLAN.md) are raw working notes. Parts of them are out of date.

## License

NekoNT is licensed under the [GNU General Public License v3.0](LICENSE). Code taken from LiberNT keeps its own license headers;
see [`third_party/libernt-cmlib/README.NekoNT`](third_party/libernt-cmlib/README.NekoNT) for its origin and terms.

NekoNT is an independent project. It is not affiliated with or endorsed by Microsoft, Blizzard Entertainment, or the makers of
any other software named here. Product names are trademarks of their owners.
