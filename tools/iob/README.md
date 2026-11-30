# I/O and thread test helpers

Run from anywhere; scripts find the repo from their own location. Scratch output goes to `/tmp/iob` (override with `IOB_OUT`).

- `build.sh`: build `./ntlayer` (needs `cmlib.o` in the repo root).
- `regress.sh <binary>`: run the console tests in `tests/*.exe`; compare the output with `reg.base`:
  `sh tools/iob/regress.sh ./ntlayer > /tmp/reg.new; diff tools/iob/reg.base /tmp/reg.new`
  The baseline counts lines matching "fail", so some entries are non-zero. It records current behaviour, not all-pass.
- `bench.sh <runs> <binary>...`: interleaved `iobench` runs, median ops/s. Build `tests/iobench.exe` first.
- `evict.py`: drives the page-cache eviction steps of `tests/batonio.c`:

      x86_64-w64-mingw32-gcc -O2 -o tests/batonio.exe tests/batonio.c
      cp tests/batonio.exe sysroot/c/
      NT_QUIET=1 timeout 500 ./ntlayer $PWD/sysroot 'C:\batonio.exe' 2>/dev/null | tr -d '\r' | python3 -I tools/iob/evict.py sysroot/c/bio_a.bin
      rm sysroot/c/batonio.exe

- `an.py <perf script output>`: summarise a perf profile of ntlayer.
- `tests/suspend.c` (SuspendThread) is built and run like `batonio`, without `evict.py`.

Do not run `mksysroot.py` or `tests/npp.sh` as part of testing: both delete `sysroot/c`.
