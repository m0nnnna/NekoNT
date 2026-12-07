/* Session lifecycle (NT_SESSION=1). "xlife.exe": process A (first to use win32k) starts B and exits at once; B must go on creating windows and
   pumping messages with A gone. "xlife.exe C": A starts C, which makes a window and exits; A must still be able to create windows and
   EnumWindows afterwards. "xlife.exe X": the same, with C killed inside its own win32k exit callout. "xlife.exe R": A starts Q and exits; Q must still get raw input (win32k's raw input thread lived in A). "R3": the
   same with a 32-bit (WoW64) Q, C:\xlife32.exe (i686-w64-mingw32-gcc), like the Battle.net launcher handing over to Battle.net.exe.
   Results go to C:\xlife_<x>.txt. */
#include <windows.h>
#include <stdio.h>
static void logline(const char *f, const char *s) { FILE *o = fopen(f, "a"); if (o) { fputs(s, o); fclose(o); } }
static LRESULT CALLBACK wp(HWND h, UINT m, WPARAM w, LPARAM l) { return DefWindowProcA(h, m, w, l); }
static HWND mk(const char *n) { WNDCLASSA c = {0}; c.lpfnWndProc = wp; c.lpszClassName = n; c.hInstance = GetModuleHandle(NULL); RegisterClassA(&c); return CreateWindowA(n, n, WS_OVERLAPPEDWINDOW | WS_VISIBLE, 0, 0, 100, 100, NULL, NULL, c.hInstance, NULL); }
static BOOL CALLBACK en(HWND h, LPARAM l) { (*(int *)l)++; return TRUE; }
static void spawn(const char *cmd, PROCESS_INFORMATION *pi) { STARTUPINFOA si = { sizeof si }; char b[64]; snprintf(b, sizeof b, "%s", cmd); CreateProcessA(NULL, b, NULL, NULL, FALSE, 0, NULL, NULL, &si, pi); }
int main(int argc, char **argv)
{
    char b[160];
    if (argc > 1 && argv[1][0] == 'B') {   /* outlives A */
        HWND h = mk("lifeB"); DWORD e = GetTickCount() + 4000; int n = 0; while (GetTickCount() < e) { MSG m; while (PeekMessageA(&m, NULL, 0, 0, PM_REMOVE)) DispatchMessageA(&m); Sleep(10); }
        EnumWindows(en, (LPARAM)&n); HWND h2 = mk("lifeB2");
        snprintf(b, sizeof b, "B alive after A exited: window %p, second window %p, EnumWindows %d\nB OK\n", h, h2, n); logline("C:\\xlife_b.txt", b); return 0; }
    if (argc > 1 && argv[1][0] == 'Q') {   /* outlives R; counts the raw input that arrives once it presents the session */
        HWND h = mk("lifeQ"); RAWINPUTDEVICE rd[2] = { { 1, 2, RIDEV_INPUTSINK, h }, { 1, 6, RIDEV_INPUTSINK, h } }; BOOL reg = RegisterRawInputDevices(rd, 2, sizeof rd[0]);
        int keys = 0, moves = 0; DWORD e = GetTickCount() + 10000;
        while (GetTickCount() < e) { MSG m; while (PeekMessageA(&m, NULL, 0, 0, PM_REMOVE)) {
            if (m.message == WM_INPUT) { BYTE rb[128]; UINT sz = sizeof rb; if (GetRawInputData((HRAWINPUT)m.lParam, RID_INPUT, rb, &sz, sizeof(RAWINPUTHEADER)) != (UINT)-1) { RAWINPUT *r = (RAWINPUT *)rb;
                if (r->header.dwType == RIM_TYPEKEYBOARD && r->data.keyboard.MakeCode == 0x1e) keys++; else if (r->header.dwType == RIM_TYPEMOUSE && (r->data.mouse.lLastX || r->data.mouse.lLastY)) moves++; } }
            DispatchMessageA(&m); } Sleep(10); }
        snprintf(b, sizeof b, "Q registered %d, raw keys %d, raw mouse moves %d\n%s\n", reg, keys, moves, keys >= 2 && moves >= 1 ? "Q OK" : "Q BAD"); logline("C:\\xlife_q.txt", b); return 0; }
    if (argc > 1 && argv[1][0] == 'C') {   /* exits at once */
        mk("lifeC"); return 0; }
    if (argc > 1 && argv[1][0] == 'D') {   /* to be killed: makes a window and pumps until then */
        mk("lifeD"); for (;;) { MSG m; while (PeekMessageA(&m, NULL, 0, 0, PM_REMOVE)) DispatchMessageA(&m); Sleep(10); } }
    if (argc > 1 && argv[1][0] == 'H') {   /* to be killed at a random moment: keeps win32k busy */
        for (;;) { HWND w = mk("lifeH"); int c = 0; EnumWindows(en, (LPARAM)&c); MSG m; while (PeekMessageA(&m, NULL, 0, 0, PM_REMOVE)) DispatchMessageA(&m); DestroyWindow(w); mk("lifeH2"); } }
    PROCESS_INFORMATION pi;
    if (argc > 1 && argv[1][0] == 'S') {   /* kill busy processes over and over; the session must keep working */
        mk("lifeS"); int i, bad = 0; MSG m;
        for (i = 0; i < 12; i++) {
            spawn("C:\\xlife.exe H", &pi); DWORD e = GetTickCount() + 20000;
            while (!FindWindowA("lifeH2", NULL) && GetTickCount() < e) { while (PeekMessageA(&m, NULL, 0, 0, PM_REMOVE)) DispatchMessageA(&m); Sleep(5); }
            Sleep(37 * (i % 5)); TerminateProcess(pi.hProcess, 1); CloseHandle(pi.hProcess); CloseHandle(pi.hThread); e = GetTickCount() + 5000;
            while ((FindWindowA("lifeH2", NULL) || FindWindowA("lifeH", NULL)) && GetTickCount() < e) { while (PeekMessageA(&m, NULL, 0, 0, PM_REMOVE)) DispatchMessageA(&m); Sleep(10); }
            HWND w = mk("lifeS2"); if (!w || FindWindowA("lifeH2", NULL)) bad++; DestroyWindow(w);
            snprintf(b, sizeof b, "round %d done, bad %d\n", i, bad); logline("C:\\xlife_s.txt", b);
        }
        logline("C:\\xlife_s.txt", bad ? "S BAD\n" : "S OK\n"); return 0; }
    if (argc > 1 && argv[1][0] == 'K') {   /* start D, kill it, its window must go away */
        mk("lifeK"); spawn("C:\\xlife.exe D", &pi); HWND d = NULL; MSG m; DWORD e = GetTickCount() + 20000;
        while (!d && GetTickCount() < e) { while (PeekMessageA(&m, NULL, 0, 0, PM_REMOVE)) DispatchMessageA(&m); Sleep(20); d = FindWindowA("lifeD", NULL); }
        TerminateProcess(pi.hProcess, 1); e = GetTickCount() + 5000;
        while (d && IsWindow(d) && GetTickCount() < e) { while (PeekMessageA(&m, NULL, 0, 0, PM_REMOVE)) DispatchMessageA(&m); Sleep(20); }
        HWND h2 = mk("lifeK2");
        snprintf(b, sizeof b, "killed child's window %p, still there %d, new window %p\n%s\n", d, d ? IsWindow(d) : -1, h2, d && !IsWindow(d) && h2 ? "K OK" : "K BAD"); logline("C:\\xlife_k.txt", b); return 0; }
    if (argc > 1 && argv[1][0] == 'A') {   /* start C, wait for it to end, then use the session */
        mk("lifeA"); spawn("C:\\xlife.exe C", &pi); WaitForSingleObject(pi.hProcess, 10000); Sleep(500);
        int n = 0; EnumWindows(en, (LPARAM)&n); HWND h2 = mk("lifeA2");
        snprintf(b, sizeof b, "A after C exited: second window %p, EnumWindows %d\nA OK\n", h2, n); logline("C:\\xlife_a.txt", b); return 0; }
    if (argc > 1 && argv[1][0] == 'X') {   /* start C, which is killed inside its own win32k exit (NT_TEST_KILL_IN_EXIT): cleaning up after it must not kill us */
        mk("lifeX"); spawn("C:\\xlife.exe C", &pi); WaitForSingleObject(pi.hProcess, 10000); MSG m; DWORD e = GetTickCount() + 3000;
        while (GetTickCount() < e) { while (PeekMessageA(&m, NULL, 0, 0, PM_REMOVE)) DispatchMessageA(&m); Sleep(20); }
        int n = 0; EnumWindows(en, (LPARAM)&n); HWND h2 = mk("lifeX2"), c = FindWindowA("lifeC", NULL);
        snprintf(b, sizeof b, "X after C was killed in its exit: second window %p, EnumWindows %d, C's window %p\n%s\n", h2, n, c, h2 && !c ? "X OK" : "X BAD"); logline("C:\\xlife_x.txt", b); return 0; }
    if (argc > 1 && argv[1][0] == 'R') {   /* start Q, exit once its window is up: Q must get raw input (WM_INPUT) from then on */
        mk("lifeR"); spawn(argv[1][1] == '3' ? "C:\\xlife32.exe Q" : "C:\\xlife.exe Q", &pi); DWORD e = GetTickCount() + 20000; MSG m;
        while (!FindWindowA("lifeQ", NULL) && GetTickCount() < e) { while (PeekMessageA(&m, NULL, 0, 0, PM_REMOVE)) DispatchMessageA(&m); Sleep(20); }
        return 0; }
    /* default: leader exits */
    mk("lifeLeader"); spawn("C:\\xlife.exe B", &pi); Sleep(300); return 0;
}
