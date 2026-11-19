/* Windows 11 comparison test: shell folder paths and the logon environment. A real program (Notepad++) falls back to relative paths when SHGetFolderPath fails.
   CHECK lines compare shape, not text: success, drive-qualified absolute path, directory exists, plus the environment variables a session defines. */
#include <windows.h>
#include <shlobj.h>
static int nfail, ntotal; static HANDLE outf = INVALID_HANDLE_VALUE;
static void P(const char *f, ...) { char b[700]; va_list a; va_start(a, f); int n = wvsprintfA(b, f, a); va_end(a); DWORD w; HANDLE e = GetStdHandle(STD_ERROR_HANDLE);
    if (e && e != INVALID_HANDLE_VALUE) WriteFile(e, b, n, &w, NULL); if (outf != INVALID_HANDLE_VALUE) { WriteFile(outf, b, n, &w, NULL); FlushFileBuffers(outf); } }
static void check(const char *id, long long expect, long long actual) { ntotal++; int ok = expect == actual; nfail += !ok; P("CHECK %s %s expect=%I64d actual=%I64d\n", id, ok ? "PASS" : "FAIL", expect, actual); }
int WINAPI WinMain(HINSTANCE hi, HINSTANCE hp, LPSTR cmd, int show) {
    char path[MAX_PATH] = "shellpaths_results.txt"; if (cmd && *cmd) { int i = 0; while (*cmd == ' ' || *cmd == '"') cmd++; while (*cmd && *cmd != '"' && i < MAX_PATH - 1) path[i++] = *cmd++; path[i] = 0; }
    outf = CreateFileA(path, GENERIC_WRITE, FILE_SHARE_READ, NULL, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL); if (outf == INVALID_HANDLE_VALUE) outf = CreateFileA(path, GENERIC_WRITE, 0, NULL, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
    static const struct { const char *n; int id; int mustexist; } c[] = { { "DESKTOP", CSIDL_DESKTOPDIRECTORY, 1 }, { "PERSONAL", CSIDL_PERSONAL, 1 }, { "APPDATA", CSIDL_APPDATA, 1 }, { "LOCAL_APPDATA", CSIDL_LOCAL_APPDATA, 1 }, { "COMMON_APPDATA", CSIDL_COMMON_APPDATA, 1 },
        { "PROFILE", CSIDL_PROFILE, 1 }, { "WINDOWS", CSIDL_WINDOWS, 1 }, { "SYSTEM", CSIDL_SYSTEM, 1 }, { "PROGRAM_FILES", CSIDL_PROGRAM_FILES, 1 }, { "FONTS", CSIDL_FONTS, 1 } };
    for (unsigned i = 0; i < sizeof c / sizeof *c; i++) { WCHAR w[MAX_PATH] = L""; char id[80]; HRESULT hr = SHGetFolderPathW(NULL, c[i].id, NULL, SHGFP_TYPE_CURRENT, w); char a[MAX_PATH] = ""; WideCharToMultiByte(CP_ACP, 0, w, -1, a, MAX_PATH, NULL, NULL);
        wsprintfA(id, "shell.%s.hr", c[i].n); check(id, 0, hr); wsprintfA(id, "shell.%s.absolute", c[i].n); check(id, 1, a[0] != 0 && a[1] == ':' && a[2] == '\\');
        wsprintfA(id, "shell.%s.exists", c[i].n); DWORD at = GetFileAttributesA(a); check(id, 1, at != INVALID_FILE_ATTRIBUTES && (at & FILE_ATTRIBUTE_DIRECTORY)); }
    static const char *ev[] = { "APPDATA", "LOCALAPPDATA", "USERPROFILE", "ProgramFiles", "ProgramData", "SystemRoot", "windir", "TEMP", "TMP", "COMPUTERNAME", "USERNAME", "HOMEDRIVE", "HOMEPATH", "PATHEXT", "ComSpec", "PUBLIC", "ALLUSERSPROFILE", "OS", "SystemDrive", "PROCESSOR_ARCHITECTURE" };
    for (unsigned i = 0; i < sizeof ev / sizeof *ev; i++) { char b[400] = "", id[80]; DWORD n = GetEnvironmentVariableA(ev[i], b, sizeof b); wsprintfA(id, "env.%s.defined", ev[i]); check(id, 1, n > 0); }
    char b[MAX_PATH]; DWORD n; n = GetTempPathA(MAX_PATH, b); { DWORD at = GetFileAttributesA(b); check("env.GetTempPath.exists", 1, n > 3 && at != INVALID_FILE_ATTRIBUTES); }
    n = GetWindowsDirectoryA(b, MAX_PATH); check("env.GetWindowsDirectory.nonempty", 1, n > 3); n = GetSystemDirectoryA(b, MAX_PATH); check("env.GetSystemDirectory.nonempty", 1, n > 3);
    n = GetModuleFileNameA(NULL, b, MAX_PATH); check("env.GetModuleFileName.absolute", 1, n > 3 && b[1] == ':'); n = GetCurrentDirectoryA(MAX_PATH, b); check("env.GetCurrentDirectory.absolute", 1, n > 2 && b[1] == ':');
    P("SUMMARY total=%d fail=%d\n", ntotal, nfail); if (outf != INVALID_HANDLE_VALUE) CloseHandle(outf); return nfail != 0; }
