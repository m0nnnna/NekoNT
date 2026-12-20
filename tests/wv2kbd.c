/* wv2kbd.c - keyboard input reaches a WebView2 page hosted in this process's window (the browser's window is a child
   window of another process; Windows attaches the two threads' input, and each thread still gets only the keys for its
   own windows). Clicks into an <input>, types with SendInput and reads the value back with ExecuteScript.
   Prints "PASS wv2kbd typed text arrived" or FAIL. Needs the WebView2 runtime under Program Files (x86). */
#include <windows.h>
#include <stdio.h>
#include <wchar.h>
#include <string.h>

typedef HRESULT (WINAPI *createenv_fn)(BOOL, int, const WCHAR *, IUnknown *, IUnknown *);
static const GUID IID_EnvCompleted = {0x4e8a3389,0xc9d8,0x4bd2,{0xb6,0xb5,0x12,0x4f,0xee,0x6c,0xc1,0x4d}};
static const GUID IID_CtrlCompleted = {0x6c4819f3,0xc9b7,0x4260,{0x81,0x27,0xc9,0xf5,0xbd,0xe7,0xf6,0x8c}};
static const GUID IID_ScriptCompleted = {0x49511172,0xcc67,0x4bca,{0x99,0x23,0x13,0x71,0x12,0xf4,0xc4,0xcc}};
#define VT(o, n) ((*(void ***)(o))[n])

static HWND win;
static void *controller, *webview;
static WCHAR result[256];
static int got_result, page_ready;

struct handler { void *vtbl; const GUID *iid; };
static HRESULT WINAPI h_qi(struct handler *h, REFIID iid, void **out)
{
    if (IsEqualGUID(iid, &IID_IUnknown) || IsEqualGUID(iid, h->iid)) { *out = h; return S_OK; }
    *out = NULL; return E_NOINTERFACE;
}
static ULONG WINAPI h_ref(struct handler *h) { return 1; }

static HRESULT WINAPI script_invoke(struct handler *h, HRESULT hr, const WCHAR *json)
{
    swprintf(result, 256, L"%ls", json ? json : L"(null)");
    got_result = 1;
    return S_OK;
}
static HRESULT WINAPI ctrl_invoke(struct handler *h, HRESULT hr, IUnknown *ctrl)
{
    RECT rc;
    printf("controller hr %08lx\n", hr); fflush(stdout);
    if (FAILED(hr) || !ctrl) return S_OK;
    controller = ctrl; ctrl->lpVtbl->AddRef(ctrl);
    GetClientRect(win, &rc);
    ((HRESULT (WINAPI *)(void *, RECT))VT(controller, 6))(controller, rc);        /* put_Bounds */
    ((HRESULT (WINAPI *)(void *, BOOL))VT(controller, 4))(controller, TRUE);      /* put_IsVisible */
    ((HRESULT (WINAPI *)(void *, void **))VT(controller, 25))(controller, &webview); /* get_CoreWebView2 */
    ((HRESULT (WINAPI *)(void *, const WCHAR *))VT(webview, 6))(webview,
        L"<html><body style='background:#fff'><input id=i autofocus style='font-size:40px;width:90%' onkeydown='document.title+=\"[\"+event.key+\"]\"'></body></html>"); /* NavigateToString */
    ((HRESULT (WINAPI *)(void *, int))VT(controller, 12))(controller, 0);         /* MoveFocus(PROGRAMMATIC) */
    page_ready = 1;
    return S_OK;
}
static HRESULT WINAPI env_invoke(struct handler *h, HRESULT hr, IUnknown *env);
static void *env_vtbl[] = { h_qi, h_ref, h_ref, env_invoke };
static void *ctrl_vtbl[] = { h_qi, h_ref, h_ref, ctrl_invoke };
static void *script_vtbl[] = { h_qi, h_ref, h_ref, script_invoke };
static struct handler env_h = { env_vtbl, &IID_EnvCompleted }, ctrl_h = { ctrl_vtbl, &IID_CtrlCompleted },
                      script_h = { script_vtbl, &IID_ScriptCompleted };
static HRESULT WINAPI env_invoke(struct handler *h, HRESULT hr, IUnknown *env)
{
    printf("environment hr %08lx\n", hr); fflush(stdout);
    if (SUCCEEDED(hr) && env)
        ((HRESULT (WINAPI *)(void *, HWND, void *))VT(env, 3))(env, win, &ctrl_h); /* CreateCoreWebView2Controller */
    return S_OK;
}



static void dumpw(HWND h,int d){
  char c[128]="",t[64]=""; DWORD pid=0,tid=GetWindowThreadProcessId(h,&pid); RECT r; GetWindowRect(h,&r);
  GetClassNameA(h,c,sizeof c); GetWindowTextA(h,t,sizeof t);
  printf("%*s%p [%s] \"%.30s\" pid=%lu tid=%lu vis=%d style=%08lx ex=%08lx owner=%p (%ld,%ld %ldx%ld)\n",d*2,"",h,c,t,pid,tid,IsWindowVisible(h),(DWORD)GetWindowLongA(h,GWL_STYLE),(DWORD)GetWindowLongA(h,GWL_EXSTYLE),GetWindow(h,GW_OWNER),r.left,r.top,r.right-r.left,r.bottom-r.top);
  for(HWND k=GetWindow(h,GW_CHILD);k;k=GetWindow(k,GW_HWNDNEXT)) dumpw(k,d+1);
}
static int scan_delay = 15;
/* as ntview-wl sends host keys: scan codes, Shift as its own key */
static void scan(WORD sc, BOOL up) { INPUT in = {0}; in.type = INPUT_KEYBOARD; in.ki.wScan = sc; in.ki.dwFlags = KEYEVENTF_SCANCODE | (up ? KEYEVENTF_KEYUP : 0); SendInput(1, &in, sizeof(INPUT)); Sleep(scan_delay); }
static void type_scan(const char *s)
{
    for (; *s; s++)
    {
        /* US layout scan codes; VkKeyScan is not used for digits and '-' (LiberNT returns numpad keys for them) */
        static const char shifted_digits[] = ")!@#$%^&*(";
        const char *sd = strchr(shifted_digits, *s);
        SHORT vks = VkKeyScanA(*s); WORD sc = (WORD)MapVirtualKeyA(vks & 0xff, MAPVK_VK_TO_VSC);
        if (*s >= '0' && *s <= '9') { vks = 0; sc = *s == '0' ? 0x0b : 0x02 + (*s - '1'); }
        else if (sd && *s) { vks = 0x100; sc = sd == shifted_digits ? 0x0b : 0x02 + (WORD)(sd - shifted_digits - 1); }
        else if (*s == '-') { vks = 0; sc = 0x0c; }
        if (vks & 0x100) scan(0x2a, FALSE);
        scan(sc, FALSE); scan(sc, TRUE);
        if (vks & 0x100) scan(0x2a, TRUE);
    }
}
static void key(WORD vk) { INPUT in[2] = {0}; in[0].type = in[1].type = INPUT_KEYBOARD; in[0].ki.wVk = in[1].ki.wVk = vk; in[1].ki.dwFlags = KEYEVENTF_KEYUP; SendInput(2, in, sizeof(INPUT)); }

static HMODULE load_runtime(void)
{
    WCHAR base[MAX_PATH] = L"C:\\Program Files (x86)\\Microsoft\\EdgeWebView\\Application\\", path[MAX_PATH];
    WIN32_FIND_DATAW fd; HANDLE f; HMODULE m = NULL;
    swprintf(path, MAX_PATH, L"%ls*", base);
    if ((f = FindFirstFileW(path, &fd)) == INVALID_HANDLE_VALUE) return NULL;
    do {
        if (!(fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) || fd.cFileName[0] < L'0' || fd.cFileName[0] > L'9') continue;
        swprintf(path, MAX_PATH, L"%ls%ls\\EBWebView\\x64\\EmbeddedBrowserWebView.dll", base, fd.cFileName);
        m = LoadLibraryExW(path, NULL, LOAD_WITH_ALTERED_SEARCH_PATH);
    } while (!m && FindNextFileW(f, &fd));
    FindClose(f);
    return m;
}

int main(void)
{
    if (getenv("WV2KBD_DELAY")) scan_delay = atoi(getenv("WV2KBD_DELAY"));
    WNDCLASSW c = {0}; HMODULE rt; createenv_fn create; DWORD start, typed = 0, asked = 0; int phase = 0;
    CoInitializeEx(NULL, COINIT_APARTMENTTHREADED);
    c.lpfnWndProc = DefWindowProcW; c.lpszClassName = L"WV2KBD"; c.hInstance = GetModuleHandleW(NULL); RegisterClassW(&c);
    win = CreateWindowW(L"WV2KBD", L"wv2kbd", WS_OVERLAPPEDWINDOW | WS_VISIBLE, 300, 300, 700, 300, NULL, NULL, c.hInstance, NULL);
    SetForegroundWindow(win);
    if (!(rt = load_runtime()) || !(create = (createenv_fn)GetProcAddress(rt, "CreateWebViewEnvironmentWithOptionsInternal")))
    { printf("FAIL wv2kbd no WebView2 runtime\n"); return 1; }
    printf("create -> %08lx\n", create(TRUE, 0, L"C:\\wv2kbd-data", NULL, (IUnknown *)&env_h)); fflush(stdout);
    start = GetTickCount();
    while (GetTickCount() - start < 70000 && !got_result)
    {
        MSG m;
        while (PeekMessageW(&m, NULL, 0, 0, PM_REMOVE)) { if (m.message == WM_KEYDOWN) { printf("host got WM_KEYDOWN for %p\n", m.hwnd); fflush(stdout); } TranslateMessage(&m); DispatchMessageW(&m); }
        Sleep(10);
        if (phase == 0 && page_ready && GetTickCount() - start > 25000)
        {
            RECT r; GetWindowRect(win, &r);
            SetCursorPos(r.left + 200, r.top + 70);
            { INPUT in[2] = {0}; in[0].type = in[1].type = INPUT_MOUSE; in[0].mi.dwFlags = MOUSEEVENTF_LEFTDOWN; in[1].mi.dwFlags = MOUSEEVENTF_LEFTUP; SendInput(2, in, sizeof(INPUT)); }
            phase = 1; typed = GetTickCount();
        }
        if (phase == 1 && GetTickCount() - typed > 1000)
        {
            const char *s = "hello"; for (; *s; s++) key((WORD)(VkKeyScanA(*s) & 0xff));
            type_scan(" Pass-Word!12#$");
            phase = 2; asked = GetTickCount();
            dumpw(win, 0);
            { GUITHREADINFO g = {sizeof g}; GetGUIThreadInfo(0, &g); printf("foreground thread: active %p focus %p; mine focus %p fg %p\n", g.hwndActive, g.hwndFocus, GetFocus(), GetForegroundWindow()); fflush(stdout); }
        }
        if (phase == 2 && GetTickCount() - asked > 3000)
        {
            ((HRESULT (WINAPI *)(void *, const WCHAR *, void *))VT(webview, 29))(webview, L"document.hasFocus()+'|'+document.title+'|'+document.getElementById('i').value", &script_h);
            phase = 3;
        }
    }
    printf("value %ls\n", got_result ? result : L"(no answer)");
    printf("%s wv2kbd typed text arrived\n", got_result && wcsstr(result, L"|hello Pass-Word!12#$\"") ? "PASS" : "FAIL");
    fflush(stdout);
    ExitProcess(0);
}
