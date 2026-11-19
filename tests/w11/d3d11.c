/* Windows 11 comparison test: Direct3D 11 basics. CHECK <id> <PASS|FAIL> expect=.. actual=..  (same exe on Windows 11 and ntlayer).
   Device creation on the default adapter (Windows 11 VM: Basic Render Driver), feature level, a 64x64 render target cleared to a known colour and read back through
   a staging texture, a draw with a trivial shader pair, DXGI adapter enumeration. Window-less. */
#include <windows.h>
#include <initguid.h>
#include <d3d11.h>
#include <dxgi.h>
#include <d3dcompiler.h>
static int nfail, ntotal; static HANDLE outf = INVALID_HANDLE_VALUE;
static void P(const char *f, ...) { char b[500]; va_list a; va_start(a, f); int n = wvsprintfA(b, f, a); va_end(a); DWORD w; HANDLE e = GetStdHandle(STD_ERROR_HANDLE);
    if (e && e != INVALID_HANDLE_VALUE) WriteFile(e, b, n, &w, NULL); if (outf != INVALID_HANDLE_VALUE) { WriteFile(outf, b, n, &w, NULL); FlushFileBuffers(outf); } }
static void check(const char *id, long long expect, long long actual) { ntotal++; int ok = expect == actual; nfail += !ok; P("CHECK %s %s expect=%I64d actual=%I64d\n", id, ok ? "PASS" : "FAIL", expect, actual); }
static void check_true(const char *id, int cond, long long actual) { check(id, 1, cond ? 1 : 0); if (!cond) P("  note %s actual=%I64d\n", id, actual); }
typedef HRESULT (WINAPI *pCreateDXGIFactory)(REFIID, void **);
typedef HRESULT (WINAPI *pD3D11CreateDevice)(IDXGIAdapter *, D3D_DRIVER_TYPE, HMODULE, UINT, const D3D_FEATURE_LEVEL *, UINT, UINT, ID3D11Device **, D3D_FEATURE_LEVEL *, ID3D11DeviceContext **);
typedef HRESULT (WINAPI *pD3DCompile)(LPCVOID, SIZE_T, LPCSTR, const D3D_SHADER_MACRO *, ID3DInclude *, LPCSTR, LPCSTR, UINT, UINT, ID3DBlob **, ID3DBlob **);
static const char *vs_src = "float4 main(uint id : SV_VertexID) : SV_Position { float2 p = float2((id << 1) & 2, id & 2); return float4(p * float2(2, -2) + float2(-1, 1), 0, 1); }";
static const char *ps_src = "float4 main() : SV_Target { return float4(0, 1, 0, 1); }";
int WINAPI WinMain(HINSTANCE hi, HINSTANCE hp, LPSTR cmd, int show)
{
    { char rp[MAX_PATH] = "d3d11_results.txt"; if (cmd && *cmd) { int i = 0; while (*cmd == ' ' || *cmd == '"') cmd++; while (*cmd && *cmd != '"' && i < MAX_PATH - 1) rp[i++] = *cmd++; rp[i] = 0; }
      outf = CreateFileA(rp, GENERIC_WRITE, FILE_SHARE_READ, NULL, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL); if (outf == INVALID_HANDLE_VALUE) outf = CreateFileA(rp, GENERIC_WRITE, 0, NULL, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL); P("# d3d11 start\n"); }
    HMODULE hdx = LoadLibraryA("dxgi.dll"), hd3 = LoadLibraryA("d3d11.dll"), hcc = LoadLibraryA("d3dcompiler_47.dll"); check_true("load.dxgi", hdx != NULL, 0); check_true("load.d3d11", hd3 != NULL, 0); check_true("load.d3dcompiler_47", hcc != NULL, 0);
    if (!hdx || !hd3) { P("SUMMARY total=%d fail=%d\n", ntotal, nfail); return 1; }
    pCreateDXGIFactory CreateDXGIFactory = (pCreateDXGIFactory)GetProcAddress(hdx, "CreateDXGIFactory"); pD3D11CreateDevice D3D11CreateDevice = (pD3D11CreateDevice)GetProcAddress(hd3, "D3D11CreateDevice"); pD3DCompile D3DCompile = hcc ? (pD3DCompile)GetProcAddress(hcc, "D3DCompile") : NULL;
    /* DXGI */
    IDXGIFactory *fac = NULL; HRESULT hr = CreateDXGIFactory(&IID_IDXGIFactory, (void **)&fac); check("dxgi.CreateFactory", 0, hr);
    if (fac) { IDXGIAdapter *ad = NULL; hr = fac->lpVtbl->EnumAdapters(fac, 0, &ad); check("dxgi.EnumAdapters.0", 0, hr); if (ad) { DXGI_ADAPTER_DESC d; hr = ad->lpVtbl->GetDesc(ad, &d); check("dxgi.GetDesc", 0, hr); check_true("dxgi.adapter.name_nonempty", d.Description[0] != 0, 0); ad->lpVtbl->Release(ad); }
        IDXGIAdapter *ad2 = NULL; hr = fac->lpVtbl->EnumAdapters(fac, 99, &ad2); check("dxgi.EnumAdapters.out_of_range", (long long)(int)DXGI_ERROR_NOT_FOUND, (long long)(int)hr); fac->lpVtbl->Release(fac); }
    /* device */
    ID3D11Device *dev = NULL; ID3D11DeviceContext *ctx = NULL; D3D_FEATURE_LEVEL fl = 0; static const D3D_FEATURE_LEVEL want[] = { D3D_FEATURE_LEVEL_11_0, D3D_FEATURE_LEVEL_10_1, D3D_FEATURE_LEVEL_10_0 };
    hr = D3D11CreateDevice(NULL, D3D_DRIVER_TYPE_HARDWARE, NULL, 0, want, 3, D3D11_SDK_VERSION, &dev, &fl, &ctx); check("d3d11.CreateDevice.hardware", 0, hr);
    if (FAILED(hr)) { hr = D3D11CreateDevice(NULL, D3D_DRIVER_TYPE_WARP, NULL, 0, want, 3, D3D11_SDK_VERSION, &dev, &fl, &ctx); check("d3d11.CreateDevice.warp", 0, hr); }
    if (!dev) { P("SUMMARY total=%d fail=%d\n", ntotal, nfail); return 1; }
    check_true("d3d11.featurelevel_ge_10_0", fl >= D3D_FEATURE_LEVEL_10_0, fl);
    /* render target */
    D3D11_TEXTURE2D_DESC td = { 64, 64, 1, 1, DXGI_FORMAT_B8G8R8A8_UNORM, { 1, 0 }, D3D11_USAGE_DEFAULT, D3D11_BIND_RENDER_TARGET, 0, 0 }; ID3D11Texture2D *rt = NULL;
    hr = dev->lpVtbl->CreateTexture2D(dev, &td, NULL, &rt); check("d3d11.CreateTexture2D.rt", 0, hr); ID3D11RenderTargetView *rtv = NULL; hr = dev->lpVtbl->CreateRenderTargetView(dev, (ID3D11Resource *)rt, NULL, &rtv); check("d3d11.CreateRTV", 0, hr);
    float clr[4] = { 1.0f, 0.0f, 0.0f, 1.0f }; ctx->lpVtbl->ClearRenderTargetView(ctx, rtv, clr);
    td.Usage = D3D11_USAGE_STAGING; td.BindFlags = 0; td.CPUAccessFlags = D3D11_CPU_ACCESS_READ; ID3D11Texture2D *st = NULL; hr = dev->lpVtbl->CreateTexture2D(dev, &td, NULL, &st); check("d3d11.CreateTexture2D.staging", 0, hr);
    ctx->lpVtbl->CopyResource(ctx, (ID3D11Resource *)st, (ID3D11Resource *)rt); D3D11_MAPPED_SUBRESOURCE ms; hr = ctx->lpVtbl->Map(ctx, (ID3D11Resource *)st, 0, D3D11_MAP_READ, 0, &ms); check("d3d11.Map.staging", 0, hr);
    if (SUCCEEDED(hr)) { UINT px = ((UINT *)ms.pData)[5 * (ms.RowPitch / 4) + 5]; check("d3d11.clear.red.pixel", 0xFFFF0000, px); ctx->lpVtbl->Unmap(ctx, (ID3D11Resource *)st, 0); }
    /* a draw */
    ID3DBlob *vsb = NULL, *psb = NULL, *err = NULL; hr = D3DCompile(vs_src, lstrlenA(vs_src), NULL, NULL, NULL, "main", "vs_4_0", 0, 0, &vsb, &err); check("d3dcompile.vs", 0, hr);
    hr = D3DCompile(ps_src, lstrlenA(ps_src), NULL, NULL, NULL, "main", "ps_4_0", 0, 0, &psb, &err); check("d3dcompile.ps", 0, hr);
    if (vsb && psb) { ID3D11VertexShader *vs = NULL; ID3D11PixelShader *ps = NULL; hr = dev->lpVtbl->CreateVertexShader(dev, vsb->lpVtbl->GetBufferPointer(vsb), vsb->lpVtbl->GetBufferSize(vsb), NULL, &vs); check("d3d11.CreateVertexShader", 0, hr);
        hr = dev->lpVtbl->CreatePixelShader(dev, psb->lpVtbl->GetBufferPointer(psb), psb->lpVtbl->GetBufferSize(psb), NULL, &ps); check("d3d11.CreatePixelShader", 0, hr);
        D3D11_VIEWPORT vp = { 0, 0, 64, 64, 0, 1 }; ctx->lpVtbl->OMSetRenderTargets(ctx, 1, &rtv, NULL); ctx->lpVtbl->RSSetViewports(ctx, 1, &vp); ctx->lpVtbl->VSSetShader(ctx, vs, NULL, 0); ctx->lpVtbl->PSSetShader(ctx, ps, NULL, 0);
        ctx->lpVtbl->IASetPrimitiveTopology(ctx, D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST); ctx->lpVtbl->Draw(ctx, 3, 0); ctx->lpVtbl->CopyResource(ctx, (ID3D11Resource *)st, (ID3D11Resource *)rt);
        hr = ctx->lpVtbl->Map(ctx, (ID3D11Resource *)st, 0, D3D11_MAP_READ, 0, &ms); check("d3d11.Map.after_draw", 0, hr);
        if (SUCCEEDED(hr)) { UINT px = ((UINT *)ms.pData)[5 * (ms.RowPitch / 4) + 5]; check("d3d11.draw.green.pixel", 0xFF00FF00, px); ctx->lpVtbl->Unmap(ctx, (ID3D11Resource *)st, 0); } }
    P("SUMMARY total=%d fail=%d\n", ntotal, nfail); if (outf != INVALID_HANDLE_VALUE) CloseHandle(outf); return nfail != 0;
}
