/* Windows 11 comparison test: in-process threads and the synchronisation objects around them.
   CHECK <id> <PASS|FAIL> expect=.. actual=..; same exe on Windows 11 and ntlayer. */
#include <windows.h>
static int nfail, ntotal; static HANDLE outf = INVALID_HANDLE_VALUE;
static void P(const char *f, ...) { char b[500]; va_list a; va_start(a, f); int n = wvsprintfA(b, f, a); va_end(a); DWORD w; HANDLE e = GetStdHandle(STD_ERROR_HANDLE);
    if (e && e != INVALID_HANDLE_VALUE) WriteFile(e, b, n, &w, NULL); if (outf != INVALID_HANDLE_VALUE) { WriteFile(outf, b, n, &w, NULL); FlushFileBuffers(outf); } }
static void check(const char *id, long long expect, long long actual) { ntotal++; int ok = expect == actual; nfail += !ok; P("CHECK %s %s expect=%I64d actual=%I64d\n", id, ok ? "PASS" : "FAIL", expect, actual); }
static void check_true(const char *id, int cond, long long actual) { check(id, 1, cond ? 1 : 0); if (!cond) P("  note %s actual=%I64d\n", id, actual); }
static volatile LONG counter, flag; static DWORD main_tid, thr_tid; static HANDLE evt_a, evt_b, mtx, sem; static CRITICAL_SECTION cs; static LONG cs_counter; static DWORD tls_idx;
static SRWLOCK srw = SRWLOCK_INIT; static CONDITION_VARIABLE cv = CONDITION_VARIABLE_INIT; static int cv_ready;
static DWORD WINAPI t_basic(LPVOID p) { thr_tid = GetCurrentThreadId(); InterlockedExchange(&flag, (LONG)(LONG_PTR)p); return 1234; }
static DWORD WINAPI t_wait_evt(LPVOID p) { WaitForSingleObject(evt_a, INFINITE); InterlockedExchange(&flag, 77); SetEvent(evt_b); return 0; }
static DWORD WINAPI t_mutex(LPVOID p) { DWORD r = WaitForSingleObject(mtx, INFINITE); InterlockedExchange(&flag, r == WAIT_OBJECT_0 ? 5 : 6); ReleaseMutex(mtx); return 0; }
static DWORD WINAPI t_sem(LPVOID p) { for (int i = 0; i < 5; i++) { WaitForSingleObject(sem, INFINITE); InterlockedIncrement(&counter); } return 0; }
static DWORD WINAPI t_cs(LPVOID p) { for (int i = 0; i < 2000; i++) { EnterCriticalSection(&cs); LONG v = cs_counter; if ((i & 63) == 0) Sleep(0); cs_counter = v + 1; LeaveCriticalSection(&cs); } return 0; }
static DWORD WINAPI t_tls(LPVOID p) { TlsSetValue(tls_idx, p); Sleep(20); return (DWORD)(ULONG_PTR)TlsGetValue(tls_idx); }
static DWORD WINAPI t_cv(LPVOID p) { AcquireSRWLockExclusive(&srw); while (!cv_ready) SleepConditionVariableSRW(&cv, &srw, INFINITE, 0); ReleaseSRWLockExclusive(&srw); InterlockedExchange(&flag, 99); return 0; }
static DWORD WINAPI t_inc(LPVOID p) { for (int i = 0; i < 1000; i++) InterlockedIncrement(&counter); return 0; }
static DWORD WINAPI t_exit(LPVOID p) { ExitThread(4321); return 0; }
static DWORD WINAPI t_sleeper(LPVOID p) { Sleep((DWORD)(ULONG_PTR)p); InterlockedIncrement(&counter); return 0; }
int WINAPI WinMain(HINSTANCE hi, HINSTANCE hp, LPSTR cmd, int show)
{
    { char rp[MAX_PATH] = "threads_results.txt"; if (cmd && *cmd) { int i = 0; while (*cmd == ' ' || *cmd == '"') cmd++; while (*cmd && *cmd != '"' && i < MAX_PATH - 1) rp[i++] = *cmd++; rp[i] = 0; }
      outf = CreateFileA(rp, GENERIC_WRITE, FILE_SHARE_READ, NULL, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL); if (outf == INVALID_HANDLE_VALUE) outf = CreateFileA(rp, GENERIC_WRITE, 0, NULL, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL); P("# threads start\n"); }
    main_tid = GetCurrentThreadId(); DWORD tid = 0;
    /* basic create / run / join */
    HANDLE t = CreateThread(NULL, 0, t_basic, (LPVOID)(LONG_PTR)42, 0, &tid); check_true("thread.CreateThread", t != NULL, GetLastError());
    check("thread.wait_join", WAIT_OBJECT_0, WaitForSingleObject(t, 10000)); DWORD ec = 0; check("thread.GetExitCodeThread.ok", 1, GetExitCodeThread(t, &ec)); check("thread.exitcode", 1234, ec);
    check("thread.param_passed", 42, flag); check_true("thread.id.differs", tid != 0 && tid != main_tid, tid); check("thread.GetCurrentThreadId.inside", tid, thr_tid); CloseHandle(t);
    /* still-running exit code, event hand-over */
    evt_a = CreateEventA(NULL, FALSE, FALSE, NULL); evt_b = CreateEventA(NULL, FALSE, FALSE, NULL); flag = 0; t = CreateThread(NULL, 0, t_wait_evt, NULL, 0, &tid);
    Sleep(50); GetExitCodeThread(t, &ec); check("thread.exitcode.still_active", STILL_ACTIVE, ec); check("thread.not_yet_signalled", 0, flag);
    SetEvent(evt_a); check("event.wait_for_thread_signal", WAIT_OBJECT_0, WaitForSingleObject(evt_b, 10000)); check("event.flag_set_by_thread", 77, flag); WaitForSingleObject(t, 10000); CloseHandle(t);
    check("event.wait_timeout", WAIT_TIMEOUT, WaitForSingleObject(evt_a, 30));
    /* mutex: thread blocks while main owns it */
    mtx = CreateMutexA(NULL, TRUE, NULL); flag = 0; t = CreateThread(NULL, 0, t_mutex, NULL, 0, &tid); Sleep(60); check("mutex.thread_blocked_while_owned", 0, flag);
    ReleaseMutex(mtx); check("mutex.thread_finishes", WAIT_OBJECT_0, WaitForSingleObject(t, 10000)); check("mutex.thread_acquired", 5, flag); CloseHandle(t);
    SetLastError(0); BOOL r = ReleaseMutex(mtx); DWORD le = GetLastError(); check("mutex.release_not_owner.result", 0, r); check("mutex.release_not_owner.error", 288, le);
    /* semaphore */
    sem = CreateSemaphoreA(NULL, 0, 100, NULL); counter = 0; t = CreateThread(NULL, 0, t_sem, NULL, 0, &tid); ReleaseSemaphore(sem, 3, NULL); Sleep(60); check("sem.three_consumed", 3, counter); ReleaseSemaphore(sem, 2, NULL);
    check("sem.thread_done", WAIT_OBJECT_0, WaitForSingleObject(t, 10000)); check("sem.five_consumed", 5, counter); CloseHandle(t);
    /* critical section under contention */
    InitializeCriticalSection(&cs); cs_counter = 0; HANDLE th[4]; for (int i = 0; i < 4; i++) th[i] = CreateThread(NULL, 0, t_cs, NULL, 0, NULL);
    check("cs.all_done", WAIT_OBJECT_0, WaitForMultipleObjects(4, th, TRUE, 30000)); check("cs.counter_exact", 8000, cs_counter); for (int i = 0; i < 4; i++) CloseHandle(th[i]); DeleteCriticalSection(&cs);
    /* TLS per thread */
    tls_idx = TlsAlloc(); TlsSetValue(tls_idx, (LPVOID)7); HANDLE t1 = CreateThread(NULL, 0, t_tls, (LPVOID)100, 0, NULL), t2 = CreateThread(NULL, 0, t_tls, (LPVOID)200, 0, NULL);
    WaitForSingleObject(t1, 10000); WaitForSingleObject(t2, 10000); DWORD e1 = 0, e2 = 0; GetExitCodeThread(t1, &e1); GetExitCodeThread(t2, &e2); check("tls.thread1", 100, e1); check("tls.thread2", 200, e2); check("tls.main_unchanged", 7, (long long)(ULONG_PTR)TlsGetValue(tls_idx));
    CloseHandle(t1); CloseHandle(t2); TlsFree(tls_idx);
    /* SRW lock + condition variable (ntdll waits by thread id internally) */
    flag = 0; cv_ready = 0; t = CreateThread(NULL, 0, t_cv, NULL, 0, NULL); Sleep(50); check("cv.waiting", 0, flag);
    AcquireSRWLockExclusive(&srw); cv_ready = 1; ReleaseSRWLockExclusive(&srw); WakeConditionVariable(&cv); check("cv.woken", WAIT_OBJECT_0, WaitForSingleObject(t, 10000)); check("cv.flag", 99, flag); CloseHandle(t);
    /* many threads, interlocked */
    counter = 0; HANDLE many[16]; for (int i = 0; i < 16; i++) many[i] = CreateThread(NULL, 0, t_inc, NULL, 0, NULL);
    check("many.wait_all", WAIT_OBJECT_0, WaitForMultipleObjects(16, many, TRUE, 30000)); check("many.counter", 16000, counter); for (int i = 0; i < 16; i++) CloseHandle(many[i]);
    /* WaitForMultipleObjects any */
    HANDLE ev1 = CreateEventA(NULL, TRUE, FALSE, NULL), ev2 = CreateEventA(NULL, TRUE, FALSE, NULL), pair[2] = { ev1, ev2 }; SetEvent(ev2); check("wait_any.index", WAIT_OBJECT_0 + 1, WaitForMultipleObjects(2, pair, FALSE, 100));
    check("wait_all.timeout", WAIT_TIMEOUT, WaitForMultipleObjects(2, pair, TRUE, 30)); SetEvent(ev1); check("wait_all.both", WAIT_OBJECT_0, WaitForMultipleObjects(2, pair, TRUE, 100)); CloseHandle(ev1); CloseHandle(ev2);
    /* ExitThread code, suspended start */
    t = CreateThread(NULL, 0, t_exit, NULL, 0, NULL); WaitForSingleObject(t, 10000); GetExitCodeThread(t, &ec); check("thread.ExitThread.code", 4321, ec); CloseHandle(t);
    counter = 0; t = CreateThread(NULL, 0, t_sleeper, (LPVOID)1, CREATE_SUSPENDED, NULL); Sleep(60); check("thread.suspended_not_run", 0, counter); check("thread.ResumeThread.previous_count", 1, ResumeThread(t));
    check("thread.resumed_runs", WAIT_OBJECT_0, WaitForSingleObject(t, 10000)); check("thread.resumed_counter", 1, counter); CloseHandle(t);
    /* Sleep ordering across threads */
    counter = 0; HANDLE s1 = CreateThread(NULL, 0, t_sleeper, (LPVOID)150, 0, NULL), s2 = CreateThread(NULL, 0, t_sleeper, (LPVOID)10, 0, NULL); Sleep(80); check("sleep.short_one_done_first", 1, counter);
    WaitForSingleObject(s1, 10000); check("sleep.both_done", 2, counter); CloseHandle(s1); CloseHandle(s2);
    P("SUMMARY total=%d fail=%d\n", ntotal, nfail); if (outf != INVALID_HANDLE_VALUE) CloseHandle(outf); return nfail != 0;
}
