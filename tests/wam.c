/* wam.c - Web Account Manager (windows.security.authentication.web.core) client test, through the WinRT ABI only.
   Finds the Microsoft account provider, asks for a token for Teams' Microsoft-account client with a scope login.live.com
   refuses, and checks the error comes back: login.live.com answers with an HTTP redirect to the broker URI, so this exercises
   the sign-in window, the WebBrowser control and the redirect capture without anyone signing in.
     wam.exe [scope]      default scope: nekont.invalid.scope (expects ProviderError mentioning 'scope')
   With a real scope it waits for a sign-in in the window and prints the status, the account id and the token length.
   With NEKONT_WAM_TEST_URL set, the window opens that local page instead: a watcher activates another window and then the
   sign-in window again and types, and the keys must reach the page, not stay with the sign-in frame. */
#include <windows.h>
#include <stdio.h>
#include <string.h>

typedef struct HSTRING__ *HSTRING;
typedef HRESULT (WINAPI *pRoGetActivationFactory)(HSTRING, REFIID, void **);
typedef HRESULT (WINAPI *pWindowsCreateString)(const WCHAR *, UINT32, HSTRING *);
typedef const WCHAR *(WINAPI *pWindowsGetStringRawBuffer)(HSTRING, UINT32 *);
typedef HRESULT (WINAPI *pRoInitialize)(int);
static pRoGetActivationFactory RoGetActivationFactory_;
static pWindowsCreateString WindowsCreateString_;
static pWindowsGetStringRawBuffer WindowsGetStringRawBuffer_;

static const GUID IID_IWebAuthenticationCoreManagerStatics = {0x6aca7c92, 0xa581, 0x4479, {0x9c, 0x10, 0x75, 0x2e, 0xff, 0x44, 0xfd, 0x34}};
static const GUID IID_IWebAuthenticationCoreManagerInterop = {0xf4b8e804, 0x811e, 0x4436, {0xb6, 0x9c, 0x44, 0xcb, 0x67, 0xb7, 0x20, 0x84}};
static const GUID IID_IWebTokenRequestFactory = {0x6cf2141c, 0x0ff0, 0x4c67, {0xb8, 0x4f, 0x99, 0xdd, 0xbe, 0x4a, 0x72, 0xc9}};
static const GUID IID_IAsyncInfo = {0x00000036, 0x0000, 0x0000, {0xc0, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x46}};
static const GUID IID_IAsyncOperation_WebTokenRequestResult = {0x0a815852, 0x7c44, 0x5674, {0xb3, 0xd2, 0xfa, 0x2e, 0x4c, 0x1e, 0x46, 0xc9}};
static const GUID IID_IWebAccount2 = {0x7b56d6f8, 0x990b, 0x4eb5, {0x94, 0xa7, 0x56, 0x21, 0xf3, 0xa8, 0xb8, 0x24}};

typedef HRESULT (WINAPI *method)(void *, ...);
#define VT(obj, slot) ((method)((*(void ***)(obj))[slot]))
#define RELEASE(obj) ((ULONG (WINAPI *)(void *))((*(void ***)(obj))[2]))(obj)

static HSTRING hs(const WCHAR *s)
{
    HSTRING h = NULL;
    WindowsCreateString_(s, wcslen(s), &h);
    return h;
}

/* waits for an IAsyncOperation<T*> and returns GetResults() */
static HRESULT wait_op(void *op, void **result)
{
    void *info;
    int status = 0, i;
    HRESULT hr = ((HRESULT (WINAPI *)(void *, REFIID, void **))((*(void ***)op)[0]))(op, &IID_IAsyncInfo, &info);
    if (FAILED(hr)) return hr;
    for (i = 0; i < 6000; i++) /* 10 minutes, for a real sign-in */
    {
        ((HRESULT (WINAPI *)(void *, int *))((*(void ***)info)[7]))(info, &status); /* IAsyncInfo::get_Status */
        if (status) break;
        Sleep(100);
    }
    RELEASE(info);
    if (status != 1) { printf("async status %d\n", status); return E_FAIL; }
    return ((HRESULT (WINAPI *)(void *, void **))((*(void ***)op)[8]))(op, result); /* IAsyncOperation::GetResults */
}

static int test_mode;
static BOOL CALLBACK find_page(HWND h, LPARAM lp) { WCHAR c[64]; GetClassNameW(h, c, 64); if (!wcscmp(c, L"Chrome_WidgetWin_1")) { *(HWND *)lp = h; return FALSE; } return TRUE; }
static void key_scan(WORD sc, BOOL up) { INPUT in = {0}; in.type = INPUT_KEYBOARD; in.ki.wScan = sc; in.ki.dwFlags = KEYEVENTF_SCANCODE | (up ? KEYEVENTF_KEYUP : 0); SendInput(1, &in, sizeof in); Sleep(15); }
/* test mode (NEKONT_WAM_TEST_URL, a local page that puts what is typed in its title): activate another window and the sign-in window
   again, type, and check the page got the keys, then close the window */
static DWORD WINAPI focus_watch(void *arg)
{
    HWND other = CreateWindowW(L"STATIC", L"wam other", WS_OVERLAPPEDWINDOW | WS_VISIBLE, 0, 0, 200, 100, NULL, NULL, NULL, NULL), frame = NULL, page = NULL;
    WCHAR t[256] = L""; MSG m; int i;
    for (i = 0; i < 1200; i++)
    {
        while (PeekMessageW(&m, NULL, 0, 0, PM_REMOVE)) DispatchMessageW(&m);
        if ((frame = FindWindowW(NULL, L"Sign in to your account"))) { page = NULL; EnumChildWindows(frame, find_page, (LPARAM)&page); }
        if (page && GetWindowTextW(page, t, 256) && !wcscmp(t, L"ready")) break;
        Sleep(50);
    }
    if (!page || wcscmp(t, L"ready")) { printf("FAIL test page did not load (title %ls)\n", t); fflush(stdout); return 0; }
    {   /* click into the field, as a user does */
        RECT r; INPUT in[2] = {0}; GetWindowRect(page, &r); SetCursorPos(r.left + 40, r.top + 15);
        in[0].type = in[1].type = INPUT_MOUSE; in[0].mi.dwFlags = MOUSEEVENTF_LEFTDOWN; in[1].mi.dwFlags = MOUSEEVENTF_LEFTUP; SendInput(2, in, sizeof(INPUT));
        Sleep(800);
    }
    SetForegroundWindow(other); for (i = 0; i < 40; i++) { while (PeekMessageW(&m, NULL, 0, 0, PM_REMOVE)) DispatchMessageW(&m); Sleep(10); }
    SetForegroundWindow(frame); Sleep(800);
    { GUITHREADINFO g = {sizeof g}; WCHAR c[64] = L""; GetGUIThreadInfo(GetWindowThreadProcessId(frame, NULL), &g); if (g.hwndFocus) GetClassNameW(g.hwndFocus, c, 64);
      printf("focus after switching back: %p %ls (frame %p, page %p)\n", g.hwndFocus, c, frame, page); fflush(stdout); }
    { static const WORD sc[] = { 0x1e, 0x30, 0x2e, 0x02, 0x03 };   /* a b c 1 2 */
      for (i = 0; i < 5; i++) { key_scan(sc[i], FALSE); key_scan(sc[i], TRUE); } }
    Sleep(1500);
    GetWindowTextW(page, t, 256);
    printf("%s keys typed after switching back reach the page (title %ls)\n", wcsstr(t, L"ready abc12") == t ? "PASS" : "FAIL", t); fflush(stdout);
    PostMessageW(frame, WM_CLOSE, 0, 0);
    DestroyWindow(other);
    return 0;
}

int main(int argc, char **argv)
{
    HMODULE combase = LoadLibraryW(L"combase.dll");
    WCHAR scope[512];
    void *statics, *interop, *factory, *op, *provider = NULL, *request, *result = NULL;
    int status = -1;
    HRESULT hr;

    RoGetActivationFactory_ = (void *)GetProcAddress(combase, "RoGetActivationFactory");
    WindowsCreateString_ = (void *)GetProcAddress(combase, "WindowsCreateString");
    WindowsGetStringRawBuffer_ = (void *)GetProcAddress(combase, "WindowsGetStringRawBuffer");
    ((pRoInitialize)GetProcAddress(combase, "RoInitialize"))(1);
    if ((test_mode = GetEnvironmentVariableW(L"NEKONT_WAM_TEST_URL", NULL, 0) != 0)) CloseHandle(CreateThread(NULL, 0, focus_watch, NULL, 0, NULL));
    MultiByteToWideChar(CP_UTF8, 0, argc > 1 ? argv[1] : "nekont.invalid.scope", -1, scope, 512);

    hr = RoGetActivationFactory_(hs(L"Windows.Security.Authentication.Web.Core.WebAuthenticationCoreManager"),
                                 &IID_IWebAuthenticationCoreManagerStatics, &statics);
    if (FAILED(hr)) { printf("FAIL manager factory %08lx\n", hr); return 1; }
    /* FindAccountProviderWithAuthorityAsync (slot 12) */
    hr = VT(statics, 12)(statics, hs(L"https://login.microsoft.com"), hs(L"consumers"), &op);
    if (FAILED(hr) || FAILED(hr = wait_op(op, &provider)) || !provider) { printf("FAIL find provider %08lx\n", hr); return 1; }

    hr = RoGetActivationFactory_(hs(L"Windows.Security.Authentication.Web.Core.WebTokenRequest"), &IID_IWebTokenRequestFactory, &factory);
    if (FAILED(hr)) { printf("FAIL request factory %08lx\n", hr); return 1; }
    /* IWebTokenRequestFactory::CreateWithPromptType (slot 7): provider, scope, client id, prompt */
    hr = VT(factory, 7)(factory, provider, hs(scope), hs(L"8ec6bc83-69c8-4392-8f08-b3c986009232"), 1, &request);
    if (FAILED(hr)) { printf("FAIL create request %08lx\n", hr); return 1; }

    hr = ((HRESULT (WINAPI *)(void *, REFIID, void **))((*(void ***)statics)[0]))(statics, &IID_IWebAuthenticationCoreManagerInterop, &interop);
    if (FAILED(hr)) { printf("FAIL interop %08lx\n", hr); return 1; }
    /* RequestTokenForWindowAsync (slot 6) */
    hr = ((HRESULT (WINAPI *)(void *, HWND, void *, REFIID, void **))((*(void ***)interop)[6]))(interop, NULL, request,
                                                                                               &IID_IAsyncOperation_WebTokenRequestResult, &op);
    if (FAILED(hr) || FAILED(hr = wait_op(op, &result)) || !result) { printf("FAIL request token %08lx\n", hr); return 1; }

    VT(result, 7)(result, &status); /* get_ResponseStatus */
    printf("status %d\n", status);
    if (status == 0)
    {
        void *responses, *response, *account, *account2;
        HSTRING token = NULL, id = NULL;
        UINT32 len = 0;
        VT(result, 6)(result, &responses);                 /* get_ResponseData: IVectorView<WebTokenResponse> */
        VT(responses, 6)(responses, 0, &response);         /* GetAt */
        VT(response, 6)(response, &token);                 /* get_Token */
        VT(response, 8)(response, &account);               /* get_WebAccount */
        ((HRESULT (WINAPI *)(void *, REFIID, void **))((*(void ***)account)[0]))(account, &IID_IWebAccount2, &account2);
        VT(account2, 6)(account2, &id);                    /* IWebAccount2::get_Id */
        WindowsGetStringRawBuffer_(token, &len);
        printf("PASS signed in, account id %ls, token length %u\n", WindowsGetStringRawBuffer_(id, NULL), len);
        return 0;
    }
    else
    {
        void *error = NULL;
        HSTRING message = NULL;
        UINT32 code = 0;
        VT(result, 8)(result, &error);                     /* get_ResponseError */
        if (error)
        {
            VT(error, 6)(error, &code);
            VT(error, 7)(error, &message);
        }
        printf("error %08x %ls\n", code, message ? WindowsGetStringRawBuffer_(message, NULL) : L"(none)");
        if (test_mode)
        {
            printf("%s closing the window comes back as a cancel (status %d)\n", status == 1 ? "PASS" : "FAIL", status);
            return status != 1;
        }
        if (argc <= 1)
        {
            BOOL ok = status == 5 && message && wcsstr(WindowsGetStringRawBuffer_(message, NULL), L"scope");
            printf("%s invalid scope comes back as a provider error\n", ok ? "PASS" : "FAIL");
            return !ok;
        }
    }
    return 1;
}
