// forkjoin.exe - what a game's job system loses per hand-off (ours; tools/wowbench/forkjoin.py runs it native, under Proton-GE and nekoNT).
// A main thread wakes W workers, each does <work> us of spinning, the last one wakes the main thread: one round. The main thread of a
// CPU-bound game does this many times a frame and sits idle meanwhile, so the time a round takes beyond <work> is frame time.
// Wake methods: cv (SRW lock + condition variables), sem (a semaphore per worker + an auto-reset event), addr (WaitOnAddress).
// Also: pingpong (two threads bounce an auto-reset event pair; ns per round trip).
// usage: forkjoin.exe <result-file> [workers=6]   one "name value" line per case (us of overhead per round, best of 5), then DONE
// Windows only: call_* lines, ns per call of what Wow's main thread calls about once a frame.
// Build: x86_64-w64-mingw32-g++ -O2 -static -o forkjoin.exe tests/forkjoin.cpp     native: g++ -O2 -pthread -o forkjoin-linux tests/forkjoin.cpp
#include <stdio.h>
#include <stdlib.h>
#ifdef __linux__
#include <pthread.h>
#include <semaphore.h>
#include <linux/futex.h>
#include <sys/syscall.h>
#include <unistd.h>
#include <time.h>
#include <limits.h>
typedef unsigned long DWORD; typedef long LONG; typedef void *HANDLE;
#define WINAPI
#define INFINITE 0xffffffffu
#define FALSE 0
static double now_us() { timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return t.tv_sec * 1e6 + t.tv_nsec / 1e3; }
struct thr { DWORD (*f)(void *); void *a; pthread_t t; };
static void *thr_main(void *p) { thr *x = (thr *)p; x->f(x->a); return 0; }
static HANDLE CreateThread(void *, size_t, DWORD (*f)(void *), void *a, int, void *) { thr *x = new thr{f, a}; pthread_create(&x->t, 0, thr_main, x); return x; }
static void join(HANDLE h) { pthread_join(((thr *)h)->t, 0); delete (thr *)h; }
// SRW lock + condition variable -> pthread mutex + cond (what a native engine uses)
typedef pthread_mutex_t SRWLOCK; typedef pthread_cond_t CONDITION_VARIABLE;
#define SRWLOCK_INIT PTHREAD_MUTEX_INITIALIZER
#define CONDITION_VARIABLE_INIT PTHREAD_COND_INITIALIZER
static void AcquireSRWLockExclusive(SRWLOCK *l) { pthread_mutex_lock(l); }
static void ReleaseSRWLockExclusive(SRWLOCK *l) { pthread_mutex_unlock(l); }
static void SleepConditionVariableSRW(CONDITION_VARIABLE *c, SRWLOCK *l, DWORD, int) { pthread_cond_wait(c, l); }
static void WakeAllConditionVariable(CONDITION_VARIABLE *c) { pthread_cond_broadcast(c); }
static void WakeConditionVariable(CONDITION_VARIABLE *c) { pthread_cond_signal(c); }
// semaphore -> sem_t; auto-reset event -> a binary futex word
struct obj { int kind; sem_t s; volatile int sig; };
static HANDLE CreateSemaphoreA(void *, LONG init, LONG, void *) { obj *o = new obj(); o->kind = 0; sem_init(&o->s, 0, init); return o; }
static HANDLE CreateEventA(void *, int, int init, void *) { obj *o = new obj(); o->kind = 1; o->sig = init; return o; }
static void ReleaseSemaphore(HANDLE h, LONG, void *) { sem_post(&((obj *)h)->s); }
static void SetEvent(HANDLE h) { obj *o = (obj *)h; if (!__atomic_exchange_n(&o->sig, 1, __ATOMIC_SEQ_CST)) syscall(SYS_futex, &o->sig, FUTEX_WAKE_PRIVATE, 1, 0, 0, 0); }
static DWORD WaitForSingleObject(HANDLE h, DWORD) {
    obj *o = (obj *)h;
    if (!o->kind) { while (sem_wait(&o->s)); return 0; }
    for (;;) { int one = 1; if (__atomic_compare_exchange_n(&o->sig, &one, 0, false, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST)) return 0;
               syscall(SYS_futex, &o->sig, FUTEX_WAIT_PRIVATE, 0, 0, 0, 0); }
}
static LONG InterlockedIncrement(volatile LONG *p) { return __atomic_add_fetch(p, 1, __ATOMIC_SEQ_CST); }
static LONG InterlockedDecrement(volatile LONG *p) { return __atomic_sub_fetch(p, 1, __ATOMIC_SEQ_CST); }
static void YieldProcessor() { __builtin_ia32_pause(); }
// WaitOnAddress -> futex (4-byte values only here)
static bool have_addr() { return true; }
static void WaitOnAddress(volatile void *a, void *cmp, size_t, DWORD) { syscall(SYS_futex, a, FUTEX_WAIT_PRIVATE, *(int *)cmp, 0, 0, 0); }
static void WakeByAddressAll(void *a) { syscall(SYS_futex, a, FUTEX_WAKE_PRIVATE, INT_MAX, 0, 0, 0); }
static void WakeByAddressSingle(void *a) { syscall(SYS_futex, a, FUTEX_WAKE_PRIVATE, 1, 0, 0, 0); }
static const char *platform() { return "native"; }
#else
#include <windows.h>
static double now_us() { static LARGE_INTEGER f; if (!f.QuadPart) QueryPerformanceFrequency(&f); LARGE_INTEGER t; QueryPerformanceCounter(&t); return t.QuadPart * 1e6 / f.QuadPart; }
static void join(HANDLE h) { WaitForSingleObject(h, INFINITE); CloseHandle(h); }
typedef BOOL (WINAPI *woa_t)(volatile void *, void *, SIZE_T, DWORD); typedef void (WINAPI *wba_t)(void *);
static woa_t p_woa; static wba_t p_wall, p_wone;
static bool have_addr() {
    const char *dlls[] = {"api-ms-win-core-synch-l1-2-0.dll", "kernelbase.dll", "kernel32.dll"};
    for (const char *d : dlls) { HMODULE m = LoadLibraryA(d); if (!m) continue;
        p_woa = (woa_t)GetProcAddress(m, "WaitOnAddress"); p_wall = (wba_t)GetProcAddress(m, "WakeByAddressAll"); p_wone = (wba_t)GetProcAddress(m, "WakeByAddressSingle");
        if (p_woa && p_wall && p_wone) return true; }
    return false;
}
#define WaitOnAddress p_woa
#define WakeByAddressAll p_wall
#define WakeByAddressSingle p_wone
static const char *platform() { return "windows"; }
#endif

static int W = 6, mode, rounds;
static double work_us, spins_per_us;
static volatile LONG gen, remaining, quit, ready;
static SRWLOCK lk = SRWLOCK_INIT; static CONDITION_VARIABLE cv_go = CONDITION_VARIABLE_INIT, cv_done = CONDITION_VARIABLE_INIT;
static HANDLE sem_go[64], ev_done;

static void spin(double us) { if (us <= 0) return; double end = now_us() + us; while (now_us() < end) YieldProcessor(); }   // timed: the same work on any core
static void calibrate() {
    long n = 1 << 22; double best = 1e18;
    for (int k = 0; k < 5; k++) { double t = now_us(); for (volatile long i = 0; i < n; i++); t = now_us() - t; if (t < best) best = t; }
    spins_per_us = n / best;
}
static void finish_one() {   // a worker is done with this round
    if (mode == 0) { AcquireSRWLockExclusive(&lk); if (--remaining == 0) WakeConditionVariable(&cv_done); ReleaseSRWLockExclusive(&lk); }
    else if (InterlockedDecrement(&remaining) == 0) { if (mode == 1) SetEvent(ev_done); else WakeByAddressSingle((void *)&remaining); }
}
static DWORD WINAPI worker(void *arg) {
    int id = (int)(long)(size_t)arg; LONG seen = 0;
    InterlockedIncrement(&ready);
    for (;;) {
        if (mode == 0) { AcquireSRWLockExclusive(&lk); while (gen == seen && !quit) SleepConditionVariableSRW(&cv_go, &lk, INFINITE, 0); ReleaseSRWLockExclusive(&lk); }
        else if (mode == 1) WaitForSingleObject(sem_go[id], INFINITE);
        else { LONG s = seen; while (gen == s && !quit) WaitOnAddress(&gen, &s, sizeof s, INFINITE); }
        if (quit) return 0;
        seen = gen;
        spin(work_us);
        finish_one();
    }
}
static double one_case(int m, double us, int n) {   // us of overhead per round beyond the work itself
    mode = m; work_us = us; rounds = n; gen = 0; quit = 0; ready = 0;
    HANDLE th[64];
    for (int i = 0; i < W; i++) th[i] = CreateThread(0, 0, worker, (void *)(size_t)i, 0, 0);
    while (ready < W) YieldProcessor();
    double best = 1e18;
    for (int rep = 0; rep < 5; rep++) {
        double t0 = now_us();
        for (int r = 0; r < n; r++) {
            remaining = W;
            if (m == 0) { AcquireSRWLockExclusive(&lk); gen++; ReleaseSRWLockExclusive(&lk); WakeAllConditionVariable(&cv_go);
                          AcquireSRWLockExclusive(&lk); while (remaining) SleepConditionVariableSRW(&cv_done, &lk, INFINITE, 0); ReleaseSRWLockExclusive(&lk); }
            else if (m == 1) { InterlockedIncrement(&gen); for (int i = 0; i < W; i++) ReleaseSemaphore(sem_go[i], 1, 0); WaitForSingleObject(ev_done, INFINITE); }
            else { InterlockedIncrement(&gen); WakeByAddressAll((void *)&gen);
                   LONG r2; while ((r2 = remaining) != 0) WaitOnAddress(&remaining, &r2, sizeof r2, INFINITE); }
        }
        double per = (now_us() - t0) / n - us;
        if (per < best) best = per;
    }
    quit = 1;
    if (m == 0) { AcquireSRWLockExclusive(&lk); gen++; ReleaseSRWLockExclusive(&lk); WakeAllConditionVariable(&cv_go); }
    else if (m == 1) for (int i = 0; i < W; i++) ReleaseSemaphore(sem_go[i], 1, 0);
    else { InterlockedIncrement(&gen); WakeByAddressAll((void *)&gen); }
    for (int i = 0; i < W; i++) join(th[i]);
    return best;
}
static HANDLE pp[2]; static volatile LONG pp_n;
static DWORD WINAPI ponger(void *) { for (LONG i = 0; i < pp_n; i++) { WaitForSingleObject(pp[0], INFINITE); SetEvent(pp[1]); } return 0; }
static double pingpong(int n) {
    double best = 1e18;
    for (int rep = 0; rep < 5; rep++) {
        pp_n = n; HANDLE t = CreateThread(0, 0, ponger, 0, 0, 0);
        double t0 = now_us();
        for (int i = 0; i < n; i++) { SetEvent(pp[0]); WaitForSingleObject(pp[1], INFINITE); }
        double per = (now_us() - t0) * 1000 / n;
        join(t); if (per < best) best = per;
    }
    return best;
}
int main(int argc, char **argv) {
    FILE *out = fopen(argc > 1 ? argv[1] : "forkjoin.txt", "w"); if (!out) return 1;
    if (argc > 2) W = atoi(argv[2]);
    calibrate();
    for (int i = 0; i < W; i++) sem_go[i] = CreateSemaphoreA(0, 0, 1 << 20, 0);
    ev_done = CreateEventA(0, FALSE, FALSE, 0); pp[0] = CreateEventA(0, FALSE, FALSE, 0); pp[1] = CreateEventA(0, FALSE, FALSE, 0);
    fprintf(out, "info %s workers=%d spins_per_us=%.1f\n", platform(), W, spins_per_us);
    const char *names[] = {"cv", "sem", "addr"}; const double works[] = {0, 20, 100};
    bool addr = have_addr();
    for (int m = 0; m < 3; m++) {
        if (m == 2 && !addr) { fprintf(out, "info no WaitOnAddress\n"); continue; }
        for (double us : works) { fprintf(out, "%s_work%-3d %.2f\n", names[m], (int)us, one_case(m, us, us > 50 ? 2000 : 5000)); fflush(out); }
    }
    fprintf(out, "pingpong_ns %.0f\n", pingpong(20000));
#ifndef __linux__
    {   // the calls Wow's main thread makes about once a frame (counted in a nekoNT run): ns each, best of 5
        HANDLE mx = CreateMutexA(0, FALSE, 0); DEVMODEW dm; MSG msg;
        const char *cn[] = {"call_EnumDisplaySettings_ns", "call_PeekMessage_ns", "call_SwitchToThread_ns", "call_mutex_wait_release_ns"};
        for (int c = 0; c < 4; c++) {
            double best = 1e18; int n = c == 0 ? 2000 : 20000;
            for (int rep = 0; rep < 5; rep++) {
                double t0 = now_us();
                for (int i = 0; i < n; i++) {
                    if (c == 0) { dm.dmSize = sizeof dm; dm.dmDriverExtra = 0; EnumDisplaySettingsW(0, ENUM_CURRENT_SETTINGS, &dm); }
                    else if (c == 1) PeekMessageW(&msg, 0, 0, 0, PM_REMOVE);
                    else if (c == 2) SwitchToThread();
                    else { WaitForSingleObject(mx, INFINITE); ReleaseMutex(mx); }
                }
                double per = (now_us() - t0) * 1000 / n; if (per < best) best = per;
            }
            fprintf(out, "%s %.0f\n", cn[c], best); fflush(out);
        }
    }
#endif
    fprintf(out, "DONE\n"); fclose(out);
    return 0;
}
