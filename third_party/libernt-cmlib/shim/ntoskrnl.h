/* NekoNT shim: lets ntos/config/cmbigdata.c build against host-mode cmlib. */
#pragma once
#include "mkhive.h"
#define _In_reads_bytes_(x)
#define _In_reads_bytes_opt_(x)
#define _Out_writes_bytes_(x)
#define _Out_writes_bytes_opt_(x)
#define PagedPool 1
#define TAG_CM 0
#define ExAllocatePoolZero(t, n, tag) calloc(1, (n))
VOID NTAPI ExFreePool(IN PVOID p);
