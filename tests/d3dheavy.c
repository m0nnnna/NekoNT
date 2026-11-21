/* Synthetic heavy D3D9 scene (GPU bridge throughput): every frame clears and issues <draws> textured, alpha-blended quads from one vertex
   buffer, switching among 16 textures and two blend states per draw (under DXVK: a fresh descriptor set + push data per draw), then presents
   with D3DPRESENT_INTERVAL_IMMEDIATE. Runs <secs> seconds, prints frames/fps and checks the final frame's centre pixel through a readback.
   usage: d3dheavy.exe [outfile [draws [secs [WxH [fill]]]]] (default C:\d3dheavy.txt 2000 10 1920x1080 0). fill: that many full-screen
   alpha-blended quads first, a fill-rate (GPU time) load like a game's. Ours. */
#define COBJMACROS
#include <windows.h>
#include <d3d9.h>
#include <stdlib.h>
static HANDLE outf = INVALID_HANDLE_VALUE;
static void P(const char *f, ...) { char b[500]; va_list a; va_start(a, f); int n = wvsprintfA(b, f, a); va_end(a); DWORD w; HANDLE e = GetStdHandle(STD_ERROR_HANDLE);
    if (e && e != INVALID_HANDLE_VALUE) WriteFile(e, b, n, &w, NULL); if (outf != INVALID_HANDLE_VALUE) { WriteFile(outf, b, n, &w, NULL); FlushFileBuffers(outf); } }
static LRESULT CALLBACK WP(HWND h, UINT m, WPARAM w, LPARAM l) { return DefWindowProcA(h, m, w, l); }
typedef IDirect3D9 *(WINAPI *pD3DC)(UINT);
struct vtx { float x, y, z, rhw; DWORD c; float u, v; };
static int arg(char **p, char *d, int n) { int i = 0; while (**p == ' ') (*p)++; while (**p && **p != ' ' && i < n - 1) d[i++] = *(*p)++; d[i] = 0; return i; }
int main(void)
{
    char *cl = GetCommandLineA(), a[MAX_PATH], rp[MAX_PATH] = "C:\\d3dheavy.txt";
    if (*cl == '"') { cl++; while (*cl && *cl != '"') cl++; if (*cl) cl++; } else while (*cl && *cl != ' ') cl++;
    int draws = 2000, secs = 10, W = 1920, H = 1080, fill = 0;
    if (arg(&cl, a, sizeof a)) lstrcpyA(rp, a);
    if (arg(&cl, a, sizeof a)) draws = atoi(a);
    if (arg(&cl, a, sizeof a)) secs = atoi(a);
    if (arg(&cl, a, sizeof a)) { W = atoi(a); char *x = a; while (*x && *x != 'x') x++; if (*x) H = atoi(x + 1); }
    if (arg(&cl, a, sizeof a)) fill = atoi(a);
    outf = CreateFileA(rp, GENERIC_WRITE, FILE_SHARE_READ, NULL, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
    HMODULE h9 = LoadLibraryA("d3d9.dll"); pD3DC create = h9 ? (pD3DC)GetProcAddress(h9, "Direct3DCreate9") : NULL;
    if (!create) { P("SUMMARY FAIL no d3d9\n"); return 1; }
    WNDCLASSA wc = { 0 }; wc.lpfnWndProc = WP; wc.hInstance = GetModuleHandleA(NULL); wc.lpszClassName = "heavy"; RegisterClassA(&wc);
    RECT r = { 0, 0, W, H }; AdjustWindowRect(&r, WS_OVERLAPPEDWINDOW, FALSE);
    HWND w = CreateWindowExA(0, "heavy", "d3dheavy", WS_OVERLAPPEDWINDOW | WS_VISIBLE, 0, 0, r.right - r.left, r.bottom - r.top, NULL, NULL, wc.hInstance, NULL);
    GetClientRect(w, &r); W = r.right; H = r.bottom;
    IDirect3D9 *d3d = create(D3D_SDK_VERSION); if (!d3d) { P("SUMMARY FAIL Direct3DCreate9\n"); return 1; }
    D3DPRESENT_PARAMETERS pp; ZeroMemory(&pp, sizeof pp); pp.Windowed = TRUE; pp.SwapEffect = D3DSWAPEFFECT_DISCARD; pp.BackBufferFormat = D3DFMT_X8R8G8B8;
    pp.BackBufferWidth = W; pp.BackBufferHeight = H; pp.hDeviceWindow = w; pp.PresentationInterval = D3DPRESENT_INTERVAL_IMMEDIATE;
    IDirect3DDevice9 *dev = NULL; HRESULT hr = IDirect3D9_CreateDevice(d3d, 0, D3DDEVTYPE_HAL, w, D3DCREATE_HARDWARE_VERTEXPROCESSING, &pp, &dev);
    if (!dev) { P("SUMMARY FAIL CreateDevice %08lx\n", hr); return 1; }
    /* 16 textures 64x64: texture t is a solid colour (t*16, 255-t*16, 128) */
    IDirect3DTexture9 *tex[16];
    for (int t = 0; t < 16; t++) {
        IDirect3DDevice9_CreateTexture(dev, 64, 64, 1, 0, D3DFMT_A8R8G8B8, D3DPOOL_MANAGED, &tex[t], NULL);
        D3DLOCKED_RECT lr; if (SUCCEEDED(IDirect3DTexture9_LockRect(tex[t], 0, &lr, NULL, 0))) {
            for (int y = 0; y < 64; y++) for (int x = 0; x < 64; x++) ((DWORD *)((BYTE *)lr.pBits + y * lr.Pitch))[x] = D3DCOLOR_ARGB(255, t * 16, 255 - t * 16, 128);
            IDirect3DTexture9_UnlockRect(tex[t], 0);
        }
    }
    /* one VB of <draws> quads (2 triangles each) on a grid; the last one covers the centre, opaque, texture 0 */
    IDirect3DVertexBuffer9 *vb = NULL; UINT vbn = (UINT)(draws + 1) * 6 * sizeof(struct vtx);
    IDirect3DDevice9_CreateVertexBuffer(dev, vbn, D3DUSAGE_WRITEONLY, D3DFVF_XYZRHW | D3DFVF_DIFFUSE | D3DFVF_TEX1, D3DPOOL_MANAGED, &vb, NULL);
    struct vtx *v; IDirect3DVertexBuffer9_Lock(vb, 0, 0, (void **)&v, 0);
    int cols = 50;
    for (int i = 0; i < draws; i++) {
        float x0 = (float)(i % cols) * W / cols, y0 = (float)((i / cols) % 40) * H / 40, x1 = x0 + W / cols * 2.0f, y1 = y0 + H / 40 * 2.0f;
        if (i == draws - 1) { x0 = W / 2 - 50.0f; y0 = H / 2 - 50.0f; x1 = x0 + 100; y1 = y0 + 100; }
        struct vtx q[6] = { { x0, y0, .5f, 1, 0xffffffff, 0, 0 }, { x1, y0, .5f, 1, 0xffffffff, 1, 0 }, { x0, y1, .5f, 1, 0xffffffff, 0, 1 },
                            { x1, y0, .5f, 1, 0xffffffff, 1, 0 }, { x1, y1, .5f, 1, 0xffffffff, 1, 1 }, { x0, y1, .5f, 1, 0xffffffff, 0, 1 } };
        CopyMemory(v + i * 6, q, sizeof q);
    }
    { float x1 = (float)W, y1 = (float)H; struct vtx q[6] = { { 0, 0, .5f, 1, 0x10ffffff, 0, 0 }, { x1, 0, .5f, 1, 0x10ffffff, 1, 0 }, { 0, y1, .5f, 1, 0x10ffffff, 0, 1 },
                            { x1, 0, .5f, 1, 0x10ffffff, 1, 0 }, { x1, y1, .5f, 1, 0x10ffffff, 1, 1 }, { 0, y1, .5f, 1, 0x10ffffff, 0, 1 } };
      CopyMemory(v + draws * 6, q, sizeof q); }   /* the full-screen fill quad (alpha 1/16) */
    IDirect3DVertexBuffer9_Unlock(vb);
    IDirect3DDevice9_SetRenderState(dev, D3DRS_ZENABLE, FALSE); IDirect3DDevice9_SetRenderState(dev, D3DRS_LIGHTING, FALSE); IDirect3DDevice9_SetRenderState(dev, D3DRS_CULLMODE, D3DCULL_NONE);
    IDirect3DDevice9_SetRenderState(dev, D3DRS_SRCBLEND, D3DBLEND_SRCALPHA); IDirect3DDevice9_SetRenderState(dev, D3DRS_DESTBLEND, D3DBLEND_INVSRCALPHA);
    IDirect3DDevice9_SetFVF(dev, D3DFVF_XYZRHW | D3DFVF_DIFFUSE | D3DFVF_TEX1); IDirect3DDevice9_SetStreamSource(dev, 0, vb, 0, sizeof(struct vtx));
    IDirect3DDevice9_SetTextureStageState(dev, 0, D3DTSS_COLOROP, D3DTOP_MODULATE);
    LARGE_INTEGER f, t0, t1; QueryPerformanceFrequency(&f); QueryPerformanceCounter(&t0);
    int frames = 0; MSG m; HRESULT phr = S_OK;
    do {
        while (PeekMessageA(&m, NULL, 0, 0, PM_REMOVE)) DispatchMessageA(&m);
        IDirect3DDevice9_Clear(dev, 0, NULL, D3DCLEAR_TARGET, D3DCOLOR_XRGB(0, 0, 64), 1.0f, 0);
        IDirect3DDevice9_BeginScene(dev);
        if (fill) { IDirect3DDevice9_SetRenderState(dev, D3DRS_ALPHABLENDENABLE, TRUE); IDirect3DDevice9_SetTextureStageState(dev, 0, D3DTSS_ALPHAOP, D3DTOP_SELECTARG2); }
        for (int i = 0; i < fill; i++) { IDirect3DDevice9_SetTexture(dev, 0, (IDirect3DBaseTexture9 *)tex[(i + frames) & 15]); IDirect3DDevice9_DrawPrimitive(dev, D3DPT_TRIANGLELIST, draws * 6, 2); }
        if (fill) IDirect3DDevice9_SetTextureStageState(dev, 0, D3DTSS_ALPHAOP, D3DTOP_MODULATE);
        for (int i = 0; i < draws; i++) {
            int last = i == draws - 1;
            IDirect3DDevice9_SetTexture(dev, 0, (IDirect3DBaseTexture9 *)tex[last ? 0 : (i * 7 + frames) & 15]);
            IDirect3DDevice9_SetRenderState(dev, D3DRS_ALPHABLENDENABLE, last ? FALSE : (i & 1));
            IDirect3DDevice9_DrawPrimitive(dev, D3DPT_TRIANGLELIST, i * 6, 2);
        }
        IDirect3DDevice9_EndScene(dev);
        if (FAILED(phr = IDirect3DDevice9_Present(dev, NULL, NULL, NULL, NULL))) break;
        frames++; QueryPerformanceCounter(&t1);
    } while (t1.QuadPart - t0.QuadPart < (LONGLONG)secs * f.QuadPart);
    double el = (double)(t1.QuadPart - t0.QuadPart) / f.QuadPart;
    /* centre pixel of the back buffer: texture 0, opaque -> (0, 255, 128) */
    DWORD px = 0; IDirect3DSurface9 *rt = NULL, *sys = NULL;
    IDirect3DDevice9_GetBackBuffer(dev, 0, 0, D3DBACKBUFFER_TYPE_MONO, &rt);
    IDirect3DDevice9_CreateOffscreenPlainSurface(dev, W, H, D3DFMT_X8R8G8B8, D3DPOOL_SYSTEMMEM, &sys, NULL);
    if (rt && sys && SUCCEEDED(IDirect3DDevice9_GetRenderTargetData(dev, rt, sys))) {
        D3DLOCKED_RECT lr; if (SUCCEEDED(IDirect3DSurface9_LockRect(sys, &lr, NULL, D3DLOCK_READONLY))) { px = ((DWORD *)((BYTE *)lr.pBits + H / 2 * lr.Pitch))[W / 2] & 0xffffff; IDirect3DSurface9_UnlockRect(sys); }
    }
    int fps10 = el > 0 ? (int)(frames * 10 / el) : 0;
    P("d3dheavy %dx%d draws/frame %d fill %d frames %d fps x10 %d present %08lx pixel %06lx\n", W, H, draws, fill, frames, fps10, phr, px);
    P("SUMMARY %s\n", SUCCEEDED(phr) && px == 0x00ff80 && frames > 0 ? "PASS" : "FAIL");
    return 0;
}
