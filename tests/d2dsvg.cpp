/* Direct2D SVG documents: Teams' title-bar icons (close: an X with arcs; maximize: a rounded square outline whose hole is a second
 * subpath after 'z') drawn through ID2D1DeviceContext5 into a WIC bitmap, checked at points inside and outside the shapes.
 * Also as UTF-16, the way Teams passes it.
 * usage: d2dsvg.exe <result file> */
#include <windows.h>
#include <shlwapi.h>
#include <wincodec.h>
#include <d2d1_3.h>
#include <stdio.h>

static const char close_svg[] = "<svg viewBox='0 0 16 16'><path d='M2.589 2.716l.058-.069a.498.498 0 01.637-.058l.069.058L8 7.293l4.646-4.647a.5.5 0 01.707.707L8.707 8l4.647 4.646a.5.5 0 01.058.638l-.058.069a.5.5 0 01-.638.058l-.069-.058L8 8.707l-4.646 4.647a.5.5 0 01-.707-.707L7.293 8 2.646 3.354a.501.501 0 01-.057-.638l.058-.069-.058.069z'></path></svg>";
static const char max_svg[] = "<svg viewBox='0 0 16 16'><path d='M4.5 3A1.5 1.5 0 003 4.5v7A1.5 1.5 0 004.5 13h7a1.5 1.5 0 001.5-1.5v-7A1.5 1.5 0 0011.5 3h-7zm0 1h7a.5.5 0 01.5.5v7a.5.5 0 01-.5.5h-7a.5.5 0 01-.5-.5v-7a.5.5 0 01.5-.5z'></path></svg>";

static const char restore_svg[] = "<svg viewBox='0 0 16 16'><path d='M5.084 4a1.5 1.5 0 011.415-1h3.5a3 3 0 013 3v3.5a1.5 1.5 0 01-1 1.415V6a2 2 0 00-2-2H5.084z'></path><path d='M4.5 5h5A1.5 1.5 0 0111 6.5v5A1.5 1.5 0 019.5 13h-5A1.5 1.5 0 013 11.5v-5A1.5 1.5 0 014.5 5zm0 1a.5.5 0 00-.5.5v5a.5.5 0 00.5.5h5a.5.5 0 00.5-.5v-5a.5.5 0 00-.5-.5h-5z'></path></svg>";
static const char min_svg[] = "<svg viewBox='0 0 16 16'><path d='M3.5 7h9c.28 0 .5.22.5.5s-.22.5-.5.5h-9c-.28 0-.5-.22-.5-.5s.22-.5.5-.5z'></path></svg>";

static FILE *o;
static int bad;

/* alpha of the pixel at viewBox point (x, y), drawn at 4 px per unit */
static int alpha_at(IWICBitmap *bmp, float x, float y)
{
    WICRect r = { (INT)(x * 4), (INT)(y * 4), 1, 1 };
    IWICBitmapLock *lock; UINT size, stride; BYTE *px; int a = -1;
    if (SUCCEEDED(bmp->Lock(&r, WICBitmapLockRead, &lock))) {
        lock->GetStride(&stride); lock->GetDataPointer(&size, &px); a = px[3]; lock->Release(); }
    return a;
}

static void draw(ID2D1Factory *f, IWICImagingFactory *wic, const char *svg, const char *name, float in_x, float in_y, float out_x, float out_y,
        BOOL wide)
{
    IWICBitmap *bmp; ID2D1RenderTarget *rt; ID2D1DeviceContext5 *dc; ID2D1SvgDocument *doc = NULL; HRESULT hr;
    D2D1_RENDER_TARGET_PROPERTIES props = D2D1::RenderTargetProperties(D2D1_RENDER_TARGET_TYPE_SOFTWARE,
            D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED));
    wic->CreateBitmap(64, 64, GUID_WICPixelFormat32bppPBGRA, WICBitmapCacheOnLoad, &bmp);
    if (FAILED(hr = f->CreateWicBitmapRenderTarget(bmp, &props, &rt))) { fprintf(o, "FAIL %s render target %08lx\n", name, hr); bad = 1; return; }
    if (FAILED(hr = rt->QueryInterface(__uuidof(ID2D1DeviceContext5), (void **)&dc))) { fprintf(o, "FAIL %s no ID2D1DeviceContext5 %08lx\n", name, hr); bad = 1; return; }
    /* Teams hands the XML over as UTF-16 (a wide string's bytes), with no byte order mark */
    WCHAR wsvg[2048]; int wn = MultiByteToWideChar(CP_UTF8, 0, svg, -1, wsvg, 2048) - 1;
    IStream *s = wide ? SHCreateMemStream((const BYTE *)wsvg, wn * sizeof(WCHAR)) : SHCreateMemStream((const BYTE *)svg, (UINT)strlen(svg));
    if (FAILED(hr = dc->CreateSvgDocument(s, D2D1::SizeF(64, 64), &doc))) { fprintf(o, "FAIL %s CreateSvgDocument %08lx\n", name, hr); bad = 1; return; }
    dc->BeginDraw(); dc->Clear(D2D1::ColorF(0, 0, 0, 0)); dc->DrawSvgDocument(doc);
    if (FAILED(hr = dc->EndDraw())) { fprintf(o, "FAIL %s EndDraw %08lx\n", name, hr); bad = 1; }
    int ain = alpha_at(bmp, in_x, in_y), aout = alpha_at(bmp, out_x, out_y);
    fprintf(o, "%s: alpha %d inside, %d outside\n", name, ain, aout);
    if (ain < 200 || aout > 20) { fprintf(o, "FAIL %s\n", name); bad = 1; }
    doc->Release(); s->Release(); dc->Release(); rt->Release(); bmp->Release();
}

int wmain(int argc, wchar_t **argv)
{
    ID2D1Factory *f; IWICImagingFactory *wic;
    o = argc > 1 ? _wfopen(argv[1], L"w") : stdout;
    if (!o) return 1;
    CoInitializeEx(NULL, COINIT_MULTITHREADED);
    if (FAILED(D2D1CreateFactory(D2D1_FACTORY_TYPE_SINGLE_THREADED, __uuidof(ID2D1Factory), NULL, (void **)&f))) { fprintf(o, "FAIL factory\n"); return 1; }
    if (FAILED(CoCreateInstance(CLSID_WICImagingFactory, NULL, CLSCTX_INPROC_SERVER, IID_IWICImagingFactory, (void **)&wic))) { fprintf(o, "FAIL wic\n"); return 1; }
    draw(f, wic, close_svg, "close", 8.0f, 8.0f, 8.0f, 4.0f, FALSE);        /* the X's crossing; between its upper arms */
    draw(f, wic, max_svg, "maximize", 3.4f, 8.0f, 8.0f, 8.0f, FALSE);      /* the outline's left side; its hollow centre */
    draw(f, wic, close_svg, "close utf-16", 8.0f, 8.0f, 8.0f, 4.0f, TRUE);
    draw(f, wic, restore_svg, "restore utf-16", 3.4f, 9.0f, 7.0f, 9.0f, TRUE);   /* the front square's left side; its centre */
    draw(f, wic, min_svg, "minimize utf-16", 8.0f, 7.5f, 8.0f, 4.0f, TRUE);     /* the bar; above it */
    if (!bad) fprintf(o, "D2DSVG OK\n");
    fclose(o);
    return bad;
}
