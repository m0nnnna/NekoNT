/* More than 128 private heaps: each HeapCreate succeeds, the heap works, and GetProcessHeaps lists them all. With a fixed-size
   process heap list, heap 129 hit ASSERT(FALSE) in rtl heapuser.c and the thread spun in the assertion prompt forever (Teams'
   calling engine hung in EngineStart that way). See tests/manyheaps_run.sh. */
#include <windows.h>
#include <stdio.h>
#define N 400
int main(void)
{
    static HANDLE h[N], all[N + 64]; int fail = 0;
    for (int i = 0; i < N; i++) {
        h[i] = HeapCreate(0, 0, 0);
        if (!h[i]) { printf("FAIL HeapCreate #%d: %lu\n", i, GetLastError()); return 1; }
        int *p = HeapAlloc(h[i], 0, 64); if (!p) { printf("FAIL HeapAlloc #%d\n", i); return 1; } *p = i;
    }
    DWORD n = GetProcessHeaps(N + 64, all), found = 0;
    for (int i = 0; i < N; i++) for (DWORD j = 0; j < n; j++) if (all[j] == h[i]) { found++; break; }
    if (found == N) printf("PASS %d heaps created, all %d listed (of %lu)\n", N, N, n); else { printf("FAIL listed %lu of %d (total %lu)\n", found, N, n); fail = 1; }
    for (int i = 0; i < N; i += 2) HeapDestroy(h[i]);
    HANDLE again = HeapCreate(0, 0, 0);
    if (again && HeapAlloc(again, 0, 16)) printf("PASS heap after destroying half\n"); else { printf("FAIL heap after destroy\n"); fail = 1; }
    printf("SUMMARY %s\n", fail ? "FAIL" : "OK"); return fail;
}
