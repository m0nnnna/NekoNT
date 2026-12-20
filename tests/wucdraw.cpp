/* Windows.UI.Composition drawn into a layered child window, the way Teams draws its caption buttons: a desktop window target on a
 * WS_EX_LAYERED | WS_EX_NOREDIRECTIONBITMAP child (with layered attributes set), a container visual sized to it, a sprite filled with a
 * color brush, and a sprite filled with a mask brush (a color brush through a surface brush over a drawing surface the app draws a square
 * into with Direct2D).  Checked on the screen: the color sprite, the masked square, and the backdrop around the square (the parent's
 * color, taken from beside the child).
 * The composition interfaces are called by vtable slot, as their ABI defines them: the SDK headers here have no C++ projection.
 * usage: wucdraw.exe <result file> */
#include <windows.h>
#include <roapi.h>
#include <winstring.h>
#include <d3d11.h>
#include <d2d1_1.h>
#include <stdio.h>

static FILE *o;
static int bad;

#define CALL(p, slot, sig, ...) ((sig)(*(void ***)(p))[slot])(p, ##__VA_ARGS__)
typedef HRESULT (*QI_t)(void *, REFIID, void **);
typedef HRESULT (*PP_t)(void *, void **);
typedef HRESULT (*PUT_t)(void *, void *);

struct v2 { float x, y; };
struct v3 { float x, y, z; };

static const IID IID_ICompositorDesktopInterop = {0x29e691fa,0x4567,0x4dca,{0xb3,0x19,0xd0,0xf2,0x07,0xeb,0x68,0x07}};
static const IID IID_ICompositorInterop = {0x25297d5c,0x3ad4,0x4c9c,{0xb5,0xcf,0xe3,0x6a,0x38,0x51,0x23,0x30}};
static const IID IID_ICompositor2 = {0x735081dc,0x5e24,0x45da,{0xa3,0x8f,0xe3,0x2c,0xc3,0x49,0xa9,0xa0}};
static const IID IID_ICompositionTarget = {0xa1bea8ba,0xd726,0x4663,{0x81,0x29,0x6b,0x5e,0x79,0x27,0xff,0xa6}};
static const IID IID_IContainerVisual = {0x02f6bc74,0xed20,0x4773,{0xaf,0xe6,0xd4,0x9b,0x4a,0x93,0xdb,0x32}};
static const IID IID_IVisual = {0x117e202d,0xa859,0x4c89,{0x87,0x3b,0xc2,0xaa,0x56,0x67,0x88,0xe3}};
static const IID IID_IVisual2 = {0x3052b611,0x56c3,0x4c3e,{0x8b,0xf3,0xf6,0xe1,0xad,0x47,0x3f,0x06}};
static const IID IID_ICompositionDrawingSurfaceInterop = {0xfd04e6e3,0xfe0c,0x4c3c,{0xab,0x19,0xa0,0x76,0x01,0xa5,0x76,0xee}};

static void check(HRESULT hr, const char *what) { if (FAILED(hr)) { fprintf(o, "FAIL %s %08lx\n", what, hr); fclose(o); ExitProcess(1); } }
static void *qi(void *p, REFIID iid, const char *what) { void *r = NULL; check(CALL(p, 0, QI_t, iid, &r), what); return r; }

/* Windows.UI.Color is A, R, G, B */
static UINT32 color(BYTE a, BYTE r, BYTE g, BYTE b) { return a | r << 8 | g << 16 | (UINT32)b << 24; }

static void visual_place(void *visual, float x, float y, float w, float h)
{
    void *v = qi(visual, IID_IVisual, "IVisual");
    struct v3 off = {x, y, 0}; struct v2 sz = {w, h};
    check(CALL(v, 21, HRESULT (*)(void *, struct v3), off), "put_Offset");
    check(CALL(v, 36, HRESULT (*)(void *, struct v2), sz), "put_Size");
    CALL(v, 2, ULONG (*)(void *));
}

static LRESULT CALLBACK proc(HWND h, UINT m, WPARAM w, LPARAM l)
{
    if (m == WM_DESTROY) PostQuitMessage(0);
    return DefWindowProcW(h, m, w, l);
}

static void pump(int ms)
{
    DWORD end = GetTickCount() + ms; MSG msg;
    while ((int)(end - GetTickCount()) > 0) {
        while (PeekMessageW(&msg, NULL, 0, 0, PM_REMOVE)) { TranslateMessage(&msg); DispatchMessageW(&msg); }
        Sleep(10);
    }
}

static void expect(HWND child, int x, int y, COLORREF want, const char *what)
{
    POINT p = {x, y}; HDC dc = GetDC(NULL); COLORREF c;
    ClientToScreen(child, &p);
    c = GetPixel(dc, p.x, p.y);
    ReleaseDC(NULL, dc);
    fprintf(o, "%s at %d,%d: %06lx (want %06lx)\n", what, x, y, (unsigned long)c, (unsigned long)want);
    if (c != want) bad = 1;
}

int wmain(int argc, wchar_t **argv)
{
    WNDCLASSW wc = {0}; HWND parent, child; HSTRING cls; void *insp, *compositor, *desk, *target, *ctarget, *root, *c2, *interop;
    void *green, *red, *sprite1, *sprite2, *gdev, *surface, *sinterop, *sbrush, *mask, *children, *spr;
    ID3D11Device *d3d; IDXGIDevice *dxgi; ID2D1Factory1 *f; ID2D1Device *d2d; ID2D1DeviceContext *dc; POINT off; HRESULT hr;
    static const WCHAR name[] = L"Windows.UI.Composition.Compositor";

    o = argc > 1 ? _wfopen(argv[1], L"w") : stdout;
    if (!o) return 1;
    check(RoInitialize(RO_INIT_SINGLETHREADED), "RoInitialize");

    wc.lpfnWndProc = proc; wc.hInstance = GetModuleHandleW(NULL); wc.lpszClassName = L"wucdraw";
    wc.hbrBackground = CreateSolidBrush(RGB(0, 0, 255));
    RegisterClassW(&wc);
    parent = CreateWindowExW(0, L"wucdraw", L"wucdraw", WS_OVERLAPPEDWINDOW | WS_VISIBLE, 50, 50, 300, 200, NULL, NULL, wc.hInstance, NULL);
    child = CreateWindowExW(WS_EX_LAYERED | WS_EX_NOREDIRECTIONBITMAP, L"wucdraw", NULL, WS_CHILD | WS_VISIBLE, 100, 50, 64, 32,
                            parent, NULL, wc.hInstance, NULL);
    if (!parent || !child) { fprintf(o, "FAIL windows %lu\n", GetLastError()); return 1; }
    SetLayeredWindowAttributes(child, 0, 255, LWA_ALPHA);
    pump(300);

    check(WindowsCreateString(name, (UINT32)wcslen(name), &cls), "WindowsCreateString");
    check(RoActivateInstance(cls, (IInspectable **)&insp), "RoActivateInstance Compositor");
    compositor = insp;   /* its default interface, ICompositor */
    desk = qi(compositor, IID_ICompositorDesktopInterop, "ICompositorDesktopInterop");
    check(CALL(desk, 3, HRESULT (*)(void *, HWND, BOOL, void **), child, FALSE, &target), "CreateDesktopWindowTarget");
    ctarget = qi(target, IID_ICompositionTarget, "ICompositionTarget");

    /* the root fills the target window */
    check(CALL(compositor, 9, PP_t, &root), "CreateContainerVisual");
    { void *v2 = qi(root, IID_IVisual2, "IVisual2"); struct v2 one = {1, 1};
      check(CALL(v2, 11, HRESULT (*)(void *, struct v2), one), "put_RelativeSizeAdjustment"); }

    /* a green square */
    check(CALL(compositor, 8, HRESULT (*)(void *, UINT32, void **), color(255, 0, 255, 0), &green), "CreateColorBrush green");
    check(CALL(compositor, 22, PP_t, &sprite1), "CreateSpriteVisual");
    check(CALL(sprite1, 7, PUT_t, green), "put_Brush");
    visual_place(sprite1, 0, 0, 16, 16);

    /* a red square drawn through a mask: an 8x8 opaque square in the middle of a 16x16 drawing surface */
    check(D3D11CreateDevice(NULL, D3D_DRIVER_TYPE_HARDWARE, NULL, D3D11_CREATE_DEVICE_BGRA_SUPPORT, NULL, 0, D3D11_SDK_VERSION, &d3d, NULL, NULL),
          "D3D11CreateDevice");
    check(d3d->QueryInterface(__uuidof(IDXGIDevice), (void **)&dxgi), "IDXGIDevice");
    check(D2D1CreateFactory(D2D1_FACTORY_TYPE_SINGLE_THREADED, __uuidof(ID2D1Factory1), NULL, (void **)&f), "D2D1CreateFactory");
    check(f->CreateDevice(dxgi, &d2d), "ID2D1Factory1::CreateDevice");
    interop = qi(compositor, IID_ICompositorInterop, "ICompositorInterop");
    check(CALL(interop, 5, HRESULT (*)(void *, IUnknown *, void **), d2d, &gdev), "CreateGraphicsDevice");
    { struct v2 sz = {16, 16};
      check(CALL(gdev, 6, HRESULT (*)(void *, struct v2, int, int, void **), sz, 87, 1, &surface), "CreateDrawingSurface"); }
    sinterop = qi(surface, IID_ICompositionDrawingSurfaceInterop, "ICompositionDrawingSurfaceInterop");
    check(CALL(sinterop, 3, HRESULT (*)(void *, const RECT *, REFIID, void **, POINT *), NULL, __uuidof(ID2D1DeviceContext), (void **)&dc, &off),
          "BeginDraw");
    { ID2D1SolidColorBrush *b; dc->Clear(D2D1::ColorF(0, 0, 0, 0));
      dc->CreateSolidColorBrush(D2D1::ColorF(0, 0, 0, 1), &b);
      dc->FillRectangle(D2D1::RectF(off.x + 4.0f, off.y + 4.0f, off.x + 12.0f, off.y + 12.0f), b); b->Release(); dc->Release(); }
    check(CALL(sinterop, 4, HRESULT (*)(void *)), "EndDraw");
    check(CALL(compositor, 24, HRESULT (*)(void *, void *, void **), surface, &sbrush), "CreateSurfaceBrushWithSurface");
    c2 = qi(compositor, IID_ICompositor2, "ICompositor2");
    check(CALL(c2, 13, PP_t, &mask), "CreateMaskBrush");
    check(CALL(compositor, 8, HRESULT (*)(void *, UINT32, void **), color(255, 255, 0, 0), &red), "CreateColorBrush red");
    check(CALL(mask, 7, PUT_t, sbrush), "put_Mask");
    check(CALL(mask, 9, PUT_t, red), "put_Source");
    check(CALL(compositor, 22, PP_t, &sprite2), "CreateSpriteVisual");
    check(CALL(sprite2, 7, PUT_t, mask), "put_Brush");
    visual_place(sprite2, 16, 0, 16, 16);

    spr = qi(root, IID_IContainerVisual, "IContainerVisual");
    check(CALL(spr, 6, PP_t, &children), "get_Children");
    check(CALL(children, 9, PUT_t, sprite1), "InsertAtTop");
    check(CALL(children, 9, PUT_t, sprite2), "InsertAtTop");
    check(CALL(ctarget, 7, PUT_t, root), "put_Root");
    pump(1500);

    expect(child, 8, 8, RGB(0, 255, 0), "color sprite");
    expect(child, 24, 8, RGB(255, 0, 0), "masked square");
    expect(child, 17, 1, RGB(0, 0, 255), "backdrop beside the square");
    expect(child, 48, 24, RGB(0, 0, 255), "backdrop where no visual is");
    if (!bad) fprintf(o, "WUCDRAW OK\n");
    fclose(o);
    (void)hr;
    return bad;
}
