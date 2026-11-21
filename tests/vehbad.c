/* vehbad: a vectored handler that calls through a garbage pointer while handling a RaiseException (Session 8q, Wow.exe "Exit Game").
   On Windows the call faults at an EIP outside every module and the access violation is dispatched like any other (nested, VEH then SEH);
   ntlayer used to refuse to dispatch faults whose rip is in no known module and died with a fatal [SEGV]. Worker threads sit in syscalls
   while main calls ExitProcess, as at Wow's exit. Windows prints VEHBAD_AV ... VEHBAD_OK and exits 0. */
#include <windows.h>
#include <stdio.h>
#define BAD ((DWORD)0x8950fce4)
static void out(const char *s) { DWORD w; WriteFile(GetStdHandle(STD_OUTPUT_HANDLE), s, (DWORD)strlen(s), &w, NULL); }
static volatile LONG avs, raised;
static LONG CALLBACK veh(EXCEPTION_POINTERS *ep)
{
    EXCEPTION_RECORD *er = ep->ExceptionRecord; CONTEXT *c = ep->ContextRecord;
    if (er->ExceptionCode == 0x6ba) {                       /* the software exception: handler calls a dead pointer, like Wow's */
        raised++; void (*volatile f)(void) = (void (*)(void))BAD; f(); return EXCEPTION_CONTINUE_EXECUTION;
    }
    if (er->ExceptionCode == EXCEPTION_ACCESS_VIOLATION && (DWORD)er->ExceptionAddress == BAD && c->Eip == BAD) {
        char b[160]; sprintf(b, "VEHBAD_AV addr=%p info=%lu,%#lx\n", er->ExceptionAddress, er->ExceptionInformation[0], er->ExceptionInformation[1]); out(b);
        avs++; c->Eip = *(DWORD *)c->Esp; c->Esp += 4;     /* "return" from the bad call */
        return EXCEPTION_CONTINUE_EXECUTION;
    }
    return EXCEPTION_CONTINUE_SEARCH;
}
static DWORD WINAPI spin(void *p) { for (;;) Sleep(5); }
static DWORD WINAPI block(void *p) { WaitForSingleObject((HANDLE)p, INFINITE); return 0; }
int main(void)
{
    HANDLE ev = CreateEventA(NULL, TRUE, FALSE, NULL);
    CreateThread(NULL, 0, spin, NULL, 0, NULL); CreateThread(NULL, 0, block, ev, 0, NULL);
    AddVectoredExceptionHandler(1, veh); Sleep(20);
    RaiseException(0x6ba, 0, 0, NULL);
    char b[96]; sprintf(b, "VEHBAD_OK raised=%ld avs=%ld\n", raised, avs); out(b);
    ExitProcess(0);
}
