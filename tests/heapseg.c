/* Heap segment growth and free cost (the Wow main thread spent ~85% in RtlpHeapSegmentFromAddress: one heap with >1200 small segments).
   Build: x86_64-w64-mingw32-gcc -O1 -mconsole -o heapseg.exe heapseg.c; copy to the wowtest C: and run C:\heapseg.exe [MB].
   Grows the process heap (or a private one with "priv") with mixed 32 B..96 KB blocks to <MB> (default 1024), counts its segments
   with HeapWalk, prints the reserve size of the first/last few, then times freeing every other block and reallocating it. */
#include <windows.h>
#include <stdio.h>
#include <stdlib.h>

static unsigned rnd(void) { static unsigned s = 12345; s = s * 1103515245u + 12345u; return s >> 8; }

int main(int argc, char **argv)
{
    int mb = argc > 1 ? atoi(argv[1]) : 1024, priv = argc > 2 && !strcmp(argv[2], "priv");
    HANDLE h = priv ? HeapCreate(0, 0, 0) : GetProcessHeap();
    size_t want = (size_t)mb << 20, tot = 0, n = 0, cap = 1 << 22;
    void **p = malloc(cap * sizeof *p);
    LARGE_INTEGER f, t0, t1, t2; QueryPerformanceFrequency(&f); QueryPerformanceCounter(&t0);
    while (tot < want && n < cap) { size_t sz = (rnd() % 8) ? 32 + rnd() % 2048 : 4096 + rnd() % (96 << 10); p[n] = HeapAlloc(h, 0, sz); if (!p[n]) break; tot += sz; n++; }
    QueryPerformanceCounter(&t1);
    PROCESS_HEAP_ENTRY e; e.lpData = NULL; int regs = 0; size_t rmin = ~(size_t)0, rmax = 0, rsum = 0;
    HeapLock(h);
    while (HeapWalk(h, &e)) if (e.wFlags & PROCESS_HEAP_REGION) {
        size_t r = (size_t)((char *)e.Region.lpLastBlock - (char *)e.lpData); regs++; rsum += r; if (r < rmin) rmin = r; if (r > rmax) rmax = r;
        if (regs <= 3 || regs % 200 == 0) printf("  region %d at %p reserve %zu KB\n", regs, e.lpData, r >> 10);
    }
    HeapUnlock(h);
    printf("%zu blocks, %zu MB in %.0f ms; %d segments (reserve min %zu KB max %zu KB avg %zu KB)\n", n, tot >> 20,
           (t1.QuadPart - t0.QuadPart) * 1000.0 / f.QuadPart, regs, rmin >> 10, rmax >> 10, regs ? (rsum / regs) >> 10 : 0);
    QueryPerformanceCounter(&t1);
    for (size_t i = 0; i < n; i += 2) HeapFree(h, 0, p[i]);
    for (size_t i = 0; i < n; i += 2) p[i] = HeapAlloc(h, 0, 32 + rnd() % 2048);
    QueryPerformanceCounter(&t2);
    printf("free+realloc %zu blocks: %.0f ms (%.2f us each)\n", n / 2, (t2.QuadPart - t1.QuadPart) * 1000.0 / f.QuadPart,
           (t2.QuadPart - t1.QuadPart) * 1e6 / f.QuadPart / (n / 2 ? n / 2 : 1));
    return 0;
}
