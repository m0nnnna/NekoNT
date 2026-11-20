/* NekoNT glue API over the vendored LiberNT hive engine (regcm.c).
   Plain C types only: ntlayer.c has a 4-byte wchar_t, the engine a 2-byte WCHAR.
   Names are UTF-16 with a byte length; paths are ASCII "\Registry\...".
   Return values are NTSTATUS codes. */
#pragma once
#include <stdint.h>

typedef struct { void *hive; unsigned cell; } rk_t;
extern unsigned rk_gen;   /* bumped on every key delete; handles re-resolve their path when it changes */

int rk_init(const char *hivedir);   /* mount system/software/default/sam/security; returns how many came from files */
int rk_open(const char *path, int create, int *created, rk_t *out);
void rk_canon(char *path, unsigned sz);   /* rewrite registry-link prefixes (CurrentControlSet, Wow6432Node\Classes, ...) to their targets */
int rk_valid(rk_t k);
/* tail = last path component, used as the name of hive root keys (whose stored name is "$$$PROTO.HIV") */
int rk_query_key(rk_t k, int cls, void *buf, unsigned len, unsigned *res, const char *tail);
int rk_enum_key(rk_t k, unsigned idx, int cls, void *buf, unsigned len, unsigned *res);
int rk_query_value(rk_t k, const uint16_t *name, unsigned nbytes, int cls, void *buf, unsigned len, unsigned *res);
int rk_enum_value(rk_t k, unsigned idx, int cls, void *buf, unsigned len, unsigned *res);
int rk_set_value(rk_t k, const uint16_t *name, unsigned nbytes, unsigned type, const void *data, unsigned dlen);
int rk_delete_value(rk_t k, const uint16_t *name, unsigned nbytes);
int rk_delete_key(rk_t k);
int rk_counts(rk_t k, unsigned *subkeys, unsigned *values);
