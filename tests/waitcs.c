/* Five threads (main and four workers) contend for one critical section, for NT_WAITSTAT's per-lock summary: the waits must group under the
   address of `hot` and the sampled callers must name `grab`. Runs 25 s. */
#include <windows.h>
#include <stdio.h>
CRITICAL_SECTION hot;
static volatile LONG stop;
static volatile unsigned sink;
static void spin_work(int n) { for (int i = 0; i < n; i++) sink += i; }
__attribute__((noinline)) void grab(void) { EnterCriticalSection(&hot); spin_work(4000); LeaveCriticalSection(&hot); }
static DWORD WINAPI worker(void *p) { while (!stop) { grab(); spin_work(1000); } return 0; }
int main(int argc, char **argv)
{
    InitializeCriticalSection(&hot);
    HANDLE t[4]; for (int i = 0; i < 4; i++) t[i] = CreateThread(0, 0, worker, 0, 0, 0);
    long n = 0; for (DWORD t0 = GetTickCount(); GetTickCount() - t0 < 25000; n++) { grab(); spin_work(1000); }
    stop = 1; WaitForMultipleObjects(4, t, TRUE, 5000);
    FILE *o = fopen(argc > 1 ? argv[1] : "C:\\waitcs.txt", "w"); if (o) { fprintf(o, "main grabs=%ld\n", n); fclose(o); }
    return 0;
}
