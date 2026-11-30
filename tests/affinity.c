/* affinity.exe - which processors nekoNT says a program may use (ours). Every answer must name the processors GetSystemInfo counts.
   usage: affinity.exe <result-file>        Reports only: nekoNT does not pin threads, so what a Set call changes is not checked.
   Build and run (64- and 32-bit, nekoNT or Proton-GE as the reference): tests/affinity_run.sh */
#include <windows.h>
#include <stdio.h>

typedef LONG (WINAPI *ntqit_t)(HANDLE, int, void *, ULONG, ULONG *);
typedef struct { LONG ExitStatus; void *Teb; HANDLE Process, Thread; ULONG_PTR AffinityMask; LONG Priority, BasePriority; } tbi_t;
static FILE *res;
static int pass, fail;
#define CHECK(what, ok, got) do { if (ok) pass++; else { fail++; fprintf(res, "FAIL %s: got %#llx\n", what, (unsigned long long)(got)); } } while (0)

static HANDLE gate;
static DWORD WINAPI idle(void *a) { (void)a; WaitForSingleObject(gate, 20000); return 0; }

static void check_thread(const char *name, HANDLE t, ULONG_PTR full)
{
    char what[80];
    ntqit_t q = (ntqit_t)(void *)GetProcAddress(GetModuleHandleA("ntdll.dll"), "NtQueryInformationThread");
    tbi_t b; memset(&b, 0, sizeof b);
    LONG st = q(t, 0, &b, sizeof b, 0);
    snprintf(what, sizeof what, "%s: ThreadBasicInformation affinity", name);
    CHECK(what, !st && b.AffinityMask == full, b.AffinityMask);
    DWORD_PTR was = SetThreadAffinityMask(t, 1);
    snprintf(what, sizeof what, "%s: SetThreadAffinityMask returns the old mask", name);
    CHECK(what, was == full, was);
    DWORD_PTR back = SetThreadAffinityMask(t, full);
    snprintf(what, sizeof what, "%s: setting it back succeeds", name);
    CHECK(what, back != 0, back);
}

int main(int argc, char **argv)
{
    if (argc < 2 || !(res = fopen(argv[1], "w"))) return 2;
    SYSTEM_INFO si, nsi; GetSystemInfo(&si); GetNativeSystemInfo(&nsi);
    DWORD n = si.dwNumberOfProcessors;
    ULONG_PTR full = n >= 8 * sizeof(ULONG_PTR) ? ~(ULONG_PTR)0 : ((ULONG_PTR)1 << n) - 1;
    fprintf(res, "processors %lu mask %#llx\n", (unsigned long)n, (unsigned long long)full);
    CHECK("more than one processor on this machine", n > 1, n);
    CHECK("GetSystemInfo mask", si.dwActiveProcessorMask == full, si.dwActiveProcessorMask);
    CHECK("GetNativeSystemInfo mask", nsi.dwActiveProcessorMask == full, nsi.dwActiveProcessorMask);
    DWORD_PTR pm = 0, sm = 0; BOOL ok = GetProcessAffinityMask(GetCurrentProcess(), &pm, &sm);
    CHECK("GetProcessAffinityMask: process", ok && pm == full, pm);
    CHECK("GetProcessAffinityMask: system", ok && sm == full, sm);
    if (argc > 2) { fclose(res); Sleep(5000); return 0; }   /* the child below: it only has to exist */
    {
        char self[MAX_PATH], cl[2 * MAX_PATH + 16]; GetModuleFileNameA(0, self, sizeof self);
        snprintf(cl, sizeof cl, "\"%s\" C:\\affinity-child.txt child", self);
        STARTUPINFOA su = { sizeof su }; PROCESS_INFORMATION pi; DWORD_PTR cm = 0, cs = 0;
        BOOL made = CreateProcessA(self, cl, 0, 0, FALSE, 0, 0, 0, &su, &pi);
        BOOL got = made && GetProcessAffinityMask(pi.hProcess, &cm, &cs);
        CHECK("GetProcessAffinityMask of a child process", got && cm == full, cm);
        if (made) { TerminateProcess(pi.hProcess, 0); WaitForSingleObject(pi.hProcess, 10000); }
    }
    check_thread("this thread", GetCurrentThread(), full);
    gate = CreateEventA(0, TRUE, FALSE, 0);
    HANDLE t = CreateThread(0, 0, idle, 0, 0, 0);
    Sleep(100);
    check_thread("another thread", t, full);
    SetEvent(gate); WaitForSingleObject(t, 20000);
    CHECK("SetProcessAffinityMask with every processor", SetProcessAffinityMask(GetCurrentProcess(), full), GetLastError());
    fprintf(res, "SUMMARY pass=%d fail=%d\n", pass, fail);
    fclose(res);
    return fail != 0;
}
