/* Windows 11 comparison test for the Raw Input API (RegisterRawInputDevices / WM_INPUT / GetRawInputData / device enumeration).
   Same harness as w11_api.c: every check prints  CHECK <id> <PASS|FAIL> expect=<..> actual=<..>;  the SAME binary runs on Windows 11 and ntlayer.
   Events are produced with SendInput so the test is self-driving on both systems. A trailing "passive" phase only reports (INFO) whatever
   hardware-originated input arrives, because a VM without a human cannot compare it. Expectations come from the MSDN raw input documentation. */
#include <windows.h>

static int nfail, ntotal;
static HANDLE outf = INVALID_HANDLE_VALUE;
static void P(const char *f, ...) { char b[400]; va_list a; va_start(a, f); int n = wvsprintfA(b, f, a); va_end(a); DWORD w; HANDLE e = GetStdHandle(STD_ERROR_HANDLE);
    if (e && e != INVALID_HANDLE_VALUE) WriteFile(e, b, n, &w, NULL); if (outf != INVALID_HANDLE_VALUE) { WriteFile(outf, b, n, &w, NULL); FlushFileBuffers(outf); } }
static void check(const char *id, long long expect, long long actual) { ntotal++; int ok = expect == actual; nfail += !ok; P("CHECK %s %s expect=%I64d actual=%I64d\n", id, ok ? "PASS" : "FAIL", expect, actual); }
static void check_true(const char *id, int cond, long long actual) { check(id, 1, cond ? 1 : 0); if (!cond) P("  note %s actual=%I64d\n", id, actual); }

static int n_mouse, n_kbd, n_other, n_legacy_key, n_legacy_move;
static LONG saw_dx, saw_dy; static int got_move74, saw_rel_flag = 1;
static USHORT btn_or; static int kbd_down_make, kbd_down_vk, kbd_up_break, kbd_up_seen; static UINT last_mouse_size, last_kbd_size; static UINT last_wparam;
static LRESULT CALLBACK WndProc(HWND h, UINT m, WPARAM w, LPARAM l)
{
    switch (m) {
    case WM_INPUT: {
        BYTE buf[128]; UINT sz = sizeof buf, qsz = 0; GetRawInputData((HRAWINPUT)l, RID_INPUT, NULL, &qsz, sizeof(RAWINPUTHEADER));
        UINT got = GetRawInputData((HRAWINPUT)l, RID_INPUT, buf, &sz, sizeof(RAWINPUTHEADER)); RAWINPUT *ri = (RAWINPUT *)buf; last_wparam = (UINT)w & 0xff;
        if (got == (UINT)-1) { n_other++; break; }
        if (ri->header.dwType == RIM_TYPEMOUSE) { n_mouse++; last_mouse_size = qsz; saw_dx = ri->data.mouse.lLastX; saw_dy = ri->data.mouse.lLastY;
            if (saw_dx == 7 && saw_dy == -4) { got_move74 = 1; if (ri->data.mouse.usFlags & MOUSE_MOVE_ABSOLUTE) saw_rel_flag = 0; }
            btn_or |= ri->data.mouse.usButtonFlags; }
        else if (ri->header.dwType == RIM_TYPEKEYBOARD) { n_kbd++; last_kbd_size = qsz;
            if (ri->data.keyboard.MakeCode == 0x1e) { if (ri->data.keyboard.Flags & RI_KEY_BREAK) { kbd_up_seen = 1; kbd_up_break = 1; } else { kbd_down_make = 0x1e; kbd_down_vk = ri->data.keyboard.VKey; } } }
        else n_other++;
        break; }
    case WM_KEYDOWN: n_legacy_key++; break;
    case WM_MOUSEMOVE: n_legacy_move++; break;
    }
    return DefWindowProcA(h, m, w, l);
}
static void pump(DWORD ms) { DWORD t0 = GetTickCount(); MSG msg; while (GetTickCount() - t0 < ms) { while (PeekMessageA(&msg, NULL, 0, 0, PM_REMOVE)) { TranslateMessage(&msg); DispatchMessageA(&msg); } Sleep(5); } }
static void mouse_ev(DWORD flags, LONG dx, LONG dy) { INPUT in; ZeroMemory(&in, sizeof in); in.type = INPUT_MOUSE; in.mi.dwFlags = flags; in.mi.dx = dx; in.mi.dy = dy; SendInput(1, &in, sizeof in); }
static void key_ev(WORD scan, DWORD flags) { INPUT in; ZeroMemory(&in, sizeof in); in.type = INPUT_KEYBOARD; in.ki.wScan = scan; in.ki.dwFlags = KEYEVENTF_SCANCODE | flags; SendInput(1, &in, sizeof in); }
static UINT registered_count(void) { UINT n = 0; GetRegisteredRawInputDevices(NULL, &n, sizeof(RAWINPUTDEVICE)); return n; }

int WINAPI WinMain(HINSTANCE hi, HINSTANCE hp, LPSTR cmd, int show)
{
    { char path[MAX_PATH] = "rawin_results.txt"; if (cmd && *cmd) { int i = 0; while (*cmd == ' ' || *cmd == '"') cmd++; while (*cmd && *cmd != '"' && i < MAX_PATH - 1) path[i++] = *cmd++; path[i] = 0; }
      outf = CreateFileA(path, GENERIC_WRITE, FILE_SHARE_READ, NULL, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
      if (outf == INVALID_HANDLE_VALUE) outf = CreateFileA(path, GENERIC_WRITE, 0, NULL, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
      P("# rawin start, results file %s\n", path); }
    WNDCLASSA wc = { 0 }; wc.lpfnWndProc = WndProc; wc.hInstance = hi; wc.lpszClassName = "rawcls"; RegisterClassA(&wc);
    HWND w = CreateWindowExA(0, "rawcls", "rawin", WS_POPUP | WS_VISIBLE, 0, 0, 200, 200, NULL, NULL, hi, NULL);
    check_true("raw.window", w != NULL, 0); pump(100);

    /* --- registration errors (MSDN RegisterRawInputDevices: FALSE + ERROR_INVALID_PARAMETER for bad cbSize / bad flags) --- */
    RAWINPUTDEVICE rd[2]; ZeroMemory(rd, sizeof rd);
    rd[0].usUsagePage = 1; rd[0].usUsage = 2; rd[0].dwFlags = RIDEV_INPUTSINK; rd[0].hwndTarget = w;
    rd[1].usUsagePage = 1; rd[1].usUsage = 6; rd[1].dwFlags = RIDEV_INPUTSINK; rd[1].hwndTarget = w;
    SetLastError(0); BOOL r = RegisterRawInputDevices(rd, 2, sizeof(RAWINPUTDEVICE) - 1); DWORD le = GetLastError();
    check("raw.register.badsize.result", 0, r); check("raw.register.badsize.error", 87, le);
    SetLastError(0); r = RegisterRawInputDevices(rd, 0, sizeof(RAWINPUTDEVICE)); le = GetLastError();
    check("raw.register.zero.result", 0, r); check("raw.register.zero.error", 87, le);
    { RAWINPUTDEVICE bad = rd[0]; bad.dwFlags = RIDEV_REMOVE; SetLastError(0); r = RegisterRawInputDevices(&bad, 1, sizeof bad); le = GetLastError();   /* RIDEV_REMOVE requires hwndTarget NULL */
      check("raw.register.remove_with_hwnd.result", 0, r); check("raw.register.remove_with_hwnd.error", 87, le); }
    check("raw.registered.initial", 0, registered_count());

    /* --- register mouse + keyboard (generic desktop page 1: usage 2 mouse, 6 keyboard) --- */
    SetLastError(0); r = RegisterRawInputDevices(rd, 2, sizeof(RAWINPUTDEVICE)); le = GetLastError();
    check("raw.register.result", 1, r); if (!r) P("  note register error=%lu\n", le);
    check("raw.registered.count", 2, registered_count());
    { RAWINPUTDEVICE back[4]; UINT n = 4; UINT got = GetRegisteredRawInputDevices(back, &n, sizeof(RAWINPUTDEVICE));
      check("raw.registered.get.count", 2, got);
      int hm = 0, hk = 0; for (UINT i = 0; i < got && i < 4; i++) { if (back[i].usUsage == 2 && back[i].hwndTarget == w) hm = 1; if (back[i].usUsage == 6 && back[i].hwndTarget == w) hk = 1; }
      check("raw.registered.get.mouse", 1, hm); check("raw.registered.get.keyboard", 1, hk); }

    /* --- device enumeration --- */
    { UINT n = 0; UINT rc = GetRawInputDeviceList(NULL, &n, sizeof(RAWINPUTDEVICELIST)); check("raw.devicelist.query.result", 0, rc); check_true("raw.devicelist.count_ge_2", n >= 2, n);
      RAWINPUTDEVICELIST list[32]; UINT cap = 32; rc = GetRawInputDeviceList(list, &cap, sizeof(RAWINPUTDEVICELIST)); check_true("raw.devicelist.get.ok", rc != (UINT)-1 && rc >= 2, rc);
      int nm = 0, nk = 0; int btn = 0; for (UINT i = 0; i < rc && i < 32; i++) {
          if (list[i].dwType == RIM_TYPEMOUSE) { nm++; RID_DEVICE_INFO di; di.cbSize = sizeof di; UINT sz = sizeof di; if (GetRawInputDeviceInfoA(list[i].hDevice, RIDI_DEVICEINFO, &di, &sz) != (UINT)-1 && di.dwType == RIM_TYPEMOUSE && di.mouse.dwNumberOfButtons >= 2) btn = 1; }
          if (list[i].dwType == RIM_TYPEKEYBOARD) nk++; }
      check_true("raw.devicelist.has_mouse", nm >= 1, nm); check_true("raw.devicelist.has_keyboard", nk >= 1, nk); check("raw.deviceinfo.mouse.buttons_ge_2", 1, btn);
      if (rc >= 1 && rc != (UINT)-1) { char name[256]; UINT sz = sizeof name; UINT nr = GetRawInputDeviceInfoA(list[0].hDevice, RIDI_DEVICENAME, name, &sz); check_true("raw.devicename.ok", nr != (UINT)-1 && nr > 4 && name[0] == '\\' && name[1] == '\\', nr); } }

    /* --- GetRawInputData with a bogus handle (MSDN: returns -1) --- */
    { BYTE b[64]; UINT sz = sizeof b; SetLastError(0); UINT rc = GetRawInputData((HRAWINPUT)0x12345, RID_INPUT, b, &sz, sizeof(RAWINPUTHEADER)); check("raw.getdata.badhandle", (UINT)-1, rc); }

    /* --- relative mouse move: WM_INPUT must carry the unmodified relative delta --- */
    pump(100); n_mouse = n_kbd = 0; got_move74 = 0; btn_or = 0;
    mouse_ev(MOUSEEVENTF_MOVE, 7, -4); pump(200);
    check_true("raw.mouse.move.wm_input", n_mouse >= 1, n_mouse); check("raw.mouse.move.dx_dy", 1, got_move74); check("raw.mouse.move.is_relative", 1, saw_rel_flag);
    check("raw.mouse.size_header_plus_rawmouse", sizeof(RAWINPUTHEADER) + sizeof(RAWMOUSE), last_mouse_size);
    /* buttons */
    mouse_ev(MOUSEEVENTF_LEFTDOWN, 0, 0); pump(100); mouse_ev(MOUSEEVENTF_LEFTUP, 0, 0); pump(100);
    mouse_ev(MOUSEEVENTF_RIGHTDOWN, 0, 0); pump(100); mouse_ev(MOUSEEVENTF_RIGHTUP, 0, 0); pump(100);
    check("raw.mouse.button.left_down", 1, !!(btn_or & RI_MOUSE_LEFT_BUTTON_DOWN)); check("raw.mouse.button.left_up", 1, !!(btn_or & RI_MOUSE_LEFT_BUTTON_UP));
    check("raw.mouse.button.right_down", 1, !!(btn_or & RI_MOUSE_RIGHT_BUTTON_DOWN)); check("raw.mouse.button.right_up", 1, !!(btn_or & RI_MOUSE_RIGHT_BUTTON_UP));
    { USHORT before = btn_or; btn_or = 0; INPUT in; ZeroMemory(&in, sizeof in); in.type = INPUT_MOUSE; in.mi.dwFlags = MOUSEEVENTF_WHEEL; in.mi.mouseData = 120; SendInput(1, &in, sizeof in); pump(100);
      check("raw.mouse.wheel.flag", 1, !!(btn_or & RI_MOUSE_WHEEL)); (void)before; }

    /* --- keyboard raw input: scancode 0x1e = 'A' --- */
    n_kbd = 0; kbd_down_make = kbd_down_vk = kbd_up_break = kbd_up_seen = 0;
    key_ev(0x1e, 0); pump(100); key_ev(0x1e, KEYEVENTF_KEYUP); pump(100);
    check_true("raw.kbd.wm_input_count", n_kbd >= 2, n_kbd); check("raw.kbd.down.makecode", 0x1e, kbd_down_make); check("raw.kbd.down.vkey", 'A', kbd_down_vk); check("raw.kbd.up.break_flag", 1, kbd_up_break);
    check("raw.kbd.size_header_plus_rawkeyboard", sizeof(RAWINPUTHEADER) + sizeof(RAWKEYBOARD), last_kbd_size);

    /* --- RIDEV_NOLEGACY on the keyboard: WM_INPUT keeps coming, WM_KEYDOWN stops --- */
    rd[1].dwFlags = RIDEV_NOLEGACY | RIDEV_INPUTSINK; r = RegisterRawInputDevices(&rd[1], 1, sizeof(RAWINPUTDEVICE)); check("raw.nolegacy.register", 1, r);
    n_kbd = 0; n_legacy_key = 0; key_ev(0x1e, 0); pump(100); key_ev(0x1e, KEYEVENTF_KEYUP); pump(100);
    check_true("raw.nolegacy.wm_input_still_delivered", n_kbd >= 2, n_kbd); check("raw.nolegacy.no_wm_keydown", 0, n_legacy_key);

    /* --- removal --- */
    { RAWINPUTDEVICE rm[2]; ZeroMemory(rm, sizeof rm); rm[0].usUsagePage = 1; rm[0].usUsage = 2; rm[0].dwFlags = RIDEV_REMOVE; rm[1].usUsagePage = 1; rm[1].usUsage = 6; rm[1].dwFlags = RIDEV_REMOVE;
      r = RegisterRawInputDevices(rm, 2, sizeof(RAWINPUTDEVICE)); check("raw.remove.result", 1, r); check("raw.registered.after_remove", 0, registered_count()); }
    n_kbd = 0; n_mouse = 0; key_ev(0x1e, 0); pump(100); key_ev(0x1e, KEYEVENTF_KEYUP); pump(100); mouse_ev(MOUSEEVENTF_MOVE, 3, 3); pump(100);
    check("raw.remove.no_more_wm_input", 0, n_kbd + n_mouse);

    /* --- passive phase: report hardware-originated input without comparing --- */
    rd[1].dwFlags = RIDEV_INPUTSINK; RegisterRawInputDevices(rd, 2, sizeof(RAWINPUTDEVICE)); n_kbd = n_mouse = 0; pump(1500);
    P("INFO passive.hw_events mouse=%d kbd=%d last_wparam=%u\n", n_mouse, n_kbd, last_wparam);
    P("SUMMARY total=%d fail=%d\n", ntotal, nfail);
    if (outf != INVALID_HANDLE_VALUE) CloseHandle(outf);
    return nfail != 0;
}
