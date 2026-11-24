/* Stack overflow test: unbounded recursion on the main thread, a CreateThread thread and a fiber must raise
   STATUS_STACK_OVERFLOW (0xC00000FD) near the bottom of the ~1MB reserve, like Windows. A VEH catches it and
   resumes at bail() on a fresh stack pointer. Prints one line per case; writes them to C:\stkovf.txt too. */
#include <windows.h>
#include <stdio.h>
static volatile DWORD g_code; static volatile ULONG_PTR g_addr; static volatile int g_depth; static ULONG_PTR g_top, g_lo, g_hi;
static FILE *g_out;
static void out(const char *s) { fputs(s, stdout); fflush(stdout); if (g_out) { fputs(s, g_out); fflush(g_out); } }
static int __attribute__((noinline)) rec(int n) { volatile char buf[256]; buf[0] = (char)n; g_depth = n; return rec(n + 1) + buf[0]; }
static CONTEXT g_resume; static volatile int g_hit;
static LONG CALLBACK veh(EXCEPTION_POINTERS *ep)
{
    DWORD c = ep->ExceptionRecord->ExceptionCode; if (c != 0xC00000FD && c != 0xC0000005) return EXCEPTION_CONTINUE_SEARCH;
    if (g_hit) return EXCEPTION_CONTINUE_SEARCH;
    g_hit = 1; g_code = c; g_addr = ep->ExceptionRecord->NumberParameters >= 2 ? ep->ExceptionRecord->ExceptionInformation[1] : 0;
    NT_TIB *tib = (NT_TIB *)NtCurrentTeb(); g_lo = (ULONG_PTR)tib->StackLimit; g_hi = (ULONG_PTR)tib->StackBase;
    *ep->ContextRecord = g_resume; return EXCEPTION_CONTINUE_EXECUTION;
}
static void run(const char *what)
{
    char b[300]; g_hit = 0; g_code = 0; g_depth = 0;
    NT_TIB *tib = (NT_TIB *)NtCurrentTeb(); ULONG_PTR base = (ULONG_PTR)tib->StackBase;
    MEMORY_BASIC_INFORMATION mbi; VirtualQuery((void *)(base - 1), &mbi, sizeof mbi); ULONG_PTR alloc = (ULONG_PTR)mbi.AllocationBase;
    volatile int once = 0; RtlCaptureContext(&g_resume);
    if (!once) { once = 1; rec(0); }
    snprintf(b, sizeof b, "%s: code=%#lx depth=%d used=%lluKB addr=%#llx reserve=%lluKB limit_after=%#llx base=%#llx %s\n", what, g_code, g_depth,
             (unsigned long long)(base - g_addr) / 1024, (unsigned long long)g_addr, (unsigned long long)(base - alloc) / 1024,
             (unsigned long long)g_lo, (unsigned long long)g_hi, g_code == 0xC00000FD ? "OK" : "FAIL");
    out(b);
}
static DWORD WINAPI th(void *p) { run("thread"); return 0; }
static void *g_main_fiber;
static void WINAPI fib(void *p) { run("fiber"); SwitchToFiber(g_main_fiber); }
int main(void)
{
    g_out = fopen("C:\\stkovf.txt", "w");
    AddVectoredExceptionHandler(1, veh);
    run("main");
    HANDLE h = CreateThread(NULL, 0, th, NULL, 0, NULL); WaitForSingleObject(h, INFINITE);
    g_main_fiber = ConvertThreadToFiber(NULL); void *f = CreateFiber(0, fib, NULL); SwitchToFiber(f);
    out("done\n");
    return 0;
}
