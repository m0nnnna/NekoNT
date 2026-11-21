/* exitwait: ExitProcess must end the other threads before DLL_PROCESS_DETACH (Session 8p). NtTerminateProcess(NULL) in RtlExitUserProcess
   kills every other thread, so a DLL that joins its worker threads in DllMain(PROCESS_DETACH) returns at once on Windows.
   Build twice: -DEXW_DLL -> exitwaitd32.dll, plain -> exitwait32.exe. Windows prints EXW_DETACH ran=0 w1=0 w2=0. */
#include <windows.h>
#include <stdio.h>
static void out(const char *s) { DWORD w; WriteFile(GetStdHandle(STD_OUTPUT_HANDLE), s, (DWORD)strlen(s), &w, NULL); }
#ifdef EXW_DLL
static HANDLE th[2]; static volatile LONG *ctr;
__declspec(dllexport) void exw_set(HANDLE a, HANDLE b, volatile LONG *c) { th[0] = a; th[1] = b; ctr = c; }
BOOL WINAPI DllMain(HINSTANCE h, DWORD reason, LPVOID res)
{
    if (reason == DLL_PROCESS_DETACH && ctr) {
        char b[160]; DWORD t0 = GetTickCount(); LONG c1 = *ctr; Sleep(60); LONG c2 = *ctr;
        DWORD w1 = WaitForSingleObject(th[0], 5000), w2 = WaitForSingleObject(th[1], 5000);
        sprintf(b, "EXW_DETACH ran=%d w1=%lu w2=%lu ms=%lu term=%d\n", c2 != c1, w1, w2, GetTickCount() - t0, res != NULL); out(b);
    }
    return TRUE;
}
#else
static volatile LONG counter; static HANDLE ev;
static DWORD WINAPI spin(void *p) { for (;;) { InterlockedIncrement(&counter); Sleep(5); } }
static DWORD WINAPI block(void *p) { WaitForSingleObject(ev, INFINITE); return 0; }
int main(void)
{
    ev = CreateEventA(NULL, TRUE, FALSE, NULL);
    HANDLE a = CreateThread(NULL, 0, spin, NULL, 0, NULL), b = CreateThread(NULL, 0, block, NULL, 0, NULL);
    HMODULE d = LoadLibraryA("exitwaitd32.dll"); if (!d) { out("EXW_FAIL noload\n"); return 1; }
    void (*set)(HANDLE, HANDLE, volatile LONG *) = (void *)GetProcAddress(d, "exw_set"); if (!set) { out("EXW_FAIL noexport\n"); return 1; }
    set(a, b, &counter); Sleep(50); out("EXW_START\n");
    ExitProcess(0);
}
#endif
