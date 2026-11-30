/* disk I/O outside ntlayer's baton: data integrity, file position, close during I/O, and progress of other threads */
#include <windows.h>
#include <stdio.h>
#include <stdlib.h>
#define NT 8
#define NREC 400
#define REC 16384
static int fails;
#define CHECK(x, ...) do { if (!(x)) { if (fails++ < 20) { printf("FAIL line %d: ", __LINE__); printf(__VA_ARGS__); printf("\n"); } } } while (0)
static HANDLE shared; static volatile LONG seen[NT * NREC];
static HANDLE opn(const char *p, DWORD disp, DWORD flags) { return CreateFileA(p, GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, 0, disp, flags, 0); }
static DWORD WINAPI wr(void *a) { int t = (int)(INT_PTR)a; static __thread DWORD b[REC / 4]; DWORD n;
    for (int i = 0; i < NREC; i++) { for (int k = 0; k < REC / 4; k++) b[k] = t * NREC + i; CHECK(WriteFile(shared, b, REC, &n, 0) && n == REC, "write %lu", GetLastError()); } return 0; }
static DWORD WINAPI rd(void *a) { static __thread DWORD b[REC / 4]; DWORD n;
    for (;;) { if (!ReadFile(shared, b, REC, &n, 0) || !n) break; CHECK(n == REC && b[0] < NT * NREC && b[0] == b[REC / 4 - 1], "torn read n=%lu %lu/%lu", n, b[0], b[REC / 4 - 1]); if (b[0] < NT * NREC) InterlockedIncrement(&seen[b[0]]); } return 0; }
static void run(LPTHREAD_START_ROUTINE f) { HANDLE th[NT]; for (int i = 0; i < NT; i++) th[i] = CreateThread(0, 0, f, (void *)(INT_PTR)i, 0, 0); WaitForMultipleObjects(NT, th, 1, INFINITE); for (int i = 0; i < NT; i++) CloseHandle(th[i]); }

#define BIG (256u << 20)
static BYTE *big; static volatile LONG stop, bigdone;
static DWORD WINAPI bigrd(void *a) { while (!stop) { DWORD n = 0; SetFilePointer(shared, 0, 0, 0); CHECK(ReadFile(shared, big, BIG, &n, 0) && n == BIG, "big read n=%lu err=%lu", n, GetLastError()); CHECK(big[0] == 0x5a && big[BIG - 1] == 0x5a, "big data"); InterlockedIncrement(&bigdone); } return 0; }

static HANDLE victim; static volatile LONG inread, cl_ok, cl_bad;
static DWORD WINAPI closrd(void *a) { BYTE *b = a; DWORD n = 0; InterlockedExchange(&inread, 1); OVERLAPPED o = {0};
    if (ReadFile(victim, b, 32u << 20, &n, &o)) { CHECK(n == (32u << 20) && b[0] == 0x5a && b[n - 1] == 0x5a, "closed-handle read returned wrong data n=%lu %02x", n, b[0]); InterlockedIncrement(&cl_ok); } else InterlockedIncrement(&cl_bad); return 0; }

#define SREC 12288
#define SN 2000
static volatile LONG sseen[SN];
static DWORD WINAPI srd(void *a) { DWORD b[SREC / 4]; DWORD n;
    for (;;) { if (!ReadFile(shared, b, SREC, &n, 0) || !n) break; CHECK(n == SREC && b[0] < SN && b[0] == b[SREC / 4 - 1] && b[0] == b[SREC / 8], "small torn n=%lu %lu/%lu", n, b[0], b[SREC / 4 - 1]); if (b[0] < SN) InterlockedIncrement(&sseen[b[0]]); } return 0; }
static HANDLE volatile rv; static volatile LONG rstop, rok, rbad;
static DWORD WINAPI racerd(void *a) { int t = (int)(INT_PTR)a; BYTE b[4096]; DWORD n;
    while (!rstop) { HANDLE h = rv; BOOL ok; if (t & 1) { OVERLAPPED o = {0}; o.Offset = (rand() % 64) * 4096; ok = ReadFile(h, b, 4096, &n, &o); } else { ok = ReadFile(h, b, 512, &n, 0); if (ok && !n) { SetFilePointer(h, 0, 0, 0); continue; } }
        if (ok) { CHECK(n && b[0] == 0x77 && b[n - 1] == 0x77, "read through a recycled handle: n=%lu %02x", n, b[0]); InterlockedIncrement(&rok); } else InterlockedIncrement(&rbad); } return 0; }
static void fill(const char *p, int c, DWORD len) { HANDLE h = opn(p, CREATE_ALWAYS, 0); static BYTE b[65536]; memset(b, c, sizeof b); DWORD n; for (DWORD o = 0; o < len; o += sizeof b) WriteFile(h, b, sizeof b, &n, 0); CloseHandle(h); }

static volatile LONG spins[NT];
static DWORD WINAPI spinrd(void *a) { int t = (int)(INT_PTR)a; BYTE b[4096]; DWORD n; HANDLE h = opn("C:\\bio_r.bin", OPEN_EXISTING, 0);
    for (;;) { if (!ReadFile(h, b, 4096, &n, 0) || !n) SetFilePointer(h, 0, 0, 0); else { CHECK(b[0] == 0x77, "spin data"); InterlockedIncrement(&spins[t]); } } return 0; }

int main(void)
{
    DWORD n, t0;
    /* 1: concurrent writes and reads through one synchronous handle's position */
    for (int round = 0; round < 3; round++) {
        shared = opn("C:\\bio_a.bin", CREATE_ALWAYS, 0); run(wr);
        CHECK(GetFileSize(shared, 0) == NT * NREC * REC, "size %lu", GetFileSize(shared, 0));
        if (round) { FlushFileBuffers(shared); printf("evict %d\n", round); fflush(stdout); Sleep(2000); }   /* the host script drops the file from the page cache here */
        memset((void *)seen, 0, sizeof seen); SetFilePointer(shared, 0, 0, 0); run(rd);
        for (int i = 0; i < NT * NREC; i++) CHECK(seen[i] == 1, "record %d seen %ld times", i, seen[i]);
        CloseHandle(shared);
    }
    puts("shared position: done");
    /* 2: explicit offset on a synchronous handle moves the position, also seen through a duplicate */
    shared = opn("C:\\bio_a.bin", OPEN_EXISTING, 0); { HANDLE d; DuplicateHandle(GetCurrentProcess(), shared, GetCurrentProcess(), &d, 0, 0, DUPLICATE_SAME_ACCESS);
        BYTE b[100]; OVERLAPPED o = {0}; o.Offset = 5000; CHECK(ReadFile(shared, b, 100, &n, &o) && n == 100, "off read"); CHECK(SetFilePointer(shared, 0, 0, FILE_CURRENT) == 5100, "pos %lu", SetFilePointer(shared, 0, 0, FILE_CURRENT));
        o.Offset = 9000; CHECK(WriteFile(d, b, 100, &n, &o) && n == 100, "off write"); CHECK(SetFilePointer(shared, 0, 0, FILE_CURRENT) == 9100, "dup pos %lu", SetFilePointer(shared, 0, 0, FILE_CURRENT));
        o.Offset = NT * NREC * REC; CHECK(!ReadFile(shared, b, 100, &n, &o) && GetLastError() == ERROR_HANDLE_EOF, "eof err %lu", GetLastError()); CloseHandle(d); } CloseHandle(shared);
    puts("offsets: done");
    /* 3: overlapped handle + completion port */
    shared = opn("C:\\bio_a.bin", OPEN_EXISTING, FILE_FLAG_OVERLAPPED); { HANDLE port = CreateIoCompletionPort(shared, 0, 7, 0); static BYTE b[64][4096]; static OVERLAPPED o[64];
        for (int i = 0; i < 64; i++) { o[i].Offset = i * 4096; BOOL ok = ReadFile(shared, b[i], 4096, 0, &o[i]); CHECK(ok || GetLastError() == ERROR_IO_PENDING, "ovl %lu", GetLastError()); }
        for (int i = 0; i < 64; i++) { ULONG_PTR key = 0; OVERLAPPED *po = 0; BOOL ok = GetQueuedCompletionStatus(port, &n, &key, &po, 5000); CHECK(ok && key == 7 && n == 4096, "iocp %d ok=%d n=%lu", i, ok, n); if (!ok) break; } CloseHandle(port); } CloseHandle(shared);
    puts("overlapped: done");
    /* 4: close (and reuse the slot) while another thread reads */
    big = VirtualAlloc(0, BIG, MEM_COMMIT, PAGE_READWRITE); memset(big, 0x5a, BIG);
    shared = opn("C:\\bio_big.bin", CREATE_ALWAYS, 0); CHECK(WriteFile(shared, big, BIG, &n, 0) && n == BIG, "big write");
    { HANDLE other = opn("C:\\bio_other.bin", CREATE_ALWAYS, 0); memset(big, 0x11, 32u << 20); WriteFile(other, big, 32u << 20, &n, 0); CloseHandle(other); }
    { BYTE *b = VirtualAlloc(0, 32u << 20, MEM_COMMIT, PAGE_READWRITE);
      for (int i = 0; i < 100; i++) { victim = opn("C:\\bio_big.bin", OPEN_EXISTING, 0); inread = 0; memset(b, 0, 32u << 20); HANDLE th = CreateThread(0, 0, closrd, b, 0, 0); while (!inread) SwitchToThread(); for (volatile int s = 0; s < (i % 20) * 3000; s++); CloseHandle(victim); HANDLE o = opn("C:\\bio_other.bin", OPEN_EXISTING, 0); WaitForSingleObject(th, INFINITE); CloseHandle(th); CloseHandle(o); } }
    printf("close during read: done (%ld completed, %ld invalid)\n", cl_ok, cl_bad);
    /* 5: other threads keep running syscalls while one thread does large reads */
    memset(big, 0, BIG); { HANDLE th = CreateThread(0, 0, bigrd, 0, 0, 0); LARGE_INTEGER f, a, b; QueryPerformanceFrequency(&f); double worst = 0; long calls = 0, over = 0; t0 = GetTickCount();
      while (GetTickCount() - t0 < 5000 || bigdone < 5) { QueryPerformanceCounter(&a); GetFileAttributesA("C:\\bio_other.bin"); QueryPerformanceCounter(&b); double ms = (b.QuadPart - a.QuadPart) * 1000.0 / f.QuadPart; if (ms > worst) worst = ms; if (ms > 10) over++; calls++; }
      stop = 1; WaitForSingleObject(th, INFINITE); printf("progress: %ld big reads, %ld other syscalls, worst %.1f ms, %ld over 10 ms\n", bigdone, calls, worst, over); }
    CloseHandle(shared); DeleteFileA("C:\\bio_a.bin"); DeleteFileA("C:\\bio_big.bin"); DeleteFileA("C:\\bio_other.bin");
    /* 6: many small reads at the shared position, with parts of the file out of the page cache */
    for (int round = 0; round < 6; round++) {
        shared = opn("C:\\bio_a.bin", CREATE_ALWAYS, 0); { static DWORD b[SREC / 4]; for (int i = 0; i < SN; i++) { for (int k = 0; k < SREC / 4; k++) b[k] = i; WriteFile(shared, b, SREC, &n, 0); } }
        if (round) { FlushFileBuffers(shared); printf("evict %d\n", 10 + round); fflush(stdout); Sleep(500); }
        memset((void *)sseen, 0, sizeof sseen); SetFilePointer(shared, 0, 0, 0); run(srd);
        for (int i = 0; i < SN; i++) CHECK(sseen[i] == 1, "small record %d seen %ld times", i, sseen[i]);
        /* arm, then move the position through a duplicate and through SetFilePointer */
        { DWORD v[SREC / 4]; SetFilePointer(shared, 3 * SREC, 0, 0); for (int i = 3; i < 200; i++) CHECK(ReadFile(shared, v, SREC, &n, 0) && n == SREC && v[0] == (DWORD)i, "seq %d got %lu", i, v[0]);
          HANDLE d; DuplicateHandle(GetCurrentProcess(), shared, GetCurrentProcess(), &d, 0, 0, DUPLICATE_SAME_ACCESS);
          for (int i = 200; i < 400; i++) CHECK(ReadFile(i & 1 ? d : shared, v, SREC, &n, 0) && n == SREC && v[0] == (DWORD)i, "dup seq %d got %lu", i, v[0]);
          CHECK(SetFilePointer(d, 0, 0, FILE_CURRENT) == 400 * SREC, "dup position"); CloseHandle(d);
          CHECK(ReadFile(shared, v, SREC, &n, 0) && v[0] == 400, "after dup close %lu", v[0]); }
        CloseHandle(shared);
    }
    puts("small shared reads: done");
    /* 7: small reads racing CloseHandle + reopening, with another file taking over the handle value in between */
    fill("C:\\bio_r.bin", 0x77, 1u << 20); fill("C:\\bio_x.bin", 0x33, 1u << 20);
    { rv = opn("C:\\bio_r.bin", OPEN_EXISTING, 0); HANDLE th[NT]; for (int i = 0; i < NT; i++) th[i] = CreateThread(0, 0, racerd, (void *)(INT_PTR)i, 0, 0);
      long rounds = 0; t0 = GetTickCount(); HANDLE parked[4]; int np = 0;
      while (GetTickCount() - t0 < 8000) { HANDLE old = rv; for (volatile int s = 0; s < (rounds % 30) * 1000; s++); CloseHandle(old);
          HANDLE x = opn("C:\\bio_r.bin", OPEN_EXISTING, 0); rv = x; parked[np++] = opn("C:\\bio_r.bin", OPEN_EXISTING, 0); if (np == 4) while (np) CloseHandle(parked[--np]); rounds++; }
      rstop = 1; WaitForMultipleObjects(NT, th, 1, INFINITE); while (np) CloseHandle(parked[--np]); CloseHandle(rv);
      printf("close/reopen race: done (%ld rounds, %ld reads ok, %ld failed)\n", rounds, rok, rbad); }
    DeleteFileA("C:\\bio_a.bin"); DeleteFileA("C:\\bio_r.bin"); DeleteFileA("C:\\bio_x.bin");
    /* 8: terminate threads that do nothing but cached reads; bad buffers */
    fill("C:\\bio_r.bin", 0x77, 1u << 20);
    { HANDLE th[NT]; for (int i = 0; i < NT; i++) th[i] = CreateThread(0, 0, spinrd, (void *)(INT_PTR)i, 0, 0); Sleep(300);
      for (int i = 0; i < NT; i++) TerminateThread(th[i], 0); CHECK(WaitForMultipleObjects(NT, th, 1, 5000) == WAIT_OBJECT_0, "terminate readers"); }
    { HANDLE h = opn("C:\\bio_r.bin", OPEN_EXISTING, 0); BYTE b[4096]; DWORD m; CHECK(ReadFile(h, b, 4096, &m, 0) && m == 4096, "arm");
      void *na = VirtualAlloc(0, 4096, MEM_COMMIT, PAGE_NOACCESS); BOOL ok = ReadFile(h, na, 4096, &m, 0); DWORD e = GetLastError();
      printf("bad buffer: ok=%d err=%lu pos=%lu\n", ok, ok ? 0 : e, SetFilePointer(h, 0, 0, FILE_CURRENT));
      CHECK(!ok && e == ERROR_NOACCESS && SetFilePointer(h, 0, 0, FILE_CURRENT) == 4096, "read into PAGE_NOACCESS");
      { OVERLAPPED o = {0}; o.Offset = 8192; ok = ReadFile(h, na, 4096, &m, &o); CHECK(!ok && GetLastError() == ERROR_NOACCESS, "read at offset into PAGE_NOACCESS ok=%d err=%lu", ok, GetLastError()); SetFilePointer(h, 4096, 0, 0); }
      CHECK(ReadFile(h, b, 4096, &m, 0) && m == 4096 && b[0] == 0x77, "read after bad buffer"); CloseHandle(h); }
    DeleteFileA("C:\\bio_r.bin"); puts("terminate: done");
    printf("batonio: %s (%d failures)\n", fails ? "FAIL" : "PASS", fails); return !!fails;
}
