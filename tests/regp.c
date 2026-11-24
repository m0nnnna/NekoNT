/* Registry persistence test. regp set (writes HKCU\Software\NekoRegTest), regp get (prints it, run in a later process),
   regp spawn (sets a value, starts "regp childset", then reads what the child wrote: cross-process sharing within a session). */
#include <windows.h>
#include <stdio.h>
#define K L"Software\\NekoRegTest"
static void get(void)
{
    HKEY k; LONG r = RegOpenKeyExW(HKEY_CURRENT_USER, K, 0, KEY_READ, &k); printf("open=%ld\n", r); if (r) return;
    wchar_t s[256]; DWORD n = sizeof s, t; r = RegQueryValueExW(k, L"Str", 0, &t, (BYTE *)s, &n); printf("Str=%ld %ls\n", r, r ? L"" : s);
    DWORD d = 0; n = 4; r = RegQueryValueExW(k, L"Dw", 0, &t, (BYTE *)&d, &n); printf("Dw=%ld %lu\n", r, d);
    BYTE b[600]; n = sizeof b; r = RegQueryValueExW(k, L"Bin\x00e9", 0, &t, b, &n); printf("Bin=%ld len=%lu b[599]=%d\n", r, n, r ? -1 : b[599]);
    n = sizeof s; r = RegQueryValueExW(k, NULL, 0, &t, (BYTE *)s, &n); printf("default=%ld %ls\n", r, r ? L"" : s);
    n = 4; r = RegQueryValueExW(k, L"Gone", 0, &t, (BYTE *)&d, &n); printf("Gone=%ld (want 2)\n", r);
    HKEY s2; r = RegOpenKeyExW(k, L"Sub\\Deep", 0, KEY_READ, &s2); printf("Sub\\Deep=%ld\n", r); if (!r) RegCloseKey(s2);
    r = RegOpenKeyExW(k, L"DelMe", 0, KEY_READ, &s2); printf("DelMe=%ld (want 2)\n", r);
    r = RegOpenKeyExW(k, L"Vol", 0, KEY_READ, &s2); printf("Vol=%ld (want 2)\n", r);
    n = 4; r = RegQueryValueExW(k, L"Child", 0, &t, (BYTE *)&d, &n); printf("Child=%ld %lu\n", r, d);
    RegCloseKey(k);
}
int wmain(int argc, wchar_t **argv)
{
    if (argc < 2) return 2;
    if (!wcscmp(argv[1], L"set")) {
        HKEY k, s; DWORD disp; LONG r = RegCreateKeyExW(HKEY_CURRENT_USER, K, 0, 0, 0, KEY_ALL_ACCESS, 0, &k, &disp); printf("create=%ld disp=%lu\n", r, disp);
        RegSetValueExW(k, L"Str", 0, REG_SZ, (BYTE *)L"hello persist", 28);
        DWORD d = 0xC0FFEE; RegSetValueExW(k, L"Dw", 0, REG_DWORD, (BYTE *)&d, 4);
        BYTE b[600]; for (int i = 0; i < 600; i++) b[i] = (BYTE)i; RegSetValueExW(k, L"Bin\x00e9", 0, REG_BINARY, b, 600);
        RegSetValueExW(k, NULL, 0, REG_SZ, (BYTE *)L"dflt", 10);
        RegSetValueExW(k, L"Gone", 0, REG_DWORD, (BYTE *)&d, 4); RegDeleteValueW(k, L"Gone");
        RegCreateKeyExW(k, L"Sub\\Deep", 0, 0, 0, KEY_ALL_ACCESS, 0, &s, 0); RegCloseKey(s);
        RegCreateKeyExW(k, L"DelMe", 0, 0, 0, KEY_ALL_ACCESS, 0, &s, 0); RegCloseKey(s); printf("del=%ld\n", RegDeleteKeyW(k, L"DelMe"));
        r = RegCreateKeyExW(k, L"Vol", 0, 0, REG_OPTION_VOLATILE, KEY_ALL_ACCESS, 0, &s, 0); printf("vol=%ld\n", r); RegSetValueExW(s, L"x", 0, REG_DWORD, (BYTE *)&d, 4); RegCloseKey(s);
        RegCloseKey(k); get(); return 0;
    }
    if (!wcscmp(argv[1], L"get")) { get(); return 0; }
    if (!wcscmp(argv[1], L"childset")) { HKEY k; RegOpenKeyExW(HKEY_CURRENT_USER, K, 0, KEY_ALL_ACCESS, &k); DWORD n = 4, t, d = 0;
        LONG r = RegQueryValueExW(k, L"FromParent", 0, &t, (BYTE *)&d, &n); printf("child sees FromParent=%ld %lu\n", r, d);
        d = 77; RegSetValueExW(k, L"Child", 0, REG_DWORD, (BYTE *)&d, 4); RegCloseKey(k); return 0; }
    if (!wcscmp(argv[1], L"spawn")) {
        HKEY k; RegCreateKeyExW(HKEY_CURRENT_USER, K, 0, 0, 0, KEY_ALL_ACCESS, 0, &k, 0); DWORD d = 42; RegSetValueExW(k, L"FromParent", 0, REG_DWORD, (BYTE *)&d, 4);
        RegDeleteValueW(k, L"Child");
        wchar_t cmd[600]; GetModuleFileNameW(0, cmd, 300); wcscat(cmd, L" childset"); wchar_t q[700]; swprintf(q, 700, L"\"%ls", cmd); wchar_t *sp = wcsrchr(q, L' '); memmove(sp + 1, sp, (wcslen(sp) + 1) * 2); *sp = L'"';
        STARTUPINFOW si = { sizeof si }; PROCESS_INFORMATION pi; if (!CreateProcessW(0, q, 0, 0, 0, 0, 0, 0, &si, &pi)) { printf("CreateProcess failed %lu\n", GetLastError()); return 1; }
        WaitForSingleObject(pi.hProcess, 20000);
        DWORD n = 4, t; d = 0; LONG r = RegQueryValueExW(k, L"Child", 0, &t, (BYTE *)&d, &n); printf("parent sees Child=%ld %lu\n", r, d); return 0; }
    return 2;
}
