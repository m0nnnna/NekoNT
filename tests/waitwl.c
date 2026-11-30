/* A workload with known waits for NT_WAITSTAT. Each iteration the main thread burns 5 ms of CPU, sleeps 5 ms, blocks about 10 ms on an
   SRW lock the worker holds (an alert wait, woken by the worker), then about 20 ms on an event the worker sets. Runs 25 s. */
#include <windows.h>
#include <stdio.h>
static SRWLOCK lock = SRWLOCK_INIT;
static HANDLE go, locked, done;
static void burn(int ms) { LARGE_INTEGER f, a, b; QueryPerformanceFrequency(&f); QueryPerformanceCounter(&a); do QueryPerformanceCounter(&b); while ((b.QuadPart - a.QuadPart) * 1000 < ms * f.QuadPart); }
static DWORD WINAPI worker(void *p)
{
    for (;;) {
        WaitForSingleObject(go, INFINITE);
        AcquireSRWLockExclusive(&lock); SetEvent(locked); Sleep(10); ReleaseSRWLockExclusive(&lock);
        Sleep(20); SetEvent(done);
    }
    return 0;
}
int main(int argc, char **argv)
{
    go = CreateEventA(0, 0, 0, 0); locked = CreateEventA(0, 0, 0, 0); done = CreateEventA(0, 0, 0, 0);
    DWORD wtid; CreateThread(0, 0, worker, 0, 0, &wtid);
    int n = 0; for (DWORD t0 = GetTickCount(); GetTickCount() - t0 < 25000; n++) {
        burn(5); Sleep(5);
        SetEvent(go); WaitForSingleObject(locked, INFINITE);
        AcquireSRWLockExclusive(&lock); ReleaseSRWLockExclusive(&lock);
        WaitForSingleObject(done, INFINITE);
    }
    FILE *o = fopen(argc > 1 ? argv[1] : "C:\\waitwl.txt", "w"); if (o) { fprintf(o, "iterations=%d worker=%lu main=%lu\n", n, wtid, GetCurrentThreadId()); fclose(o); }
    return 0;
}
