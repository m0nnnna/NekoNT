/* Unhandled exception on a worker thread must terminate the whole process with the exception code, like Windows
   (BaseThreadStartup -> UnhandledExceptionFilter -> ExitProcess). Main waits 5 s and would print ALIVE / exit 7 if it survived.
   Expected: exit code 0xC0000005, no "ALIVE". With argument "filter": a SetUnhandledExceptionFilter filter that returns
   EXCEPTION_EXECUTE_HANDLER runs first (prints FILTER) and the process still ends with 0xC0000005. */
#include <windows.h>
#include <stdio.h>
static LONG WINAPI filt(EXCEPTION_POINTERS *e) { printf("FILTER %08lx\n", e->ExceptionRecord->ExceptionCode); fflush(stdout); return EXCEPTION_EXECUTE_HANDLER; }
static DWORD WINAPI worker(void *p) { Sleep(200); *(volatile int *)16 = 1; return 0; }
int main(int argc, char **argv)
{
    if (argc > 1) SetUnhandledExceptionFilter(filt);
    printf("START\n"); fflush(stdout);
    CreateThread(NULL, 0, worker, NULL, 0, NULL);
    Sleep(5000);
    printf("ALIVE\n"); fflush(stdout);
    return 7;
}
