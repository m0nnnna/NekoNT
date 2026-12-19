/* syncdirect.exe - the NT wait / release / event services that nt_direct serves without a trap (ntlayer.c nt_dsync). Checks the semantics a game relies on:
   counts are conserved under many producers and consumers, timeouts are honoured, wait-any / wait-all pick the right object, auto-reset events wake
   exactly one waiter, an alertable wait still gets its APC, a thread blocked in a wait can be suspended, resumed and terminated.
   usage: syncdirect.exe <result-file>      Build: x86_64-w64-mingw32-gcc -O2 -static -o tests/syncdirect.exe tests/syncdirect.c */
#include <windows.h>
#include <stdio.h>
#include <stdlib.h>
static FILE *out; static int fails;
#define CHECK(c, ...) do { if (!(c)) { fails++; fprintf(out, "FAIL line %d: " #c " ", __LINE__); fprintf(out, __VA_ARGS__); fprintf(out, "\n"); } } while (0)
static double now(void) { LARGE_INTEGER f, c; QueryPerformanceFrequency(&f); QueryPerformanceCounter(&c); return 1000.0 * c.QuadPart / f.QuadPart; }

static HANDLE sem, ev_auto, ev_man;
static volatile LONG consumed, produced_total;
static volatile LONG stop;
static DWORD WINAPI consumer(void *a) { (void)a; while (!stop) { DWORD r = WaitForSingleObject(sem, 50); if (r == WAIT_OBJECT_0) InterlockedIncrement(&consumed); else if (r != WAIT_TIMEOUT) { fails++; fprintf(out, "FAIL consumer wait=%lu\n", r); break; } } return 0; }
static DWORD WINAPI producer(void *a) { int n = (int)(intptr_t)a; for (int i = 0; i < n; i++) { LONG prev; if (!ReleaseSemaphore(sem, 1, &prev)) { fails++; fprintf(out, "FAIL release\n"); break; } InterlockedIncrement(&produced_total); if ((i & 63) == 0) Sleep(0); } return 0; }
static volatile LONG woke;
static DWORD WINAPI evwaiter(void *a) { (void)a; if (WaitForSingleObject(ev_auto, 3000) == WAIT_OBJECT_0) InterlockedIncrement(&woke); return 0; }
static volatile LONG apc_ran;
static VOID CALLBACK apcfn(ULONG_PTR p) { (void)p; apc_ran = 1; }
static DWORD WINAPI alertwait(void *a) { (void)a; DWORD r = WaitForSingleObjectEx(ev_man, 3000, TRUE); return r; }
static HANDLE mx; static volatile LONG mx_inside, mx_overlap; static LONG mx_count;   /* NtReleaseMutant is served without a trap too */
static DWORD WINAPI mxworker(void *a) { int n = (int)(intptr_t)a; for (int i = 0; i < n; i++) { if (WaitForSingleObject(mx, 3000) != WAIT_OBJECT_0) { fails++; fprintf(out, "FAIL mutex wait\n"); break; }
    if (InterlockedIncrement(&mx_inside) != 1) InterlockedIncrement(&mx_overlap); mx_count++; InterlockedDecrement(&mx_inside); if (!ReleaseMutex(mx)) { fails++; fprintf(out, "FAIL ReleaseMutex\n"); break; } } return 0; }
static DWORD WINAPI mxholder(void *a) { (void)a; WaitForSingleObject(mx, INFINITE); return 0; }   /* exits owning it: abandoned */
static DWORD WINAPI mxnotowner(void *a) { (void)a; SetLastError(0); return !ReleaseMutex(mx) && GetLastError() == ERROR_NOT_OWNER; }
static volatile LONG spin_progress;
static DWORD WINAPI waiter_forever(void *a) { HANDLE h = (HANDLE)a; for (;;) { WaitForSingleObject(h, INFINITE); InterlockedIncrement(&spin_progress); } return 0; }

int main(int argc, char **argv)
{
    out = fopen(argc > 1 ? argv[1] : "C:\\syncdirect.txt", "w");
    sem = CreateSemaphoreA(0, 0, 100000, 0); ev_auto = CreateEventA(0, FALSE, FALSE, 0); ev_man = CreateEventA(0, TRUE, FALSE, 0);
    LONG prev = -1;

    /* single-thread semantics */
    CHECK(WaitForSingleObject(sem, 0) == WAIT_TIMEOUT, "empty semaphore, 0 ms");
    CHECK(ReleaseSemaphore(sem, 3, &prev) && prev == 0, "prev=%ld", (long)prev);
    CHECK(ReleaseSemaphore(sem, 2, &prev) && prev == 3, "prev=%ld", (long)prev);
    for (int i = 0; i < 5; i++) CHECK(WaitForSingleObject(sem, 0) == WAIT_OBJECT_0, "take %d", i);
    CHECK(WaitForSingleObject(sem, 0) == WAIT_TIMEOUT, "drained");
    HANDLE small = CreateSemaphoreA(0, 0, 2, 0);
    CHECK(ReleaseSemaphore(small, 2, 0), "to the limit"); SetLastError(0); CHECK(!ReleaseSemaphore(small, 1, 0) && GetLastError() == ERROR_TOO_MANY_POSTS, "over the limit err=%lu", GetLastError());
    { double t0 = now(); DWORD r = WaitForSingleObject(sem, 80); double dt = now() - t0; CHECK(r == WAIT_TIMEOUT && dt > 60 && dt < 400, "80 ms timeout r=%lu took %.1f", r, dt); }
    CHECK(!SetEvent(NULL) , "SetEvent(NULL) must fail"); SetLastError(0); CHECK(WaitForSingleObject((HANDLE)(intptr_t)0x7777, 0) == WAIT_FAILED && GetLastError() == ERROR_INVALID_HANDLE, "bad handle err=%lu", GetLastError());
    SetEvent(ev_auto); CHECK(WaitForSingleObject(ev_auto, 0) == WAIT_OBJECT_0, "auto event set"); CHECK(WaitForSingleObject(ev_auto, 0) == WAIT_TIMEOUT, "auto event cleared by the wait");
    SetEvent(ev_man); CHECK(WaitForSingleObject(ev_man, 0) == WAIT_OBJECT_0 && WaitForSingleObject(ev_man, 0) == WAIT_OBJECT_0, "manual event stays set"); ResetEvent(ev_man); CHECK(WaitForSingleObject(ev_man, 0) == WAIT_TIMEOUT, "reset");
    { HANDLE hs[3] = { sem, ev_auto, ev_man }; ReleaseSemaphore(sem, 1, 0); SetEvent(ev_man);
      CHECK(WaitForMultipleObjects(3, hs, FALSE, 0) == WAIT_OBJECT_0, "wait-any picks the first signaled");
      CHECK(WaitForMultipleObjects(3, hs, FALSE, 0) == WAIT_OBJECT_0 + 2, "then the manual event");
      CHECK(WaitForMultipleObjects(3, hs, TRUE, 0) == WAIT_TIMEOUT, "wait-all with two unsignaled");
      ReleaseSemaphore(sem, 1, 0); SetEvent(ev_auto);
      CHECK(WaitForMultipleObjects(3, hs, TRUE, 100) == WAIT_OBJECT_0, "wait-all with all signaled"); CHECK(WaitForSingleObject(sem, 0) == WAIT_TIMEOUT && WaitForSingleObject(ev_auto, 0) == WAIT_TIMEOUT, "wait-all consumed them"); ResetEvent(ev_man); }
    { HANDLE mu = CreateMutexA(0, FALSE, 0); CHECK(WaitForSingleObject(mu, 0) == WAIT_OBJECT_0 && WaitForSingleObject(mu, 0) == WAIT_OBJECT_0, "mutex is recursive"); ReleaseMutex(mu); ReleaseMutex(mu); CloseHandle(mu); }
    { mx = CreateMutexA(0, FALSE, 0); LONG prev = 0;
      CHECK(WaitForSingleObject(mx, 0) == WAIT_OBJECT_0 && WaitForSingleObject(mx, 0) == WAIT_OBJECT_0, "recursive take");
      CHECK(((LONG (NTAPI *)(HANDLE, LONG *))GetProcAddress(GetModuleHandleA("ntdll.dll"), "NtReleaseMutant"))(mx, &prev) >= 0 && prev == -1, "NtReleaseMutant previous count %ld (want -1)", (long)prev);
      CHECK(ReleaseMutex(mx), "second release"); SetLastError(0); CHECK(!ReleaseMutex(mx) && GetLastError() == ERROR_NOT_OWNER, "release when free err=%lu", GetLastError());
      WaitForSingleObject(mx, 0); HANDLE t = CreateThread(0, 0, mxnotowner, 0, 0, 0); DWORD code = 0; WaitForSingleObject(t, 3000); GetExitCodeThread(t, &code); CloseHandle(t);
      CHECK(code == 1, "another thread cannot release it"); ReleaseMutex(mx);
      HANDLE th[6]; for (int i = 0; i < 6; i++) th[i] = CreateThread(0, 0, mxworker, (void *)(intptr_t)20000, 0, 0);
      CHECK(WaitForMultipleObjects(6, th, TRUE, 60000) == WAIT_OBJECT_0, "mutex workers finish"); for (int i = 0; i < 6; i++) CloseHandle(th[i]);
      CHECK(mx_count == 120000 && mx_overlap == 0, "mutual exclusion: count=%ld overlap=%ld", (long)mx_count, (long)mx_overlap);
      t = CreateThread(0, 0, mxholder, 0, 0, 0); WaitForSingleObject(t, 3000); CloseHandle(t);
      CHECK(WaitForSingleObject(mx, 1000) == WAIT_ABANDONED, "owner exited: abandoned"); CHECK(ReleaseMutex(mx), "release after abandoned"); CloseHandle(mx); }

    /* many producers and consumers: nothing lost, nothing made up */
    { HANDLE th[16]; int n = 0; for (int i = 0; i < 6; i++) th[n++] = CreateThread(0, 0, consumer, 0, 0, 0);
      HANDLE pr[4]; for (int i = 0; i < 4; i++) pr[i] = CreateThread(0, 0, producer, (void *)(intptr_t)20000, 0, 0);
      WaitForMultipleObjects(4, pr, TRUE, 60000);
      double t0 = now(); while (consumed < produced_total && now() - t0 < 5000) Sleep(1);
      CHECK(consumed == 80000 && produced_total == 80000, "consumed=%ld produced=%ld", (long)consumed, (long)produced_total);
      InterlockedExchange(&stop, 1); WaitForMultipleObjects(n, th, TRUE, 5000); for (int i = 0; i < n; i++) CloseHandle(th[i]); for (int i = 0; i < 4; i++) CloseHandle(pr[i]); }

    /* an auto-reset event wakes exactly one of several waiters per SetEvent */
    { HANDLE th[5]; for (int i = 0; i < 5; i++) th[i] = CreateThread(0, 0, evwaiter, 0, 0, 0); Sleep(200);
      SetEvent(ev_auto); Sleep(200); CHECK(woke == 1, "one SetEvent woke %ld", (long)woke);
      for (int i = 1; i < 5; i++) { SetEvent(ev_auto); Sleep(50); }
      WaitForMultipleObjects(5, th, TRUE, 4000); CHECK(woke == 5, "five SetEvents woke %ld", (long)woke); for (int i = 0; i < 5; i++) CloseHandle(th[i]); }

    /* an alertable wait is still woken by an APC (it takes the trap) */
    { HANDLE t = CreateThread(0, 0, alertwait, 0, 0, 0); Sleep(150); QueueUserAPC(apcfn, t, 0);
      DWORD r = WaitForSingleObject(t, 3000), code = 0; GetExitCodeThread(t, &code);
      CHECK(r == WAIT_OBJECT_0 && code == WAIT_IO_COMPLETION && apc_ran, "alertable wait: r=%lu code=%lu apc=%ld", r, code, (long)apc_ran); CloseHandle(t); }

    /* suspend, inspect, resume and terminate a thread that is blocked in (or entering) a wait */
    { HANDLE s2 = CreateSemaphoreA(0, 0, 1000000, 0); HANDLE t = CreateThread(0, 0, waiter_forever, s2, 0, 0); int bad = 0;
      for (int i = 0; i < 300; i++) { ReleaseSemaphore(s2, 1, 0); if (SuspendThread(t) == (DWORD)-1) { bad++; break; }
          CONTEXT c = { 0 }; c.ContextFlags = CONTEXT_CONTROL; if (!GetThreadContext(t, &c) || !c.Rip || !c.Rsp) bad++;
          LONG p0 = spin_progress; ReleaseSemaphore(s2, 1, 0); Sleep(1); if (spin_progress != p0) bad++;
          ResumeThread(t); Sleep(1); }
      CHECK(!bad, "suspend/resume of a waiting thread: %d bad", bad);
      CHECK(TerminateThread(t, 7), "TerminateThread"); CHECK(WaitForSingleObject(t, 3000) == WAIT_OBJECT_0, "terminated thread signals"); CloseHandle(t); CloseHandle(s2); }

    fprintf(out, "SUMMARY fails=%d\n", fails); fclose(out); return fails != 0;
}
