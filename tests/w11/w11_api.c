/* Windows 11 comparison test for the ntlayer feature set (user32/gdi32/kernel32 behaviour). Plain Win32, no CRT.
   Every check prints one line:  CHECK <id> <PASS|FAIL> expect=<..> actual=<..>
   The SAME binary must be run on Windows 11 (the reference) and on ntlayer, and the per-check lines compared (compare.py).
   Expectations come from Microsoft documentation (cited in the comment of each check); none has been measured on Windows 11 by the
   author of this file, so a FAIL on Windows 11 means the expectation is wrong (AGENTS.md: "If Windows 11 fails a check too, the expectation is the bug"). */
#include <windows.h>

static int nfail, ntotal;
static HANDLE outf = INVALID_HANDLE_VALUE;
/* every line goes to stderr AND to the results file (default w11_results.txt in the current directory, or argv[1]), flushed per line, so a run that
   dies half way still leaves its progress and a redirect that does not work for a GUI process cannot lose the results */
static void P(const char *f, ...) { char b[400]; va_list a; va_start(a, f); int n = wvsprintfA(b, f, a); va_end(a); DWORD w; HANDLE e = GetStdHandle(STD_ERROR_HANDLE);
    if (e && e != INVALID_HANDLE_VALUE) WriteFile(e, b, n, &w, NULL); if (outf != INVALID_HANDLE_VALUE) { WriteFile(outf, b, n, &w, NULL); FlushFileBuffers(outf); } }
static void check(const char *id, long long expect, long long actual) { ntotal++; int ok = expect == actual; nfail += !ok; P("CHECK %s %s expect=%I64d actual=%I64d\n", id, ok ? "PASS" : "FAIL", expect, actual); }
static void check_true(const char *id, int cond, long long actual) { check(id, 1, cond ? 1 : 0); if (!cond) P("  note %s actual=%I64d\n", id, actual); }

static int ticks, paints, lbuttons, keydowns, chars;
static LRESULT CALLBACK WndProc(HWND h, UINT m, WPARAM w, LPARAM l)
{
    switch (m) {
    case WM_TIMER: ticks++; return 0;
    case WM_PAINT: { PAINTSTRUCT ps; BeginPaint(h, &ps); paints++; EndPaint(h, &ps); return 0; }
    case WM_LBUTTONDOWN: lbuttons++; return 0;
    case WM_KEYDOWN: keydowns++; break;
    case WM_CHAR: chars++; return 0;
    }
    return DefWindowProcA(h, m, w, l);
}
static void pump(DWORD ms) { DWORD t0 = GetTickCount(); MSG msg; while (GetTickCount() - t0 < ms) { while (PeekMessageA(&msg, NULL, 0, 0, PM_REMOVE)) { TranslateMessage(&msg); DispatchMessageA(&msg); } Sleep(5); } }

int WINAPI WinMain(HINSTANCE hi, HINSTANCE hp, LPSTR cmd, int show)
{
    { char path[MAX_PATH] = "w11_results.txt"; if (cmd && *cmd) { int i = 0; while (*cmd == ' ' || *cmd == '"') cmd++; while (*cmd && *cmd != '"' && i < MAX_PATH - 1) path[i++] = *cmd++; path[i] = 0; }
      outf = CreateFileA(path, GENERIC_WRITE, FILE_SHARE_READ, NULL, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
      if (outf == INVALID_HANDLE_VALUE) outf = CreateFileA(path, GENERIC_WRITE, 0, NULL, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);   /* devices such as \\.\COM1 */ P("# w11_api start, results file %s\n", path); }
    /* --- class / window creation error codes (winerror.h documents ERROR_CLASS_ALREADY_EXISTS=1410, ERROR_CANNOT_FIND_WND_CLASS=1407) --- */
    WNDCLASSA wc = { 0 }; wc.lpfnWndProc = WndProc; wc.hInstance = hi; wc.lpszClassName = "w11cls"; wc.hbrBackground = (HBRUSH)(COLOR_WINDOW + 1);
    check_true("user.RegisterClass.first", RegisterClassA(&wc) != 0, 0);
    SetLastError(0); ATOM again = RegisterClassA(&wc); DWORD le = GetLastError();   /* capture before the harness does any I/O */
    check("user.RegisterClass.duplicate.result", 0, again); check("user.RegisterClass.duplicate.error", 1410, le);
    SetLastError(0); HWND bad = CreateWindowA("w11_no_such_class", "x", WS_OVERLAPPED, 0, 0, 10, 10, 0, 0, hi, 0); le = GetLastError();
    check("user.CreateWindow.unknown_class.result", 0, (long long)(ULONG_PTR)bad); check("user.CreateWindow.unknown_class.error", 1407, le);

    HWND h = CreateWindowA("w11cls", "w11", WS_OVERLAPPEDWINDOW, 50, 60, 300, 200, 0, 0, hi, 0);
    check_true("user.CreateWindow.ok", h != 0, 0);
    RECT wr; GetWindowRect(h, &wr);
    check("user.GetWindowRect.left", 50, wr.left); check("user.GetWindowRect.top", 60, wr.top);
    check("user.GetWindowRect.width", 300, wr.right - wr.left); check("user.GetWindowRect.height", 200, wr.bottom - wr.top);
    check("user.IsWindowVisible.before_show", 0, IsWindowVisible(h));
    ShowWindow(h, SW_SHOW); UpdateWindow(h); pump(100);
    check("user.IsWindowVisible.after_show", 1, IsWindowVisible(h));
    check_true("user.WM_PAINT.delivered", paints >= 1, paints);
    RECT cr; GetClientRect(h, &cr);
    check("user.GetClientRect.origin", 0, cr.left + cr.top);
    check_true("user.GetClientRect.smaller_than_window", cr.right < 300 && cr.bottom < 200 && cr.right > 0 && cr.bottom > 0, cr.right);

    /* --- timers: SetTimer returns the id for a window timer; WM_TIMER no earlier than the interval (SetTimer docs: elapsed time in ms;
           the minimum is USER_TIMER_MINIMUM 0x0000000A); KillTimer stops delivery; KillTimer on an unknown id fails --- */
    check("user.SetTimer.returns_id", 7, (long long)SetTimer(h, 7, 100, NULL));
    ticks = 0; DWORD t0 = GetTickCount(); pump(550); DWORD el = GetTickCount() - t0;
    check_true("user.WM_TIMER.count_at_100ms_in_550ms", ticks >= 3 && ticks <= 5, ticks);
    check_true("user.WM_TIMER.pump_elapsed", el >= 540 && el < 900, el);
    check("user.KillTimer.ok", 1, KillTimer(h, 7));
    int before = ticks; pump(300); check("user.KillTimer.stops_delivery", before, ticks);
    check("user.KillTimer.unknown_id.result", 0, KillTimer(h, 99));

    /* --- GDI on a memory DC (no screen dependence) --- */
    HDC sdc = GetDC(h); HDC mdc = CreateCompatibleDC(sdc); HBITMAP bm = CreateCompatibleBitmap(sdc, 40, 40); HGDIOBJ oldbm = SelectObject(mdc, bm);
    check("gdi.GetObjectType.memdc", OBJ_MEMDC, GetObjectType(mdc)); check("gdi.GetObjectType.bitmap", OBJ_BITMAP, GetObjectType(bm));
    check("gdi.GetCurrentObject.default_brush_is_WHITE_BRUSH", (long long)(ULONG_PTR)GetStockObject(WHITE_BRUSH), (long long)(ULONG_PTR)GetCurrentObject(mdc, OBJ_BRUSH));
    check("gdi.GetBkColor.default", 0x00ffffff, GetBkColor(mdc)); check("gdi.GetTextColor.default", 0, GetTextColor(mdc));
    HBRUSH red = CreateSolidBrush(RGB(255, 0, 0)); check("gdi.GetObjectType.brush", OBJ_BRUSH, GetObjectType(red));
    HGDIOBJ oldb = SelectObject(mdc, red);
    check("gdi.SelectObject.returns_previous_brush", (long long)(ULONG_PTR)GetStockObject(WHITE_BRUSH), (long long)(ULONG_PTR)oldb);
    check("gdi.GetCurrentObject.after_select", (long long)(ULONG_PTR)red, (long long)(ULONG_PTR)GetCurrentObject(mdc, OBJ_BRUSH));
    check("gdi.PatBlt.ok", 1, PatBlt(mdc, 0, 0, 40, 40, PATCOPY));
    check("gdi.GetPixel.after_PatBlt_red", 0x000000ff, GetPixel(mdc, 5, 5));
    check("gdi.SetPixel.returns_color", 0x00ff0000, SetPixel(mdc, 3, 3, RGB(0, 0, 255))); check("gdi.GetPixel.after_SetPixel", 0x00ff0000, GetPixel(mdc, 3, 3));
    check("gdi.GetPixel.outside_bitmap", (long long)CLR_INVALID, GetPixel(mdc, 100, 100));
    check("gdi.SetBkColor.returns_previous", 0x00ffffff, SetBkColor(mdc, RGB(0, 255, 0))); check("gdi.GetBkColor.after", 0x0000ff00, GetBkColor(mdc));
    RECT fr = { 10, 10, 20, 20 }; HBRUSH blue = CreateSolidBrush(RGB(0, 0, 255));
    check_true("gdi.FillRect.ok", FillRect(mdc, &fr, blue) != 0, 0); check("gdi.GetPixel.after_FillRect_inside", 0x00ff0000, GetPixel(mdc, 15, 15));
    check("gdi.GetPixel.after_FillRect_edge_exclusive", 0x000000ff, GetPixel(mdc, 20, 20));
    HDC mdc2 = CreateCompatibleDC(sdc); HBITMAP bm2 = CreateCompatibleBitmap(sdc, 40, 40); SelectObject(mdc2, bm2);
    check("gdi.BitBlt.memdc_to_memdc", 1, BitBlt(mdc2, 0, 0, 40, 40, mdc, 0, 0, SRCCOPY)); check("gdi.GetPixel.after_BitBlt", 0x00ff0000, GetPixel(mdc2, 15, 15));
    SelectObject(mdc, oldb); SelectObject(mdc, oldbm); DeleteObject(red); DeleteObject(blue); check("gdi.DeleteObject.ok", 1, DeleteObject(bm));
    GdiFlush();   /* DeleteObject is batched in user mode on Windows (first baseline run: GetObjectType of a just-deleted handle still returned the old type, varying per object); flush before asking */
    check("gdi.GetObjectType.deleted_bitmap", 0, GetObjectType(bm)); DeleteDC(mdc); DeleteDC(mdc2); DeleteObject(bm2); ReleaseDC(h, sdc);


    /* --- deleted-object probes (added after the first Windows 11 run showed GetObjectType(deleted bitmap) == OBJ_BITMAP, contradicting our expectation):
           separate what is deferred deletion, handle reuse, or a per-object-type difference. Expectations are the documented ones (0 / FALSE). --- */
    { HBRUSH bx = CreateSolidBrush(RGB(9, 9, 9)); DeleteObject(bx); P("INFO gdi.delete.brush.GetObjectType_unflushed=%d (Windows 11 batches DeleteObject; value is timing dependent, not compared)\n", GetObjectType(bx));
      HBRUSH b1 = CreateSolidBrush(RGB(1, 2, 3)); check("gdi.delete.brush.ok", 1, DeleteObject(b1)); GdiFlush(); check("gdi.delete.brush.GetObjectType", 0, GetObjectType(b1)); check("gdi.delete.brush.second_delete", 0, DeleteObject(b1));
      HDC d0 = GetDC(h); HBITMAP b2 = CreateCompatibleBitmap(d0, 8, 8); check("gdi.delete.bitmap_unused.ok", 1, DeleteObject(b2)); GdiFlush(); check("gdi.delete.bitmap_unused.GetObjectType", 0, GetObjectType(b2)); check("gdi.delete.bitmap_unused.second_delete", 0, DeleteObject(b2));
      BITMAP bi; check("gdi.delete.bitmap_unused.GetObject", 0, GetObjectA(b2, sizeof bi, &bi));
      HBITMAP b3 = CreateBitmap(8, 8, 1, 32, NULL); check("gdi.delete.createbitmap.ok", 1, DeleteObject(b3)); GdiFlush(); check("gdi.delete.createbitmap.GetObjectType", 0, GetObjectType(b3));
      HPEN pn = CreatePen(PS_SOLID, 1, 0); check("gdi.delete.pen.ok", 1, DeleteObject(pn)); GdiFlush(); check("gdi.delete.pen.GetObjectType", 0, GetObjectType(pn));
      ReleaseDC(h, d0); }
    /* --- input via messages (SendMessage/PostMessage are documented to deliver synchronously / in order) --- */
    SendMessageA(h, WM_LBUTTONDOWN, MK_LBUTTON, MAKELPARAM(10, 10)); check("user.SendMessage.LBUTTONDOWN.delivered", 1, lbuttons);
    PostMessageA(h, WM_CHAR, 'x', 0); check("user.PostMessage.not_yet_delivered", 0, chars); pump(50); check("user.PostMessage.delivered", 1, chars);
    check("user.GetSystemMetrics.SM_CXSCREEN_positive", 1, GetSystemMetrics(SM_CXSCREEN) > 0); check("user.GetSystemMetrics.SM_CYSCREEN_positive", 1, GetSystemMetrics(SM_CYSCREEN) > 0);
    HMENU sm = GetSystemMenu(h, FALSE); check_true("user.GetSystemMenu.not_null", sm != 0, 0);
    check_true("user.GetSystemMenu.has_close", sm && GetMenuState(sm, SC_CLOSE, MF_BYCOMMAND) != (UINT)-1, 0);

    /* --- kernel32: anonymous pipes (CreatePipe/ReadFile/WriteFile docs; closed write end => ERROR_BROKEN_PIPE 109) and clocks --- */
    HANDLE rd, wr2; check("k32.CreatePipe.ok", 1, CreatePipe(&rd, &wr2, NULL, 0));
    DWORD n = 0; char buf[16]; check("k32.WriteFile.pipe", 1, WriteFile(wr2, "hello", 5, &n, NULL)); check("k32.WriteFile.pipe.count", 5, n);
    check("k32.ReadFile.pipe", 1, ReadFile(rd, buf, 16, &n, NULL)); check("k32.ReadFile.pipe.count", 5, n); check("k32.ReadFile.pipe.data", 'h', buf[0]);
    CloseHandle(wr2); SetLastError(0); BOOL rb = ReadFile(rd, buf, 16, &n, NULL); le = GetLastError();
    check("k32.ReadFile.broken_pipe.result", 0, rb); check("k32.ReadFile.broken_pipe.error", 109, le);
    CloseHandle(rd);
    DWORD a = GetTickCount(); Sleep(120); DWORD b = GetTickCount(); check_true("k32.Sleep.tick_advances", b - a >= 104 && b - a < 400, b - a);   /* GetTickCount resolution is one clock tick (~15.6 ms), so Sleep(120) can read as 105..135 */
    FILETIME ft; GetSystemTimeAsFileTime(&ft); ULONGLONG t = ((ULONGLONG)ft.dwHighDateTime << 32) | ft.dwLowDateTime; check_true("k32.SystemTime.after_2020", t > 132223104000000000ULL, (long long)t);
    check("k32.GetStdHandle.invalid_id", (long long)(ULONG_PTR)INVALID_HANDLE_VALUE, (long long)(ULONG_PTR)GetStdHandle(12345));

    DestroyWindow(h);
    P("SUMMARY total=%d fail=%d\n", ntotal, nfail);
    return nfail ? 1 : 0;
}
