/* Windows 11 comparison test: Direct3D 9 basics (what most older games use). CHECK <id> <PASS|FAIL> expect=.. actual=..  (same exe on Windows 11 and ntlayer). */
#define COBJMACROS
#include <windows.h>
#include <d3d9.h>
static int nfail, ntotal; static HANDLE outf = INVALID_HANDLE_VALUE;
static void P(const char *f, ...) { char b[500]; va_list a; va_start(a, f); int n = wvsprintfA(b, f, a); va_end(a); DWORD w; HANDLE e = GetStdHandle(STD_ERROR_HANDLE);
    if (e && e != INVALID_HANDLE_VALUE) WriteFile(e, b, n, &w, NULL); if (outf != INVALID_HANDLE_VALUE) { WriteFile(outf, b, n, &w, NULL); FlushFileBuffers(outf); } }
static void check(const char *id, long long expect, long long actual) { ntotal++; int ok = expect == actual; nfail += !ok; P("CHECK %s %s expect=%I64d actual=%I64d\n", id, ok ? "PASS" : "FAIL", expect, actual); }
static void check_true(const char *id, int cond, long long actual) { check(id, 1, cond ? 1 : 0); if (!cond) P("  note %s actual=%I64d\n", id, actual); }
static LRESULT CALLBACK WP(HWND h, UINT m, WPARAM w, LPARAM l) { return DefWindowProcA(h, m, w, l); }
typedef IDirect3D9 *(WINAPI *pD3DC)(UINT);
struct vtx { float x, y, z, rhw; DWORD color; };
int WINAPI WinMain(HINSTANCE hi, HINSTANCE hp, LPSTR cmd, int show)
{
    { char rp[MAX_PATH] = "d3d9_results.txt"; if (cmd && *cmd) { int i = 0; while (*cmd == ' ' || *cmd == '"') cmd++; while (*cmd && *cmd != '"' && i < MAX_PATH - 1) rp[i++] = *cmd++; rp[i] = 0; }
      outf = CreateFileA(rp, GENERIC_WRITE, FILE_SHARE_READ, NULL, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL); if (outf == INVALID_HANDLE_VALUE) outf = CreateFileA(rp, GENERIC_WRITE, 0, NULL, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL); P("# d3d9 start\n"); }
    HMODULE h9 = LoadLibraryA("d3d9.dll"); check_true("load.d3d9", h9 != NULL, 0); if (!h9) return 1; pD3DC create = (pD3DC)GetProcAddress(h9, "Direct3DCreate9");
    WNDCLASSA wc = { 0 }; wc.lpfnWndProc = WP; wc.hInstance = hi; wc.lpszClassName = "d9cls"; RegisterClassA(&wc);
    HWND w = CreateWindowExA(0, "d9cls", "d3d9", WS_OVERLAPPEDWINDOW | WS_VISIBLE, 0, 0, 320, 240, NULL, NULL, hi, NULL); MSG m; DWORD t0 = GetTickCount(); while (GetTickCount() - t0 < 200) { while (PeekMessageA(&m, NULL, 0, 0, PM_REMOVE)) DispatchMessageA(&m); Sleep(5); }
    IDirect3D9 *d3d = create(D3D_SDK_VERSION); check_true("d3d9.Direct3DCreate9", d3d != NULL, 0); if (!d3d) return 1;
    check_true("d3d9.GetAdapterCount", IDirect3D9_GetAdapterCount(d3d) >= 1, 0);
    D3DCAPS9 caps; HRESULT hr = IDirect3D9_GetDeviceCaps(d3d, 0, D3DDEVTYPE_HAL, &caps); check("d3d9.GetDeviceCaps", 0, hr); check_true("d3d9.caps.vs_version_ge_2", D3DSHADER_VERSION_MAJOR(caps.VertexShaderVersion) >= 2, caps.VertexShaderVersion); check_true("d3d9.caps.ps_version_ge_2", D3DSHADER_VERSION_MAJOR(caps.PixelShaderVersion) >= 2, caps.PixelShaderVersion);
    D3DDISPLAYMODE dm; hr = IDirect3D9_GetAdapterDisplayMode(d3d, 0, &dm); check("d3d9.GetAdapterDisplayMode", 0, hr);
    hr = IDirect3D9_CheckDeviceType(d3d, 0, D3DDEVTYPE_HAL, dm.Format, D3DFMT_X8R8G8B8, TRUE); check("d3d9.CheckDeviceType", 0, hr);
    D3DPRESENT_PARAMETERS pp; ZeroMemory(&pp, sizeof pp); pp.Windowed = TRUE; pp.SwapEffect = D3DSWAPEFFECT_DISCARD; pp.BackBufferFormat = D3DFMT_UNKNOWN; pp.hDeviceWindow = w; pp.EnableAutoDepthStencil = TRUE; pp.AutoDepthStencilFormat = D3DFMT_D16;
    IDirect3DDevice9 *dev = NULL; hr = IDirect3D9_CreateDevice(d3d, 0, D3DDEVTYPE_HAL, w, D3DCREATE_SOFTWARE_VERTEXPROCESSING, &pp, &dev); check("d3d9.CreateDevice", 0, hr); if (!dev) { P("SUMMARY total=%d fail=%d\n", ntotal, nfail); return 1; }
    hr = IDirect3DDevice9_Clear(dev, 0, NULL, D3DCLEAR_TARGET | D3DCLEAR_ZBUFFER, D3DCOLOR_XRGB(255, 0, 0), 1.0f, 0); check("d3d9.Clear", 0, hr);
    /* render target readback */
    IDirect3DSurface9 *rt = NULL, *sys = NULL; hr = IDirect3DDevice9_GetBackBuffer(dev, 0, 0, D3DBACKBUFFER_TYPE_MONO, &rt); check("d3d9.GetBackBuffer", 0, hr);
    D3DSURFACE_DESC sd; IDirect3DSurface9_GetDesc(rt, &sd); check_true("d3d9.backbuffer.size", sd.Width > 0 && sd.Height > 0, sd.Width);
    hr = IDirect3DDevice9_CreateOffscreenPlainSurface(dev, sd.Width, sd.Height, sd.Format, D3DPOOL_SYSTEMMEM, &sys, NULL); check("d3d9.CreateOffscreenPlainSurface", 0, hr);
    hr = IDirect3DDevice9_GetRenderTargetData(dev, rt, sys); check("d3d9.GetRenderTargetData", 0, hr); D3DLOCKED_RECT lr; hr = IDirect3DSurface9_LockRect(sys, &lr, NULL, D3DLOCK_READONLY); check("d3d9.LockRect", 0, hr);
    if (SUCCEEDED(hr)) { DWORD px = ((DWORD *)((BYTE *)lr.pBits + 20 * lr.Pitch))[20] & 0xFFFFFF; check("d3d9.clear.red.pixel", 0xFF0000, px); IDirect3DSurface9_UnlockRect(sys); }
    /* a draw with transformed vertices and the fixed-function pipeline */
    struct vtx tri[3] = { { -10, -10, 0.5f, 1, 0xFF00FF00 }, { 1000, -10, 0.5f, 1, 0xFF00FF00 }, { -10, 1000, 0.5f, 1, 0xFF00FF00 } };
    check("d3d9.BeginScene", 0, IDirect3DDevice9_BeginScene(dev)); IDirect3DDevice9_SetRenderState(dev, D3DRS_ZENABLE, FALSE); IDirect3DDevice9_SetRenderState(dev, D3DRS_LIGHTING, FALSE); IDirect3DDevice9_SetRenderState(dev, D3DRS_CULLMODE, D3DCULL_NONE);
    IDirect3DDevice9_SetFVF(dev, D3DFVF_XYZRHW | D3DFVF_DIFFUSE); hr = IDirect3DDevice9_DrawPrimitiveUP(dev, D3DPT_TRIANGLELIST, 1, tri, sizeof(struct vtx)); check("d3d9.DrawPrimitiveUP", 0, hr); check("d3d9.EndScene", 0, IDirect3DDevice9_EndScene(dev));
    hr = IDirect3DDevice9_GetRenderTargetData(dev, rt, sys); hr = IDirect3DSurface9_LockRect(sys, &lr, NULL, D3DLOCK_READONLY); if (SUCCEEDED(hr)) { DWORD px = ((DWORD *)((BYTE *)lr.pBits + 20 * lr.Pitch))[20] & 0xFFFFFF; check("d3d9.draw.green.pixel", 0x00FF00, px); IDirect3DSurface9_UnlockRect(sys); }
    hr = IDirect3DDevice9_Present(dev, NULL, NULL, NULL, NULL); check("d3d9.Present", 0, hr);
    /* texture + vertex buffer + vertex shader-less textured quad */
    IDirect3DTexture9 *tex = NULL; hr = IDirect3DDevice9_CreateTexture(dev, 8, 8, 1, 0, D3DFMT_A8R8G8B8, D3DPOOL_MANAGED, &tex, NULL); check("d3d9.CreateTexture", 0, hr);
    if (tex) { hr = IDirect3DTexture9_LockRect(tex, 0, &lr, NULL, 0); check("d3d9.Texture.LockRect", 0, hr); if (SUCCEEDED(hr)) { for (int y = 0; y < 8; y++) for (int x = 0; x < 8; x++) ((DWORD *)((BYTE *)lr.pBits + y * lr.Pitch))[x] = 0xFF0000FF; IDirect3DTexture9_UnlockRect(tex, 0); } }
    IDirect3DVertexBuffer9 *vb = NULL; hr = IDirect3DDevice9_CreateVertexBuffer(dev, 3 * sizeof(struct vtx), 0, D3DFVF_XYZRHW | D3DFVF_DIFFUSE, D3DPOOL_DEFAULT, &vb, NULL); check("d3d9.CreateVertexBuffer", 0, hr);
    /* shaders: pass-through pixel shader 2.0 compiled at run time is not available without d3dx; use asm token streams */
    static const DWORD ps20_red[] = { 0xFFFF0200, 0x05000051, 0xA00F0000, 0x3F800000, 0x00000000, 0x00000000, 0x00000000, 0x02000001, 0x800F0800, 0xA0E40000, 0x0000FFFF };   /* ps_2_0: def c0,1,0,0,0; mov oC0,c0 */
    IDirect3DPixelShader9 *ps = NULL; hr = IDirect3DDevice9_CreatePixelShader(dev, ps20_red, &ps); check("d3d9.CreatePixelShader", 0, hr);
    if (ps) { IDirect3DDevice9_BeginScene(dev); IDirect3DDevice9_SetPixelShader(dev, ps); IDirect3DDevice9_Clear(dev, 0, NULL, D3DCLEAR_TARGET, D3DCOLOR_XRGB(0, 0, 0), 1.0f, 0); IDirect3DDevice9_DrawPrimitiveUP(dev, D3DPT_TRIANGLELIST, 1, tri, sizeof(struct vtx)); IDirect3DDevice9_EndScene(dev);
        IDirect3DDevice9_GetRenderTargetData(dev, rt, sys); if (SUCCEEDED(IDirect3DSurface9_LockRect(sys, &lr, NULL, D3DLOCK_READONLY))) { DWORD px = ((DWORD *)((BYTE *)lr.pBits + 20 * lr.Pitch))[20] & 0xFFFFFF; check("d3d9.pixelshader.red.pixel", 0xFF0000, px); IDirect3DSurface9_UnlockRect(sys); } }
    P("SUMMARY total=%d fail=%d\n", ntotal, nfail); if (outf != INVALID_HANDLE_VALUE) CloseHandle(outf); return nfail != 0;
}
