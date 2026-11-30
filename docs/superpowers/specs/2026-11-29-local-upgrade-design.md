# Upgrading the installed nekoNT on this computer, with rollback

## Why
The speed work exists only in the test build. In a back-to-back pair at the same view, the test build averaged 163.5 FPS against Proton's
170.8 (one run each). The installed nekoNT still uses the graphics bridge, which averaged about 48 FPS in an earlier run on another route.

## Goals
1. The installed nekoNT and the existing Windows environment get exactly the set the last benchmark ran with. Installed programs, settings,
   saves and the registry are not touched.
2. One command puts every file back as it was.
3. Nothing is installed that has not passed the tests as that exact set.

**Success:** from the manager, WoW logs `route: direct driver` and `user-mode timer on`, plays, and Battle.net starts and launches it as before.

**It has failed if:** rollback leaves any file different from before, user data changes, or a program that worked before stops working.

**Not in this work:** release packaging, upgrading other people's environments, a manager button for direct graphics, the manager program
itself, 32-bit direct graphics, shipping the `ntdll` patch in LiberNT's own build, committing to git.

## Approaches considered
| Approach | Trade-off |
|---|---|
| **A. Reversible upgrade of this computer (chosen by you)** | Small and easy to undo, and real use will inform the release work. Helps only you. |
| B. Full release support | Helps everyone, but needs packaging, environment upgrades, a manager option and testing on other systems. |

## What gets installed
Compared on 2026-11-29. `nekont` (the launcher) and `ntview-wl` are already identical.

| Where | Files |
|---|---|
| `~/.local/opt/nekont/bin/` | `ntlayer` (replaced), `ntgpu` (replaced), `ntlayer-direct` (new) |
| runtime **and** your Windows environment: `system32` | `ntdll.dll`, `nekovk.dll` |
| both: `SysWOW64` | `nekovk.dll` |
| both: `dxvk/x64` | `d3d8`, `d3d9`, `d3d10core`, `d3d11`, `d3d12`, `d3d12core`, `dxgi` (`.dll`): Proton-GE 11-15's, as benchmarked |

Updating only the install folder is not enough: neither the launcher nor the manager updates system files in an existing environment. The
runtime copy is updated too, so a new or reset environment gets the same set.

`ntlayer`, `ntlayer-direct`, both `nekovk.dll` and `ntdll.dll` match the hashes the last benchmark recorded. `ntgpu` was built with them
before that run. These builds include **all** uncommitted work, not only the speed changes: everything in the test build since the installed
copy was made. The Direct3D files apply to every program that uses them, not only WoW. 32-bit programs keep the 32-bit Direct3D files they
have now.

## Design
My proposal. One script, `tools/wowbench/upgrade-local.py`:

| Command | What it does |
|---|---|
| `stage` | Copies the files above into `tools/wowbench/build/upgrade-set/` with a manifest of SHA-256 hashes. It refuses if the five files recorded by the last benchmark (`results/20261129-203214-nekont/nekont-build.txt`) no longer match. Later rebuilds cannot change the set. |
| `install` | Checks the staged hashes, that no nekoNT program is running, and that each destination is a regular file (or, for `ntlayer-direct`, absent). Backs up every destination, then replaces each one atomically. |
| `status` | Says, per file, whether it is the new one, the previous one or something else. |
| `rollback` | Restores the backup and removes the added file. |

- **Backups** go to `~/.local/share/nekont/upgrade-backups/<time>/`. The list of what will change is written **before** the first change, so
  `rollback` also repairs an install that was interrupted.
- **Rollback keeps later changes:** if a file is no longer what `install` put there (something else changed it since), rollback names it and
  changes nothing until you pass `--force`.
- `install` refuses while an earlier install has not been rolled back, so the first backup is never overwritten by a backup of new files.
- `install` and `rollback` are run **by you**. I test them only on throwaway copies, through `--install-root` and `--data-root` options.
- The script never edits your settings.

### Your settings (two changes, made by you in the manager)
1. **Extra environment:** add `NT_DIRECT=Wow.exe`. Without it everything stays on the bridge.
2. **Turn off "Verbose logging (slower)".** It is on now. Every benchmark ran with it off. Leaving it on does not break anything; how much
   speed it costs is not measured.

The manager's frame pacing stays as it is. Benchmarks turned pacing off (`NT_VKPACE=0`), so in normal play frame rates may be limited to
about the screen's refresh rate.

### Turning parts off without rolling back
- Remove `NT_DIRECT=Wow.exe`: WoW uses the bridge again.
- Add `NT_NOUSERQPC=1`: the user-mode timer is off.

## Before installing: checks on the staged set
Run against the staged files, in throwaway environments built from a copy of the installed runtime with the staged files put in:
- Timer tests (`tests/qpc_run.sh`), processor tests (`tests/affinity_run.sh`) and the graphics tests, direct and bridge. The bridge's slow
  exit is the one known failure.
- The graphics tests with the new Direct3D files in the environment.
- **Rehearsal:** copy the install folder and an environment made from the old runtime; `install` into the copies; run a test program through
  the copied launcher (it honours `XDG_DATA_HOME`); `rollback`; every file in both copies must hash as before. Interrupt an install part way
  and roll back. Change one installed file and check rollback refuses.

## After installing
`status` shows every file new. You start Battle.net from the manager, play, and tell me; I read the log for the two lines under Success. No
benchmark is needed.

## Risks
- **Longer use is untested.** Test sessions lasted minutes. Crashes or freezes may appear in longer play. Rollback is the way back.
- **Other programs** now run on the new builds and Direct3D files. Only the test programs, Battle.net and WoW have been tried with them.
- **Anti-cheat:** daily use is more exposure than test sessions. How WoW's protection treats the new `ntdll` or nekoNT's existing in-memory
  patches over time is unknown. Rollback cannot undo action taken against your account.
