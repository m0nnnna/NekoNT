/* vmbench: WoW64 virtual-memory micro benchmark (Session 8p). Mimics an area load of a 32-bit game: many live allocations below 2GB,
   then timed VirtualAlloc/VirtualFree, MapViewOfFile/UnmapViewOfFile (pagefile and file backed) and a VirtualQuery walk.
   Prints per-op microseconds and VMB_LEAK (views still mapped after UnmapViewOfFile; Windows: 0). Build: gpu/build.sh (32-bit) or mingw (64-bit). */
#include <windows.h>
#include <stdio.h>
static double now_us(void) { static LARGE_INTEGER f; LARGE_INTEGER c; if (!f.QuadPart) QueryPerformanceFrequency(&f); QueryPerformanceCounter(&c); return (double)c.QuadPart * 1e6 / (double)f.QuadPart; }
int main(int argc, char **argv)
{
    setvbuf(stdout, NULL, _IONBF, 0);
    int nlive = argc > 1 ? atoi(argv[1]) : 3000, nops = argc > 2 ? atoi(argv[2]) : 2000;
    static void *live[20000]; int nl = 0; double t0, t1;
    /* 1: fragmented live set (every third region freed again) */
    t0 = now_us();
    for (int i = 0; i < nlive && nl < 20000; i++) { void *p = VirtualAlloc(NULL, 0x10000 * (1 + i % 7), MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE); if (p) { *(volatile char *)p = 1; live[nl++] = p; } }
    for (int i = 0; i < nl; i += 3) { VirtualFree(live[i], 0, MEM_RELEASE); live[i] = NULL; }
    t1 = now_us(); printf("VMB_SETUP live=%d %.1f us/op\n", nl, (t1 - t0) / (nlive + nl / 3));
    /* 2: alloc/free churn on top of it */
    static void *tmp[64]; t0 = now_us();
    for (int i = 0; i < nops; i++) { int k = i % 64; if (tmp[k]) VirtualFree(tmp[k], 0, MEM_RELEASE); tmp[k] = VirtualAlloc(NULL, 0x10000u << (i % 6), MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE); }
    t1 = now_us(); printf("VMB_ALLOC %.1f us/op\n", (t1 - t0) / nops);
    for (int k = 0; k < 64; k++) if (tmp[k]) VirtualFree(tmp[k], 0, MEM_RELEASE);
    /* 3: section views (pagefile backed and file backed), map + unmap */
    HANDLE ms = CreateFileMappingA(INVALID_HANDLE_VALUE, NULL, PAGE_READWRITE, 0, 0x100000, NULL);
    char path[MAX_PATH]; GetTempPathA(MAX_PATH, path); strcat(path, "vmbench.dat");
    HANDLE fh = CreateFileA(path, GENERIC_READ | GENERIC_WRITE, 0, NULL, CREATE_ALWAYS, FILE_ATTRIBUTE_TEMPORARY, NULL); DWORD wr;
    static char blk[0x10000]; for (int i = 0; i < 16; i++) WriteFile(fh, blk, sizeof blk, &wr, NULL);
    HANDLE fs = CreateFileMappingA(fh, NULL, PAGE_READONLY, 0, 0, NULL);
    int leak = 0, fail = 0; t0 = now_us();
    for (int i = 0; i < nops; i++) {
        void *v = (i & 1) ? MapViewOfFile(fs, FILE_MAP_READ, 0, 0, 0) : MapViewOfFile(ms, FILE_MAP_WRITE, 0, 0, 0);
        if (!v) { fail++; continue; }
        volatile char c = *(volatile char *)v; (void)c;
        UnmapViewOfFile(v);
        MEMORY_BASIC_INFORMATION mbi; if (VirtualQuery(v, &mbi, sizeof mbi) && mbi.State != MEM_FREE) leak++;
    }
    t1 = now_us(); printf("VMB_VIEW %.1f us/op fail=%d\n", (t1 - t0) / nops, fail); printf("VMB_LEAK %d\n", leak);
    CloseHandle(fs); CloseHandle(fh); CloseHandle(ms); DeleteFileA(path);
    /* 4: VirtualQuery walk of the low 2GB */
    int nreg = 0; t0 = now_us();
    for (char *a = (char *)0x10000; (ULONG_PTR)a < 0x7fff0000;) { MEMORY_BASIC_INFORMATION mbi; if (!VirtualQuery(a, &mbi, sizeof mbi) || !mbi.RegionSize) break; nreg++; a = (char *)mbi.BaseAddress + mbi.RegionSize; }
    t1 = now_us(); printf("VMB_QUERY regions=%d %.1f us/op\n", nreg, (t1 - t0) / (nreg ? nreg : 1));
    printf("VMB_DONE\n");
    return 0;
}
