/* Windows 11 comparison test: thread-local and global hooks (Notepad++ DockingManager installs WH_MOUSE with hMod NULL and the current thread id).
   CHECK <id> <PASS|FAIL> expect=.. actual=..; same exe on Windows 11 and ntlayer. */
#include <windows.h>
static int nfail, ntotal; static HANDLE outf = INVALID_HANDLE_VALUE;
static void P(const char *f, ...) { char b[400]; va_list a; va_start(a, f); int n = wvsprintfA(b, f, a); va_end(a); DWORD w; HANDLE e = GetStdHandle(STD_ERROR_HANDLE);
    if (e && e != INVALID_HANDLE_VALUE) WriteFile(e, b, n, &w, NULL); if (outf != INVALID_HANDLE_VALUE) { WriteFile(outf, b, n, &w, NULL); FlushFileBuffers(outf); } }
static void check(const char *id, long long expect, long long actual) { ntotal++; int ok = expect == actual; nfail += !ok; P("CHECK %s %s expect=%I64d actual=%I64d\n", id, ok ? "PASS" : "FAIL", expect, actual); }
static int mouse_calls;
static LRESULT CALLBACK MouseProc(int c, WPARAM w, LPARAM l) { mouse_calls++; return CallNextHookEx(NULL, c, w, l); }
static LRESULT CALLBACK Generic(int c, WPARAM w, LPARAM l) { return CallNextHookEx(NULL, c, w, l); }
int WINAPI WinMain(HINSTANCE hi, HINSTANCE hp, LPSTR cmd, int show) {
    char path[MAX_PATH] = "hooks_results.txt"; if (cmd && *cmd) { int i = 0; while (*cmd == ' ' || *cmd == '"') cmd++; while (*cmd && *cmd != '"' && i < MAX_PATH - 1) path[i++] = *cmd++; path[i] = 0; }
    outf = CreateFileA(path, GENERIC_WRITE, FILE_SHARE_READ, NULL, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL); if (outf == INVALID_HANDLE_VALUE) outf = CreateFileA(path, GENERIC_WRITE, 0, NULL, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
    struct { const char *n; int id; HOOKPROC p; } h[] = { { "WH_MOUSE", WH_MOUSE, MouseProc }, { "WH_KEYBOARD", WH_KEYBOARD, Generic }, { "WH_CALLWNDPROC", WH_CALLWNDPROC, Generic }, { "WH_GETMESSAGE", WH_GETMESSAGE, Generic }, { "WH_CBT", WH_CBT, Generic }, { "WH_MSGFILTER", WH_MSGFILTER, Generic } };
    for (int i = 0; i < 6; i++) { char id[64]; SetLastError(0); HHOOK k = SetWindowsHookExA(h[i].id, h[i].p, NULL, GetCurrentThreadId()); DWORD le = GetLastError(); wsprintfA(id, "hook.%s.thread_local", h[i].n); check(id, 1, k != NULL); if (k) { BOOL u = UnhookWindowsHookEx(k); wsprintfA(id, "hook.%s.unhook", h[i].n); check(id, 1, u); } else P("  note %s err=%lu\n", h[i].n, le); }
    SetLastError(0); HHOOK k = SetWindowsHookExA(WH_MOUSE, MouseProc, NULL, 0); DWORD le = GetLastError(); check("hook.global.no_module.result", 0, k != NULL); check("hook.global.no_module.error", 1428, le); if (k) UnhookWindowsHookEx(k);
    SetLastError(0); k = SetWindowsHookExA(WH_MOUSE, NULL, hi, GetCurrentThreadId()); le = GetLastError(); check("hook.null_proc.result", 0, k != NULL); check("hook.null_proc.error", 1427, le);
    SetLastError(0); k = SetWindowsHookExA(9999, MouseProc, NULL, GetCurrentThreadId()); le = GetLastError(); check("hook.bad_id.result", 0, k != NULL); check("hook.bad_id.error", 1426, le);
    SetLastError(0); BOOL u = UnhookWindowsHookEx((HHOOK)0x12345); le = GetLastError(); check("hook.unhook_bad.result", 0, u); check("hook.unhook_bad.error", 1404, le);
    P("SUMMARY total=%d fail=%d\n", ntotal, nfail); if (outf != INVALID_HANDLE_VALUE) CloseHandle(outf); return nfail != 0; }
