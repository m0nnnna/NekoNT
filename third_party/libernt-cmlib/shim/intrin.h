/* NekoNT shim: MSVC intrin.h subset used by mkhive.h on amd64. */
#pragma once
static inline unsigned char _BitScanForward64(unsigned long *i, unsigned long long m)
{ if (!m) return 0; *i = (unsigned long)__builtin_ctzll(m); return 1; }
static inline unsigned char _BitScanReverse64(unsigned long *i, unsigned long long m)
{ if (!m) return 0; *i = 63 - (unsigned long)__builtin_clzll(m); return 1; }
