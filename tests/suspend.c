/* SuspendThread / ResumeThread on threads that are already running */
#include <windows.h>
#include <stdio.h>
#include <stdlib.h>
static int fails;
#define CHECK(x, ...) do { if (!(x)) { fails++; printf("FAIL line %d: ", __LINE__); printf(__VA_ARGS__); printf("\n"); fflush(stdout); } } while (0)

static volatile LONG stop, ticks[16];
enum { SPIN, FILEIO, QPC, SLOWSYS, NKIND };
static const char *kname[NKIND] = { "user-mode spin", "cached ReadFile", "QueryPerformanceCounter", "GetFileAttributes" };
static DWORD WINAPI worker(void *a)
{
    int kind = (int)(INT_PTR)a & 0xff, slot = (int)(INT_PTR)a >> 8; BYTE b[4096]; DWORD n; LARGE_INTEGER q;
    HANDLE h = CreateFileA("C:\\susp_r.bin", GENERIC_READ, FILE_SHARE_READ, 0, OPEN_EXISTING, 0, 0);
    while (!stop) {
        if (kind == FILEIO) { if (!ReadFile(h, b, sizeof b, &n, 0) || !n) SetFilePointer(h, 0, 0, 0); }
        else if (kind == QPC) QueryPerformanceCounter(&q);
        else if (kind == SLOWSYS) GetFileAttributesA("C:\\susp_r.bin");
        ticks[slot]++;
    }
    CloseHandle(h); return 0;
}
/* 1 = the counter did not move while the thread was suspended */
static int frozen(int slot, int ms) { LONG a = ticks[slot]; Sleep(ms); return ticks[slot] == a; }
static int moves(int slot) { LONG a = ticks[slot]; for (int i = 0; i < 500; i++) { if (ticks[slot] != a) return 1; Sleep(2); } return 0; }

static volatile LONG selfstep;
static DWORD WINAPI selfsusp(void *a) { InterlockedExchange(&selfstep, 1); DWORD p = SuspendThread(GetCurrentThread()); InterlockedExchange(&selfstep, p == 0 ? 2 : 100); return 0; }
static HANDLE ev;
static volatile LONG waitstep;
static DWORD WINAPI waiter(void *a) { InterlockedExchange(&waitstep, 1); WaitForSingleObject(ev, INFINITE); InterlockedExchange(&waitstep, 2); return 0; }

/* stress: workers take guest locks (heap, critical section) while being suspended at random points */
static CRITICAL_SECTION cs;
static DWORD WINAPI churn(void *a)
{
    int slot = (int)(INT_PTR)a; BYTE b[512]; DWORD n; LARGE_INTEGER q;
    HANDLE h = CreateFileA("C:\\susp_r.bin", GENERIC_READ, FILE_SHARE_READ, 0, OPEN_EXISTING, 0, 0);
    while (!stop) {
        void *p = HeapAlloc(GetProcessHeap(), 0, 16 + (ticks[slot] & 1023)); HeapFree(GetProcessHeap(), 0, p);
        EnterCriticalSection(&cs); LeaveCriticalSection(&cs);
        QueryPerformanceCounter(&q);
        if (!ReadFile(h, b, sizeof b, &n, 0) || !n) SetFilePointer(h, 0, 0, 0);
        if (!(ticks[slot] & 63)) Sleep(0);
        ticks[slot]++;
    }
    CloseHandle(h); return 0;
}

int main(void)
{
    setvbuf(stdout, 0, _IONBF, 0);
    { HANDLE h = CreateFileA("C:\\susp_r.bin", GENERIC_WRITE, 0, 0, CREATE_ALWAYS, 0, 0); static BYTE z[65536]; DWORD n; for (int i = 0; i < 16; i++) WriteFile(h, z, sizeof z, &n, 0); CloseHandle(h); }
    /* 1: a running thread stops, stays stopped, and runs again */
    for (int kind = 0; kind < NKIND; kind++) {
        stop = 0; HANDLE t = CreateThread(0, 0, worker, (void *)(INT_PTR)kind, 0, 0);
        CHECK(moves(0), "%s: never started", kname[kind]);
        int bad = 0;
        for (int i = 0; i < 20; i++) {
            Sleep(1);
            DWORD p = SuspendThread(t); if (p != 0) { CHECK(0, "%s: suspend returned %lu", kname[kind], p); break; }
            if (!frozen(0, 10)) bad++;
            p = ResumeThread(t); if (p != 1) { CHECK(0, "%s: resume returned %lu", kname[kind], p); break; }
            if (!moves(0)) { CHECK(0, "%s: did not run again", kname[kind]); break; }
        }
        CHECK(!bad, "%s: kept running while suspended, %d/20", kname[kind], bad);
        /* nested count */
        CHECK(SuspendThread(t) == 0, "nest 0"); CHECK(SuspendThread(t) == 1, "nest 1"); CHECK(ResumeThread(t) == 2, "nest 2");
        CHECK(frozen(0, 30), "%s: ran with suspend count 1", kname[kind]);
        CHECK(ResumeThread(t) == 1, "nest 3"); CHECK(moves(0), "%s: stuck after nested resume", kname[kind]);
        CHECK(ResumeThread(t) == 0, "resume of a running thread");
        stop = 1; CHECK(WaitForSingleObject(t, 5000) == WAIT_OBJECT_0, "%s: exit", kname[kind]); CloseHandle(t);
        printf("%s: done\n", kname[kind]);
    }
    /* 2: GetThreadContext of a thread suspended in user code gives where it is now */
    { stop = 0; HANDLE t = CreateThread(0, 0, worker, (void *)(INT_PTR)SPIN, 0, 0); moves(0); Sleep(20); SuspendThread(t);
      CONTEXT c; memset(&c, 0, sizeof c); c.ContextFlags = CONTEXT_CONTROL; BOOL ok = GetThreadContext(t, &c);
#ifdef _WIN64
      BYTE *ip = (BYTE *)c.Rip;
#else
      BYTE *ip = (BYTE *)(UINT_PTR)c.Eip;
#endif
      MEMORY_BASIC_INFORMATION mi = {0}; VirtualQuery((void *)(UINT_PTR)worker, &mi, sizeof mi);
      CHECK(ok && ip >= (BYTE *)worker && ip < (BYTE *)worker + 0x400, "context ip %p is not in the spin loop %p", ip, (void *)worker);
      ResumeThread(t); stop = 1; WaitForSingleObject(t, 5000); CloseHandle(t); puts("context: done"); }
    /* 3: a thread suspending itself */
    { HANDLE t = CreateThread(0, 0, selfsusp, 0, 0, 0); Sleep(100); CHECK(selfstep == 1, "self suspend returned early, step %ld", selfstep);
      CHECK(ResumeThread(t) == 1, "resume of a self-suspended thread"); CHECK(WaitForSingleObject(t, 5000) == WAIT_OBJECT_0 && selfstep == 2, "self suspend step %ld", selfstep); CloseHandle(t); puts("self suspend: done"); }
    /* 4: suspended while blocked in a wait: must not return to user code when the wait is satisfied */
    { ev = CreateEventA(0, TRUE, FALSE, 0); HANDLE t = CreateThread(0, 0, waiter, 0, 0, 0); while (!waitstep) Sleep(1); Sleep(30);
      SuspendThread(t); SetEvent(ev); Sleep(100); CHECK(waitstep == 1, "ran after its wait while suspended"); ResumeThread(t);
      CHECK(WaitForSingleObject(t, 5000) == WAIT_OBJECT_0 && waitstep == 2, "waiter step %ld", waitstep); CloseHandle(t); CloseHandle(ev); puts("blocked wait: done"); }
    /* 5: terminating a suspended thread */
    { stop = 0; HANDLE t = CreateThread(0, 0, worker, (void *)(INT_PTR)SPIN, 0, 0); moves(0); SuspendThread(t); Sleep(20); TerminateThread(t, 7);
      CHECK(WaitForSingleObject(t, 5000) == WAIT_OBJECT_0, "terminate while suspended"); CloseHandle(t); puts("terminate suspended: done"); }
    /* 6: random suspend/resume of threads that hold guest locks */
    { InitializeCriticalSection(&cs); stop = 0; HANDLE t[6]; for (int i = 0; i < 6; i++) t[i] = CreateThread(0, 0, churn, (void *)(INT_PTR)i, 0, 0);
      for (int i = 0; i < 6; i++) CHECK(moves(i), "churn %d start", i);
      int bad = 0, rounds = 0; DWORD t0 = GetTickCount();
      while (GetTickCount() - t0 < 8000) { int k = rand() % 6; SuspendThread(t[k]); LONG a = ticks[k]; if (!(rounds & 15)) Sleep(1); else for (volatile int s = 0; s < 3000; s++); if (ticks[k] != a) bad++; ResumeThread(t[k]); rounds++; }
      CHECK(!bad, "churn: moved while suspended %d/%d", bad, rounds);
      for (int i = 0; i < 6; i++) CHECK(moves(i), "churn %d stuck", i);
      stop = 1; CHECK(WaitForMultipleObjects(6, t, 1, 5000) == WAIT_OBJECT_0, "churn exit"); printf("stress: %d suspends done\n", rounds); }
    DeleteFileA("C:\\susp_r.bin");
    printf("suspend: %s (%d failures)\n", fails ? "FAIL" : "PASS", fails); return !!fails;
}
