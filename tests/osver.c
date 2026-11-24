/* OS version probe: every place an app reads the Windows version from (RtlGetVersion, GetVersionExW, VerifyVersionInfoW,
   RtlGetNtVersionNumbers, KUSER_SHARED_DATA, PEB, the CurrentVersion registry key, kernel32.dll's file version).
   Writes to stdout and C:\osver<bits>.txt. Build x86_64 and i686 (the WoW64 PEB32 path). */
#include <windows.h>
#include <stdio.h>
static FILE *g_out;
static void out(const char *fmt, ...) { char b[512]; va_list ap; va_start(ap, fmt); vsnprintf(b, sizeof b, fmt, ap); va_end(ap); fputs(b, stdout); if (g_out) fputs(b, g_out); }
static void regs(const wchar_t *name)
{
    HKEY k; if (RegOpenKeyExW(HKEY_LOCAL_MACHINE, L"SOFTWARE\\Microsoft\\Windows NT\\CurrentVersion", 0, KEY_READ, &k)) { out("reg open failed\n"); return; }
    BYTE b[512]; DWORD n = sizeof b - 2, t = 0; LONG r = RegQueryValueExW(k, name, 0, &t, b, &n); b[n] = b[n + 1] = 0;
    if (r) out("reg %ls: err %ld\n", name, r); else if (t == REG_DWORD) out("reg %ls = %lu\n", name, *(DWORD *)b); else out("reg %ls = \"%ls\"\n", name, (wchar_t *)b);
    RegCloseKey(k);
}
int main(void)
{
    char fn[32]; snprintf(fn, sizeof fn, "C:\\osver%d.txt", (int)sizeof(void *) * 8); g_out = fopen(fn, "w");
    LONG (WINAPI *rgv)(OSVERSIONINFOEXW *) = (void *)GetProcAddress(GetModuleHandleA("ntdll"), "RtlGetVersion");
    OSVERSIONINFOEXW v = { sizeof v }; rgv(&v);
    out("RtlGetVersion %lu.%lu.%lu sp %u.%u type %u suite %#x csd \"%ls\"\n", v.dwMajorVersion, v.dwMinorVersion, v.dwBuildNumber, v.wServicePackMajor, v.wServicePackMinor, v.wProductType, v.wSuiteMask, v.szCSDVersion);
    OSVERSIONINFOEXW g = { sizeof g }; GetVersionExW((OSVERSIONINFOW *)&g); out("GetVersionExW %lu.%lu.%lu platform %lu\n", g.dwMajorVersion, g.dwMinorVersion, g.dwBuildNumber, g.dwPlatformId);
    DWORD gv = GetVersion(); out("GetVersion %#lx\n", gv);
    void (WINAPI *ntv)(DWORD *, DWORD *, DWORD *) = (void *)GetProcAddress(GetModuleHandleA("ntdll"), "RtlGetNtVersionNumbers");
    if (ntv) { DWORD a, b2, c; ntv(&a, &b2, &c); out("RtlGetNtVersionNumbers %lu.%lu build %#lx\n", a, b2, c); }
    OSVERSIONINFOEXW q = { sizeof q }; q.dwMajorVersion = 10; q.dwMinorVersion = 0; q.dwBuildNumber = 18362;
    DWORDLONG m = 0; m = VerSetConditionMask(m, VER_MAJORVERSION, VER_GREATER_EQUAL); m = VerSetConditionMask(m, VER_MINORVERSION, VER_GREATER_EQUAL); m = VerSetConditionMask(m, VER_BUILDNUMBER, VER_GREATER_EQUAL);
    out("VerifyVersionInfo(>=10.0.18362) = %d err %lu\n", VerifyVersionInfoW(&q, VER_MAJORVERSION | VER_MINORVERSION | VER_BUILDNUMBER, m), GetLastError());
    volatile BYTE *ku = (BYTE *)0x7ffe0000;
    out("KUSD build %lu major %lu minor %lu product %lu arch %u\n", *(ULONG *)(ku + 0x260), *(ULONG *)(ku + 0x26c), *(ULONG *)(ku + 0x270), *(ULONG *)(ku + 0x264), *(USHORT *)(ku + 0x26a));
    BYTE *peb = *(BYTE **)((BYTE *)NtCurrentTeb() + (sizeof(void *) == 8 ? 0x60 : 0x30));
#ifdef _WIN64
    out("PEB %lu.%lu build %u csd %u platform %lu\n", *(ULONG *)(peb + 0x118), *(ULONG *)(peb + 0x11c), *(USHORT *)(peb + 0x120), *(USHORT *)(peb + 0x122), *(ULONG *)(peb + 0x124));
#else
    out("PEB32 %lu.%lu build %u csd %u platform %lu\n", *(ULONG *)(peb + 0xa4), *(ULONG *)(peb + 0xa8), *(USHORT *)(peb + 0xac), *(USHORT *)(peb + 0xae), *(ULONG *)(peb + 0xb0));
#endif
    static const wchar_t *names[] = { L"ProductName", L"EditionID", L"InstallationType", L"CurrentVersion", L"CurrentBuild", L"CurrentBuildNumber",
                                      L"CurrentMajorVersionNumber", L"CurrentMinorVersionNumber", L"UBR", L"ReleaseId", L"DisplayVersion", L"BuildLab", L"BuildLabEx" };
    for (unsigned i = 0; i < sizeof names / sizeof *names; i++) regs(names[i]);
    wchar_t k32[MAX_PATH]; GetSystemDirectoryW(k32, MAX_PATH); wcscat(k32, L"\\kernel32.dll");
    DWORD h, sz = GetFileVersionInfoSizeW(k32, &h); void *vb = sz ? malloc(sz) : 0; VS_FIXEDFILEINFO *fi; UINT fl;
    if (vb && GetFileVersionInfoW(k32, 0, sz, vb) && VerQueryValueW(vb, L"\\", (void **)&fi, &fl))
        out("kernel32 file %u.%u.%u.%u product %u.%u.%u.%u\n", HIWORD(fi->dwFileVersionMS), LOWORD(fi->dwFileVersionMS), HIWORD(fi->dwFileVersionLS), LOWORD(fi->dwFileVersionLS),
            HIWORD(fi->dwProductVersionMS), LOWORD(fi->dwProductVersionMS), HIWORD(fi->dwProductVersionLS), LOWORD(fi->dwProductVersionLS));
    else out("kernel32 file version: none (sz %lu err %lu)\n", sz, GetLastError());
    if (g_out) fclose(g_out);
    return 0;
}
