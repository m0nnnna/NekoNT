# LiberNT patches

Small fixes NekoNT needs on top of upstream LiberNT (https://github.com/LiberNT/LiberNT), kept as patches instead of a fork.
Run `./apply.sh [path/to/LiberNT]` after checking out / updating LiberNT and before building it (idempotent).

- 0001-wininet-connect-nonblocking: wininet's connect() used FIONBIO inverted (from the Wine sync), so the connect timeout was never applied and
  quitting WoW with an unreachable host waited ~127 s. Drop this patch if upstream takes the fix.
