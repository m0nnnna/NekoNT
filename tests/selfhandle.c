/* A real handle to the caller's own process, made inheritable: the flag is kept, CreateProcess accepts it in an explicit
 * handle list, and the child can use it. Chromium's crash reporter starts its handler this way.
 * usage: selfhandle.exe <result file>          (it runs itself again as the child) */
#include <windows.h>
#include <stdio.h>
#include <stdlib.h>

static FILE *out;
static int checks, failed;

static void check(int ok, const char *how, const char *what, unsigned long got)
{
    checks++;
    if (!ok)
    {
        failed++;
        fprintf(out, "FAIL %s: %s (got %lu)\n", how, what, got);
    }
}

static int inherits(HANDLE h)
{
    DWORD flags = 0;
    return GetHandleInformation(h, &flags) ? (flags & HANDLE_FLAG_INHERIT) != 0 : -1;
}

/* starts this program as a child that is given only h, and returns what the child found */
static void pass_to_child(const char *how, HANDLE h)
{
    STARTUPINFOEXW si = { { sizeof(si) } };
    PROCESS_INFORMATION pi;
    WCHAR self[MAX_PATH], cmd[MAX_PATH + 80];
    SIZE_T size = 0;
    DWORD code = 999;
    BOOL ok;

    InitializeProcThreadAttributeList(NULL, 1, 0, &size);
    si.lpAttributeList = malloc(size);
    InitializeProcThreadAttributeList(si.lpAttributeList, 1, 0, &size);
    UpdateProcThreadAttribute(si.lpAttributeList, 0, PROC_THREAD_ATTRIBUTE_HANDLE_LIST, &h, sizeof(h), NULL, NULL);
    GetModuleFileNameW(NULL, self, MAX_PATH);
    swprintf(cmd, ARRAYSIZE(cmd), L"\"%s\" child %lu %lu", self, (unsigned long)(ULONG_PTR)h, GetCurrentProcessId());
    ok = CreateProcessW(self, cmd, NULL, NULL, TRUE, EXTENDED_STARTUPINFO_PRESENT, NULL, NULL, &si.StartupInfo, &pi);
    check(ok, how, "CreateProcess with it in the handle list", ok ? 0 : GetLastError());
    if (ok)
    {
        WaitForSingleObject(pi.hProcess, 10000);
        GetExitCodeProcess(pi.hProcess, &code);
        check(code == 0, how, "child sees the parent through the handle (exit code)", code);
        CloseHandle(pi.hProcess);
        CloseHandle(pi.hThread);
    }
    DeleteProcThreadAttributeList(si.lpAttributeList);
    free(si.lpAttributeList);
}

int wmain(int argc, wchar_t **argv)
{
    HANDLE h;
    BOOL ok;

    if (argc == 4 && !wcscmp(argv[1], L"child"))
    {
        HANDLE parent = (HANDLE)(ULONG_PTR)wcstoul(argv[2], NULL, 10);
        DWORD want = wcstoul(argv[3], NULL, 10), got = GetProcessId(parent);
        if (got != want) return 1;
        return WaitForSingleObject(parent, 0) == WAIT_TIMEOUT ? 0 : 2; /* the parent is still running */
    }
    if (argc < 2 || !(out = _wfopen(argv[1], L"w")))
        return 2;

    /* 1: OpenProcess on our own id, asking for an inheritable handle */
    h = OpenProcess(PROCESS_ALL_ACCESS, TRUE, GetCurrentProcessId());
    check(h != NULL, "open", "OpenProcess", GetLastError());
    if (h)
    {
        check(inherits(h) == 1, "open", "is inheritable", inherits(h));
        pass_to_child("open", h);
        CloseHandle(h);
    }
    h = OpenProcess(PROCESS_ALL_ACCESS, FALSE, GetCurrentProcessId());
    if (h)
    {
        check(inherits(h) == 0, "open", "not inheritable unless asked", inherits(h));
        CloseHandle(h);
    }

    /* 2: a real handle duplicated from the pseudo handle */
    h = NULL;
    ok = DuplicateHandle(GetCurrentProcess(), GetCurrentProcess(), GetCurrentProcess(), &h, 0, TRUE, DUPLICATE_SAME_ACCESS);
    check(ok, "duplicate", "DuplicateHandle", GetLastError());
    if (ok)
    {
        check(inherits(h) == 1, "duplicate", "is inheritable", inherits(h));
        pass_to_child("duplicate", h);
        CloseHandle(h);
    }

    /* 3: the flag changed after the handle was made */
    h = NULL;
    ok = DuplicateHandle(GetCurrentProcess(), GetCurrentProcess(), GetCurrentProcess(), &h, 0, FALSE, DUPLICATE_SAME_ACCESS);
    if (ok)
    {
        check(inherits(h) == 0, "set", "starts not inheritable", inherits(h));
        ok = SetHandleInformation(h, HANDLE_FLAG_INHERIT, HANDLE_FLAG_INHERIT);
        check(ok && inherits(h) == 1, "set", "can be made inheritable", inherits(h));
        pass_to_child("set", h);
        CloseHandle(h);
    }

    fprintf(out, "%d checks, %d failed\n%s\n", checks, failed, failed ? "SELFHANDLE FAIL" : "SELFHANDLE OK");
    fclose(out);
    return failed != 0;
}
