/* fs base cleared by guest code (Zen3+ clears the base when a null selector is loaded into fs: mov ax,fs / mov fs,ax),
   then the direct-patched ntdll syscalls (QPC, alert-by-id, keyed events via SRW contention). */
#include <windows.h>
#include <stdio.h>
static SRWLOCK l = SRWLOCK_INIT; static volatile LONG cnt;
static void fsnull(void) { __asm__ volatile("movw %%fs, %%ax\n\tmovw %%ax, %%fs" ::: "rax"); }
static DWORD WINAPI w(void *p) { for (int i = 0; i < 200000; i++) { if ((i & 63) == 0) fsnull(); AcquireSRWLockExclusive(&l); cnt++; ReleaseSRWLockExclusive(&l); } return 0; }
int main(void) {
    LARGE_INTEGER c; HANDLE h[4];
    for (int i = 0; i < 1000; i++) { fsnull(); QueryPerformanceCounter(&c); }
    printf("FS0 qpc ok\n"); fflush(stdout);
    for (int i = 0; i < 4; i++) h[i] = CreateThread(0, 0, w, 0, 0, 0);
    WaitForMultipleObjects(4, h, TRUE, INFINITE);
    printf("FS0 srw ok cnt=%ld\n", cnt); return 0;
}
