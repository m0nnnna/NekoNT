/* SwitchToThread / Sleep(0) cost with a second (busy) thread alive. WoW's main thread calls NtYieldExecution ~80 times/s from spin-waits; on
   Windows/Wine it returns in about a microsecond, ntlayer's par mode used to sleep 200 us (baton hand-over for NT_SERIAL). Also times the
   NtQueryPerformanceCounter round trip. Build: x86_64-w64-mingw32-gcc -O2 -o yield0.exe yield0.c   Prints average microseconds per call. */
#include <windows.h>
#include <stdio.h>

static volatile LONG stop;
static DWORD WINAPI spinner(void *p) { (void)p; while (!stop) YieldProcessor(); return 0; }
static double now_us(void) { LARGE_INTEGER c, f; QueryPerformanceCounter(&c); QueryPerformanceFrequency(&f); return c.QuadPart * 1e6 / f.QuadPart; }

int main(void)
{
    HANDLE t = CreateThread(NULL, 0, spinner, NULL, 0, NULL);
    Sleep(50);
    const int N = 2000; double t0, t1;
    t0 = now_us(); for (int i = 0; i < N; i++) SwitchToThread(); t1 = now_us();
    printf("SwitchToThread: %.2f us/call\n", (t1 - t0) / N);
    t0 = now_us(); for (int i = 0; i < N; i++) Sleep(0); t1 = now_us();
    printf("Sleep(0): %.2f us/call\n", (t1 - t0) / N);
    LARGE_INTEGER c; t0 = now_us(); for (int i = 0; i < 100000; i++) QueryPerformanceCounter(&c); t1 = now_us();
    printf("QueryPerformanceCounter: %.3f us/call\n", (t1 - t0) / 100000);
    stop = 1; WaitForSingleObject(t, INFINITE);
    return 0;
}
