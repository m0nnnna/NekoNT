/* Placeholders (VirtualAlloc2 MEM_RESERVE_PLACEHOLDER / MEM_REPLACE_PLACEHOLDER, VirtualFree MEM_PRESERVE_PLACEHOLDER / MEM_COALESCE_PLACEHOLDERS)
   and the 64 KB allocation granularity of unplaced reservations and views.
   Chromium reserves address space with placeholders. ntlayer used to unmap on a split, place thread stacks in the hole, and unmap those
   live stacks on the coalesce (Teams' WebView2 renderer died). It also returned 4 KB-aligned reservations and views.
   usage: placeholder.exe <out.txt>; writes "PLACEHOLDER OK" or the first failure. */
#include <windows.h>
#include <stdio.h>

#ifndef MEM_RESERVE_PLACEHOLDER
#define MEM_RESERVE_PLACEHOLDER 0x00040000
#define MEM_REPLACE_PLACEHOLDER 0x00004000
#define MEM_PRESERVE_PLACEHOLDER 0x00000002
#define MEM_COALESCE_PLACEHOLDERS 0x00000001
#endif

typedef PVOID (WINAPI *va2_t)(HANDLE, PVOID, SIZE_T, ULONG, ULONG, void *, ULONG);
static FILE *out;
static int fails;
#define FAIL(...) do { fprintf(out, "FAIL "); fprintf(out, __VA_ARGS__); fprintf(out, "\n"); fails++; } while (0)

static HANDLE go;
static DWORD WINAPI worker(void *arg)
{
    volatile char buf[0x8000];   /* touch the stack before and after the coalesce */
    for (unsigned i = 0; i < sizeof buf; i += 0x1000) buf[i] = (char)i;
    WaitForSingleObject(go, INFINITE);
    unsigned s = 0; for (unsigned i = 0; i < sizeof buf; i += 0x1000) s += (unsigned char)buf[i];
    *(unsigned *)arg = s + 1;
    return 0;
}

int main(int argc, char **argv)
{
    out = fopen(argc > 1 ? argv[1] : "placeholder.txt", "w"); if (!out) return 1;
    va2_t va2 = (va2_t)GetProcAddress(GetModuleHandleW(L"kernelbase.dll"), "VirtualAlloc2");
    if (!va2) { FAIL("no VirtualAlloc2"); goto done; }

    /* 1. unplaced reservations and views start on 64 KB */
    for (int i = 0; i < 48; i++) {
        SIZE_T sz = 0x1000 * (1 + i % 7);
        void *p = VirtualAlloc(NULL, sz, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
        if (!p) { FAIL("VirtualAlloc %#zx", sz); break; }
        if ((ULONG_PTR)p & 0xffff) FAIL("VirtualAlloc(%#zx) = %p, not on 64 KB", sz, p);
        VirtualFree(p, 0, MEM_RELEASE);
    }
    HANDLE sec = CreateFileMappingW(INVALID_HANDLE_VALUE, NULL, PAGE_READWRITE, 0, 0x3000, NULL);
    for (int i = 0; sec && i < 32; i++) {
        void *v = MapViewOfFile(sec, FILE_MAP_WRITE, 0, 0, 0x1000 * (1 + i % 3));
        if (!v) { FAIL("MapViewOfFile"); break; }
        if ((ULONG_PTR)v & 0xffff) FAIL("MapViewOfFile = %p, not on 64 KB", v);
        UnmapViewOfFile(v);
    }
    if (sec) CloseHandle(sec);

    /* 2. a split placeholder stays reserved */
    const SIZE_T total = 16 << 20, piece = 1 << 20;
    char *ph = va2(GetCurrentProcess(), NULL, total, MEM_RESERVE | MEM_RESERVE_PLACEHOLDER, PAGE_NOACCESS, NULL, 0);
    if (!ph) { FAIL("VirtualAlloc2 placeholder: %lu", GetLastError()); goto done; }
    if (!VirtualFree(ph, piece, MEM_RELEASE | MEM_PRESERVE_PLACEHOLDER)) FAIL("split: %lu", GetLastError());
    if (va2(GetCurrentProcess(), ph + piece, piece, MEM_RESERVE | MEM_COMMIT | MEM_REPLACE_PLACEHOLDER, PAGE_READWRITE, NULL, 0))
        FAIL("replaced a range that is not one placeholder");
    go = CreateEventW(NULL, TRUE, FALSE, NULL);
    HANDLE th[6]; unsigned res[6] = { 0 };
    for (int i = 0; i < 6; i++) {
        th[i] = CreateThread(NULL, 0x100000, worker, &res[i], STACK_SIZE_PARAM_IS_A_RESERVATION, NULL);
        if (!th[i]) { FAIL("CreateThread"); goto done; }
    }
    void *blk[64];
    for (int i = 0; i < 64; i++) {
        blk[i] = VirtualAlloc(NULL, 0x10000 << (i % 5), MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
        if ((char *)blk[i] >= ph && (char *)blk[i] < ph + total) FAIL("VirtualAlloc placed %p inside the placeholder %p..%p", blk[i], ph, ph + total);
    }

    /* 3. replace, give back, coalesce: no memory outside the placeholder may go */
    char *a = va2(GetCurrentProcess(), ph, piece, MEM_RESERVE | MEM_COMMIT | MEM_REPLACE_PLACEHOLDER, PAGE_READWRITE, NULL, 0);
    if (a != ph) FAIL("replace placeholder: %p, %lu", a, GetLastError());
    else { memset(a, 0x5a, piece); if (a[piece - 1] != 0x5a) FAIL("replaced memory"); }
    if (!VirtualFree(ph, piece, MEM_RELEASE | MEM_PRESERVE_PLACEHOLDER)) FAIL("give back: %lu", GetLastError());
    if (!VirtualFree(ph, total, MEM_RELEASE | MEM_COALESCE_PLACEHOLDERS)) FAIL("coalesce: %lu", GetLastError());
    SetEvent(go);
    for (int i = 0; i < 6; i++) { if (WaitForSingleObject(th[i], 10000) != WAIT_OBJECT_0) FAIL("thread %d did not finish", i); else if (!res[i]) FAIL("thread %d result", i); }
    for (int i = 0; i < 64; i++) if (blk[i]) { memset(blk[i], 1, 0x10000); VirtualFree(blk[i], 0, MEM_RELEASE); }
    if (!VirtualFree(ph, 0, MEM_RELEASE)) FAIL("release: %lu", GetLastError());

done:
    if (!fails) fprintf(out, "PLACEHOLDER OK\n");
    fclose(out);
    return fails != 0;
}
