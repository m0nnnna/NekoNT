/* ObjectBasicInformation.GrantedAccess of a file handle says what it was opened for, with the generic rights mapped, and a duplicate
 * keeps it (DUPLICATE_SAME_ACCESS) or holds what it asked for. Chromium's Mojo reads it before sending a file handle to another process
 * and CHECKs when a handle it opened read-only looks writable (WebView2's component unpacker died on FILE_ALL_ACCESS).
 * usage: gacc.exe <result file> */
#include <windows.h>
#include <winternl.h>
#include <stdio.h>

typedef struct { ULONG Attributes; ACCESS_MASK GrantedAccess; ULONG HandleCount, PointerCount; ULONG Reserved[10]; } BASIC_INFO;
typedef NTSTATUS (NTAPI *query_object_fn)(HANDLE, int, void *, ULONG, ULONG *);
static query_object_fn query;
static FILE *out;
static int checks, failed;

static ACCESS_MASK granted(HANDLE h)
{
    BASIC_INFO bi = { 0 }; ULONG ret = 0;
    NTSTATUS st = query(h, 0, &bi, sizeof bi, &ret);
    return st ? 0xdeadbeef : bi.GrantedAccess;
}

static void expect(const char *what, HANDLE h, ACCESS_MASK want)
{
    ACCESS_MASK got = granted(h);
    checks++;
    if (got != want) { failed++; fprintf(out, "FAIL %s: GrantedAccess %#lx, want %#lx\n", what, (unsigned long)got, (unsigned long)want); }
}

int wmain(int argc, wchar_t **argv)
{
    if (argc < 2 || !(out = _wfopen(argv[1], L"w"))) return 2;
    query = (query_object_fn)GetProcAddress(GetModuleHandleW(L"ntdll.dll"), "NtQueryObject");
    wchar_t path[MAX_PATH]; GetModuleFileNameW(NULL, path, MAX_PATH);
    HANDLE r = CreateFileW(path, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, NULL, OPEN_EXISTING, 0, NULL);
    if (r == INVALID_HANDLE_VALUE) { fprintf(out, "FAIL open %lu\n", GetLastError()); fclose(out); return 1; }
    expect("GENERIC_READ", r, FILE_GENERIC_READ);
    HANDLE d = NULL;
    DuplicateHandle(GetCurrentProcess(), r, GetCurrentProcess(), &d, 0, FALSE, DUPLICATE_SAME_ACCESS);
    expect("dup same access", d, FILE_GENERIC_READ); CloseHandle(d);
    DuplicateHandle(GetCurrentProcess(), r, GetCurrentProcess(), &d, FILE_READ_DATA | SYNCHRONIZE, FALSE, 0);
    expect("dup FILE_READ_DATA", d, FILE_READ_DATA | SYNCHRONIZE); CloseHandle(d);
    CloseHandle(r);
    wchar_t tmp[MAX_PATH]; GetTempPathW(MAX_PATH, tmp); wcscat(tmp, L"gacc.tmp");
    HANDLE w = CreateFileW(tmp, GENERIC_READ | GENERIC_WRITE, 0, NULL, CREATE_ALWAYS, FILE_FLAG_DELETE_ON_CLOSE, NULL);
    if (w == INVALID_HANDLE_VALUE) { fprintf(out, "FAIL create %lu\n", GetLastError()); fclose(out); return 1; }
    expect("GENERIC_READ|GENERIC_WRITE|DELETE", w, FILE_GENERIC_READ | FILE_GENERIC_WRITE | DELETE);
    CloseHandle(w);
    if (!failed) fprintf(out, "GACC OK (%d checks)\n", checks);
    fclose(out);
    return failed != 0;
}
