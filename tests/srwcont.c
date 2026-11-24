/* Lock-contention and syscall round-trip microbenchmark (the Wow main thread + 6 workers spend most of their sleeps in keyed-event meets:
   LiberNT ntdll's contended SRW locks / critical sections). Build: x86_64-w64-mingw32-gcc -O2 -o srwcont.exe srwcont.c
   Prints: NtQueryPerformanceCounter syscall round trip (ns), SRW exclusive and CRITICAL_SECTION throughput with T threads,
   condition-variable ping-pong round trips/s. Arg 1: thread count (default 7). */
#include <windows.h>
#include <stdio.h>
#include <stdlib.h>

typedef LONG (NTAPI *qpc_t)(LARGE_INTEGER *, LARGE_INTEGER *);
static volatile LONG stop, go;
static SRWLOCK srw = SRWLOCK_INIT; static CRITICAL_SECTION cs;
static volatile unsigned long long shared_ctr;
static int mode;   /* 0 SRW, 1 CS */
static void work(int n) { for (volatile int i = 0; i < n; i++); }
static DWORD WINAPI locker(void *p)
{
    unsigned long long n = 0; while (!go) YieldProcessor();
    while (!stop) {
        if (mode == 0) { AcquireSRWLockExclusive(&srw); shared_ctr++; work(40); ReleaseSRWLockExclusive(&srw); }
        else { EnterCriticalSection(&cs); shared_ctr++; work(40); LeaveCriticalSection(&cs); }
        work(300); n++;
    }
    *(unsigned long long *)p = n; return 0;
}
static double now(void) { LARGE_INTEGER f, t; QueryPerformanceFrequency(&f); QueryPerformanceCounter(&t); return (double)t.QuadPart / f.QuadPart; }
static double contend(int m, int nt)
{
    HANDLE th[64]; unsigned long long cnt[64] = { 0 }; mode = m; stop = 0; go = 0; shared_ctr = 0;
    for (int i = 0; i < nt; i++) th[i] = CreateThread(NULL, 0, locker, &cnt[i], 0, NULL);
    Sleep(50); double t0 = now(); go = 1; Sleep(1500); stop = 1; double t1 = now();
    WaitForMultipleObjects(nt, th, TRUE, INFINITE); unsigned long long tot = 0; for (int i = 0; i < nt; i++) { tot += cnt[i]; CloseHandle(th[i]); }
    return tot / (t1 - t0);
}
static SRWLOCK pl = SRWLOCK_INIT; static CONDITION_VARIABLE cv = CONDITION_VARIABLE_INIT; static volatile LONG turn, pp_stop; static volatile unsigned long long pp_n;
static DWORD WINAPI ponger(void *p)
{
    AcquireSRWLockExclusive(&pl);
    while (!pp_stop) { while (turn != 1 && !pp_stop) SleepConditionVariableSRW(&cv, &pl, 100, 0); turn = 0; pp_n++; WakeAllConditionVariable(&cv); }
    ReleaseSRWLockExclusive(&pl); return 0;
}
int main(int argc, char **argv)
{
    int nt = argc > 1 ? atoi(argv[1]) : 7; InitializeCriticalSection(&cs);
    stop = 1; go = 1; { unsigned long long d; HANDLE t = CreateThread(NULL, 0, locker, &d, 0, NULL); WaitForSingleObject(t, INFINITE); CloseHandle(t); }  /* threads exist: ntlayer's fast path is live */
    qpc_t q = (qpc_t)GetProcAddress(GetModuleHandleA("ntdll.dll"), "NtQueryPerformanceCounter"); LARGE_INTEGER c, f;
    for (int i = 0; i < 1000; i++) q(&c, NULL);
    double t0 = now(); int N = 200000; for (int i = 0; i < N; i++) q(&c, NULL); double t1 = now();
    printf("syscall NtQueryPerformanceCounter: %.0f ns\n", (t1 - t0) * 1e9 / N); (void)f;
    if (argc > 2 && argv[2][0] == 'q') { t0 = now(); while (now() - t0 < 3) for (int i = 0; i < 10000; i++) q(&c, NULL); return 0; }
    for (int r = 0; r < 2; r++) printf("SRW  x%d: %.0f ops/s\n", nt, contend(0, nt));
    for (int r = 0; r < 2; r++) printf("CS   x%d: %.0f ops/s\n", nt, contend(1, nt));
    HANDLE h = CreateThread(NULL, 0, ponger, NULL, 0, NULL); Sleep(20);
    AcquireSRWLockExclusive(&pl); pp_n = 0; t0 = now();
    while (now() - t0 < 1.5) { turn = 1; WakeAllConditionVariable(&cv); while (turn != 0) SleepConditionVariableSRW(&cv, &pl, 100, 0); }
    t1 = now(); unsigned long long n = pp_n; pp_stop = 1; WakeAllConditionVariable(&cv); ReleaseSRWLockExclusive(&pl); WaitForSingleObject(h, INFINITE);
    printf("condvar ping-pong: %.0f round trips/s\n", n / (t1 - t0));
    return 0;
}
