/* synchang.exe - hunts lost wakeups in the sync primitives a game uses (SRW, condition variables, critical sections, semaphores, auto events).
   Each phase runs T threads for <sec> seconds; the main thread watches a progress counter and reports HANG <phase> if it stands still for 8 s.
   usage: synchang.exe <result-file> [threads=8] [sec=20] [rounds=1]   Build: x86_64-w64-mingw32-gcc -O2 -static -o tests/synchang.exe tests/synchang.c */
#include <windows.h>
#include <stdio.h>
#include <stdlib.h>
static FILE *out; static volatile LONG stop, prog, ready; static int T;
static SRWLOCK srw = SRWLOCK_INIT; static CONDITION_VARIABLE cv_full = CONDITION_VARIABLE_INIT, cv_empty = CONDITION_VARIABLE_INIT;
static CRITICAL_SECTION cs; static int q, qmax = 4; static volatile LONG shared;
static HANDLE sem[2], ev;
static DWORD WINAPI ph_srw(void *a) { int id = (int)(intptr_t)a; while (!stop) { if (id & 1) { AcquireSRWLockShared(&srw); (void)shared; ReleaseSRWLockShared(&srw); } else { AcquireSRWLockExclusive(&srw); shared++; ReleaseSRWLockExclusive(&srw); } InterlockedIncrement(&prog); } return 0; }
static DWORD WINAPI ph_cs(void *a) { (void)a; while (!stop) { EnterCriticalSection(&cs); shared++; if ((shared & 15) == 0) SwitchToThread(); LeaveCriticalSection(&cs); InterlockedIncrement(&prog); } return 0; }
static DWORD WINAPI ph_cv(void *a) { int prod = (int)(intptr_t)a & 1;
    while (!stop) { AcquireSRWLockExclusive(&srw);
        if (prod) { while (q >= qmax && !stop) SleepConditionVariableSRW(&cv_full, &srw, INFINITE, 0); if (!stop) { q++; WakeConditionVariable(&cv_empty); } }
        else { while (q == 0 && !stop) SleepConditionVariableSRW(&cv_empty, &srw, INFINITE, 0); if (q) { q--; WakeConditionVariable(&cv_full); } }
        ReleaseSRWLockExclusive(&srw); InterlockedIncrement(&prog); }
    return 0; }
static DWORD WINAPI ph_cvcs(void *a) { int prod = (int)(intptr_t)a & 1;
    while (!stop) { EnterCriticalSection(&cs);
        if (prod) { while (q >= qmax && !stop) SleepConditionVariableCS(&cv_full, &cs, INFINITE); if (!stop) { q++; WakeConditionVariable(&cv_empty); } }
        else { while (q == 0 && !stop) SleepConditionVariableCS(&cv_empty, &cs, INFINITE); if (q) { q--; WakeConditionVariable(&cv_full); } }
        LeaveCriticalSection(&cs); InterlockedIncrement(&prog); }
    return 0; }
static DWORD WINAPI ph_sem(void *a) { int id = (int)(intptr_t)a, p = id & 1; /* pairs ping-pong through two semaphores */
    while (!stop) { if (WaitForSingleObject(sem[p], 2000) == WAIT_OBJECT_0) { ReleaseSemaphore(sem[!p], 1, 0); InterlockedIncrement(&prog); } } return 0; }
static DWORD WINAPI ph_ev(void *a) { int id = (int)(intptr_t)a; while (!stop) { if (id == 0) { SetEvent(ev); Sleep(0); } else if (WaitForSingleObject(ev, 50) == WAIT_OBJECT_0) InterlockedIncrement(&prog); } return 0; }
typedef struct { const char *name; LPTHREAD_START_ROUTINE f; } phase;
int main(int argc, char **argv) {
    out = fopen(argc > 1 ? argv[1] : "C:\\synchang.txt", "w"); T = argc > 2 ? atoi(argv[2]) : 8; int sec = argc > 3 ? atoi(argv[3]) : 20, rounds = argc > 4 ? atoi(argv[4]) : 1;
    InitializeCriticalSection(&cs); sem[0] = CreateSemaphoreA(0, 0, 1000, 0); sem[1] = CreateSemaphoreA(0, 0, 1000, 0); ev = CreateEventA(0, FALSE, FALSE, 0);
    phase ph[] = { {"srw", ph_srw}, {"cs", ph_cs}, {"cv-srw", ph_cv}, {"cv-cs", ph_cvcs}, {"sem", ph_sem}, {"event", ph_ev} };
    int bad = 0;
    for (int r = 0; r < rounds; r++) for (int p = 0; p < 6; p++) {
        HANDLE th[64]; stop = 0; prog = 0; q = 0; ReleaseSemaphore(sem[0], T / 2 + 1, 0);
        for (int i = 0; i < T; i++) th[i] = CreateThread(0, 0, ph[p].f, (void *)(intptr_t)i, 0, 0);
        LONG last = 0; int still = 0, hung = 0;
        for (int s = 0; s < sec * 2 && !hung; s++) { Sleep(500); LONG c = prog; if (c == last) { if (++still >= 16) hung = 1; } else still = 0; last = c; }
        fprintf(out, "round %d %-7s %s progress=%ld\n", r, ph[p].name, hung ? "HANG" : "ok", (long)prog); fflush(out);
        if (hung) { bad++; fprintf(out, "HANG %s: leaving the stuck threads for a dump\n", ph[p].name); fflush(out); Sleep(60000); fclose(out); return 1; }
        stop = 1; AcquireSRWLockExclusive(&srw); WakeAllConditionVariable(&cv_full); WakeAllConditionVariable(&cv_empty); ReleaseSRWLockExclusive(&srw);
        EnterCriticalSection(&cs); WakeAllConditionVariable(&cv_full); WakeAllConditionVariable(&cv_empty); LeaveCriticalSection(&cs);
        ReleaseSemaphore(sem[0], T, 0); ReleaseSemaphore(sem[1], T, 0);
        for (int i = 0; i < T; i++) { if (WaitForSingleObject(th[i], 10000) != WAIT_OBJECT_0) { fprintf(out, "HANG %s: thread %d does not exit\n", ph[p].name, i); fflush(out); bad++; } CloseHandle(th[i]); }
    }
    fprintf(out, "DONE bad=%d\n", bad); fclose(out); return bad != 0;
}
