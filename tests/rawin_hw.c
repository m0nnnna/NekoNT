/* ntlayer-only: verifies the virtual class-device path (host events -> \Device\PointerClass0/KeyboardClass0 -> win32k raw input thread -> WM_INPUT).
   Run with NT_INJECT_TEST=1 (replays: abs move, left click, 'A' down/up, abs move, relative move (5,-3)). Not comparable with Windows 11 (needs hardware). */
#include <windows.h>
static HANDLE outf; static int rel_ok, abs_seen, btn_dn, btn_up, key_dn, key_up, legacy_move, legacy_btn, legacy_key; static LONG lx, ly;
static void P(const char *f, ...) { char b[300]; va_list a; va_start(a, f); int n = wvsprintfA(b, f, a); va_end(a); DWORD w; WriteFile(outf, b, n, &w, NULL); FlushFileBuffers(outf); }
static LRESULT CALLBACK WP(HWND h, UINT m, WPARAM w, LPARAM l) {
    if (m == WM_INPUT) { BYTE b[128]; UINT sz = sizeof b; if (GetRawInputData((HRAWINPUT)l, RID_INPUT, b, &sz, sizeof(RAWINPUTHEADER)) != (UINT)-1) { RAWINPUT *r = (RAWINPUT *)b;
        if (r->header.dwType == RIM_TYPEMOUSE) { RAWMOUSE *mo = &r->data.mouse; if (mo->usFlags & MOUSE_MOVE_ABSOLUTE) abs_seen++; else if (mo->lLastX == 5 && mo->lLastY == -3) rel_ok++; if (mo->usButtonFlags & RI_MOUSE_LEFT_BUTTON_DOWN) btn_dn++; if (mo->usButtonFlags & RI_MOUSE_LEFT_BUTTON_UP) btn_up++; }
        else if (r->header.dwType == RIM_TYPEKEYBOARD && r->data.keyboard.MakeCode == 0x1e) { if (r->data.keyboard.Flags & RI_KEY_BREAK) key_up++; else if (r->data.keyboard.VKey == 'A') key_dn++; } } }
    if (m == WM_MOUSEMOVE) legacy_move++; if (m == WM_LBUTTONDOWN) legacy_btn++; if (m == WM_KEYDOWN && w == 'A') legacy_key++;
    return DefWindowProcA(h, m, w, l); }
int WINAPI WinMain(HINSTANCE hi, HINSTANCE hp, LPSTR cmd, int show) {
    outf = CreateFileA("C:\\rawin_hw.txt", GENERIC_WRITE, FILE_SHARE_READ, NULL, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
    WNDCLASSA wc = { 0 }; wc.lpfnWndProc = WP; wc.hInstance = hi; wc.lpszClassName = "hwcls"; RegisterClassA(&wc);
    HWND w = CreateWindowExA(0, "hwcls", "hw", WS_POPUP | WS_VISIBLE, 0, 0, 1024, 768, NULL, NULL, hi, NULL);
    RAWINPUTDEVICE rd[2] = { { 1, 2, RIDEV_INPUTSINK, w }, { 1, 6, RIDEV_INPUTSINK, w } }; RegisterRawInputDevices(rd, 2, sizeof rd[0]);
    DWORD t0 = GetTickCount(); MSG m; while (GetTickCount() - t0 < 9000) { while (PeekMessageA(&m, NULL, 0, 0, PM_REMOVE)) { TranslateMessage(&m); DispatchMessageA(&m); } Sleep(5); }
    P("hw.rawinput.abs_move %s (%d)\nhw.rawinput.relative_move_5_-3 %s (%d)\nhw.rawinput.left_down %s\nhw.rawinput.left_up %s\nhw.rawinput.key_A_down %s\nhw.rawinput.key_A_up %s\n",
      abs_seen ? "PASS" : "FAIL", abs_seen, rel_ok ? "PASS" : "FAIL", rel_ok, btn_dn ? "PASS" : "FAIL", btn_up ? "PASS" : "FAIL", key_dn ? "PASS" : "FAIL", key_up ? "PASS" : "FAIL");
    P("hw.legacy.mouse_move %s (%d)\nhw.legacy.lbuttondown %s\nhw.legacy.keydown_A %s (focus dependent)\n", legacy_move ? "PASS" : "FAIL", legacy_move, legacy_btn ? "PASS" : "FAIL", legacy_key ? "PASS" : "INFO-none", 0);
    return 0; }
