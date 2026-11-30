/* qpc.exe - the Windows performance counter (ours; tests/qpc_run.sh).
   usage: qpc.exe <result-file> <mode> [seconds]
     cost       the time of one QueryPerformanceCounter call: under 100 ns
     order      8 threads read, through QueryPerformanceCounter and NtQueryPerformanceCounter in turn, each reading checked against the newest
                one any thread has published; a ninth thread suspends and resumes them. No reading may be older
     two        two processes take turns reading through shared memory: worst step backwards under 2 us
     rate       10 s of the counter against the system time: within 0.1%, frequency 10 MHz
     direct_nt  call NtQueryPerformanceCounter in a loop (for NT_SYSSTAT's caller record)
   Build: gpu/build-nekovk.sh (64- and 32-bit) */
#include <windows.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef LONG (WINAPI *ntqpc_t)(LARGE_INTEGER *, LARGE_INTEGER *);
static ntqpc_t ntqpc;
static FILE *res;
static int pass, fail;
#define SAY(...) do { printf(__VA_ARGS__); fprintf(res, __VA_ARGS__); fflush(res); fflush(stdout); } while (0)
static void check(const char *what, int ok) { if (ok) pass++; else { fail++; SAY("FAIL %s\n", what); } }
static long long qpc(void) { LARGE_INTEGER v; QueryPerformanceCounter(&v); return v.QuadPart; }
static long long ntq(void) { LARGE_INTEGER v; ntqpc(&v, NULL); return v.QuadPart; }

static void mode_cost(void)
{
    enum { N = 2000000 };
    Sleep(1000);
    long long a = qpc(), last = a; int back = 0;
    for (int i = 0; i < N; i++) { long long v = qpc(); if (v < last) back++; last = v; }
    double ns = (double)(last - a) * 100.0 / N;
    SAY("ns_per_call %.1f\n", ns);
    check("cost under 100 ns", ns < 100.0);
    check("cost loop never backwards", back == 0);
}

#define NREADERS 8
static volatile long long newest;
static volatile LONG stop, backwards;
static volatile long long reads_done, worst_ticks;
static long long load64(volatile long long *p) { return __sync_val_compare_and_swap(p, 0, 0); }
static DWORD WINAPI reader(void *arg)
{
    long long n = 0;
    for (unsigned i = (unsigned)(UINT_PTR)arg; !stop; i++, n++) {
        long long seen = load64(&newest), v = (i & 1) ? ntq() : qpc();
        if (v < seen) { InterlockedIncrement(&backwards); if (seen - v > worst_ticks) worst_ticks = seen - v; }
        for (long long m = seen; v > m; ) { long long was = __sync_val_compare_and_swap(&newest, m, v); if (was == m) break; m = was; }
    }
    __sync_fetch_and_add(&reads_done, n);
    return 0;
}
static void mode_order(int seconds)
{
    HANDLE h[NREADERS]; unsigned r = 12345; long long suspends = 0;
    for (int i = 0; i < NREADERS; i++) h[i] = CreateThread(0, 0, reader, (void *)(UINT_PTR)i, 0, 0);
    DWORD end = GetTickCount() + seconds * 1000;
    while ((int)(end - GetTickCount()) > 0) {
        Sleep(1);
        r = r * 1103515245u + 12345u;
        HANDLE t = h[(r >> 16) % NREADERS];
        if (SuspendThread(t) != (DWORD)-1) {   /* a reader stopped part way through a read must not hold anyone up */
            long long a = qpc(), b = ntq(); if (b < a) { InterlockedIncrement(&backwards); }
            ResumeThread(t); suspends++;
        }
    }
    stop = 1;
    int joined = WaitForMultipleObjects(NREADERS, h, TRUE, 20000) == WAIT_OBJECT_0;
    check("all readers stopped", joined);
    SAY("reads %lld\nsuspends %lld\nbackwards %ld\nworst_backward_ns %lld\n", reads_done, suspends, (long)backwards, worst_ticks * 100);
    check("never backwards", backwards == 0);
    check("readers made progress", reads_done > 1000);
}

struct two { volatile LONG ready, turn, done; volatile long long stamp, worst[2]; };
#define TURNS 100000
static void take_turns(struct two *s, int me)
{
    DWORD end = GetTickCount() + 60000;
    for (int i = 0; i < TURNS; i++) {
        for (unsigned spin = 0; s->turn != me; spin++) {
            if (!(spin & 1023)) { SwitchToThread(); if ((int)(end - GetTickCount()) < 0 || s->done) return; }
            YieldProcessor();
        }
        long long v = (i & 1) ? ntq() : qpc();
        if (s->stamp - v > s->worst[me]) s->worst[me] = s->stamp - v;
        s->stamp = v;
        MemoryBarrier();
        InterlockedExchange(&s->turn, !me);
    }
}
static void mode_two(const char *resfile, int child)
{
    HANDLE m = CreateFileMappingA(INVALID_HANDLE_VALUE, 0, PAGE_READWRITE, 0, 4096, "nk_qpc_two");
    struct two *s = m ? MapViewOfFile(m, FILE_MAP_ALL_ACCESS, 0, 0, 4096) : 0;
    if (!s) { check("shared memory", 0); return; }
    if (child) { InterlockedExchange(&s->ready, 1); take_turns(s, 1); InterlockedExchange(&s->done, 1); return; }
    char self[MAX_PATH], cl[2 * MAX_PATH + 32]; GetModuleFileNameA(0, self, sizeof self);
    snprintf(cl, sizeof cl, "\"%s\" \"%s\" two_child", self, resfile);
    STARTUPINFOA si = { sizeof si }; PROCESS_INFORMATION pi;
    if (!CreateProcessA(self, cl, 0, 0, FALSE, 0, 0, 0, &si, &pi)) { check("second process", 0); return; }
    for (int i = 0; !s->ready && i < 1000; i++) Sleep(10);
    check("second process ready", s->ready);
    take_turns(s, 0);
    check("second process ended", WaitForSingleObject(pi.hProcess, 30000) == WAIT_OBJECT_0);
    long long w = s->worst[0] > s->worst[1] ? s->worst[0] : s->worst[1];
    SAY("worst_backward_ns %lld\n", w * 100);
    check("turns finished", s->turn == 0);
    check("worst step backwards under 2 us", w < 20);
}

static long long filetime(void) { FILETIME f; GetSystemTimeAsFileTime(&f); return ((long long)f.dwHighDateTime << 32) | f.dwLowDateTime; }
static void edge(long long *ft, long long *q)   /* the counter at the moment the system time steps */
{
    long long a = filetime(), b; while ((b = filetime()) == a) {}
    *q = qpc(); *ft = b;
}
static void mode_rate(void)
{
    LARGE_INTEGER hz = { 0 }; QueryPerformanceFrequency(&hz);
    Sleep(1000);
    long long f0, q0, f1, q1; edge(&f0, &q0);
    for (int i = 0; i < 10; i++) Sleep(1000);   /* in steps: nekoNT cuts a longer sleep of a lone thread to 5 s */
    edge(&f1, &q1);
    double ratio = (double)(q1 - q0) / (double)(f1 - f0);
    SAY("frequency %lld\nratio %.6f\n", hz.QuadPart, ratio);
    check("frequency is 10 MHz", hz.QuadPart == 10000000);
    check("advances at 10 MHz within 0.1%", ratio > 0.999 && ratio < 1.001);
}

int main(int argc, char **argv)
{
    if (argc < 3) return 2;
    ntqpc = (ntqpc_t)(void *)GetProcAddress(GetModuleHandleA("ntdll.dll"), "NtQueryPerformanceCounter");
    int child = !strcmp(argv[2], "two_child"), seconds = argc > 3 ? atoi(argv[3]) : 10;
    res = fopen(child ? "C:\\qpc_child.txt" : argv[1], "w");
    if (!res || !ntqpc) return 2;
    if (!strcmp(argv[2], "cost")) mode_cost();
    else if (!strcmp(argv[2], "order")) mode_order(seconds);
    else if (!strcmp(argv[2], "two") || child) mode_two(argv[1], child);
    else if (!strcmp(argv[2], "rate")) mode_rate();
    else if (!strcmp(argv[2], "direct_nt")) { DWORD end = GetTickCount() + seconds * 1000; long long n = 0; while ((int)(end - GetTickCount()) > 0) { for (int i = 0; i < 1000; i++) ntq(); n += 1000; } SAY("calls %lld\n", n); check("ran", n > 0); }
    else return 2;
    SAY("SUMMARY pass=%d fail=%d\n", pass, fail);
    fclose(res);
    return fail != 0;
}
