/* Synthetic heavy D3D11 scene (GPU bridge throughput, modern-client shape): every frame clears and issues <draws> textured quads; per draw
   it maps a dynamic constant buffer with WRITE_DISCARD (offset + tint), binds one of 16 SRVs and toggles a blend state, then presents
   with a flip-discard swapchain at sync interval 0. Under DXVK that is a fresh constant-buffer slice + descriptor update per draw, like a
   D3D11 game's material loop. Runs <secs> seconds, prints frames/fps and checks the final frame's centre pixel through a staging copy.
   usage: d3d11heavy.exe [outfile [draws [secs [WxH]]]] (default C:\d3d11heavy.txt 2000 10 1920x1080). Ours. */
#define COBJMACROS
#define INITGUID
#include <windows.h>
#include <d3d11.h>
#include <dxgi.h>
#include <stdlib.h>
static HANDLE outf = INVALID_HANDLE_VALUE;
static void P(const char *f, ...) { char b[500]; va_list a; va_start(a, f); int n = wvsprintfA(b, f, a); va_end(a); DWORD w; HANDLE e = GetStdHandle(STD_ERROR_HANDLE);
    if (e && e != INVALID_HANDLE_VALUE) WriteFile(e, b, n, &w, NULL); if (outf != INVALID_HANDLE_VALUE) { WriteFile(outf, b, n, &w, NULL); FlushFileBuffers(outf); } }
static LRESULT CALLBACK WP(HWND h, UINT m, WPARAM w, LPARAM l) { return DefWindowProcA(h, m, w, l); }
static int arg(char **p, char *d, int n) { int i = 0; while (**p == ' ') (*p)++; while (**p && **p != ' ' && i < n - 1) d[i++] = *(*p)++; d[i] = 0; return i; }
typedef HRESULT (WINAPI *pD3DCompile)(const void *, SIZE_T, const char *, const void *, void *, const char *, const char *, UINT, UINT, ID3DBlob **, ID3DBlob **);
static const char vs_src[] =
    "cbuffer C : register(b0) { float4 ofs; float4 tint; };\n"
    "struct O { float4 p : SV_Position; float2 t : TEXCOORD0; float4 c : COLOR0; };\n"
    "O main(uint id : SV_VertexID) { float2 q[6] = { float2(0,0), float2(1,0), float2(0,1), float2(1,0), float2(1,1), float2(0,1) };\n"
    "  O o; float2 u = q[id]; o.p = float4(ofs.xy + u * ofs.zw, 0.5, 1); o.t = u; o.c = tint; return o; }\n";
static const char ps_src[] =
    "Texture2D T : register(t0); SamplerState S : register(s0);\n"
    "float4 main(float4 p : SV_Position, float2 t : TEXCOORD0, float4 c : COLOR0) : SV_Target { return T.Sample(S, t) * c; }\n";
struct cb { float ofs[4], tint[4]; };
int main(void)
{
    char *cl = GetCommandLineA(), a[MAX_PATH], rp[MAX_PATH] = "C:\\d3d11heavy.txt";
    if (*cl == '"') { cl++; while (*cl && *cl != '"') cl++; if (*cl) cl++; } else while (*cl && *cl != ' ') cl++;
    int draws = 2000, secs = 10, W = 1920, H = 1080;
    if (arg(&cl, a, sizeof a)) lstrcpyA(rp, a);
    if (arg(&cl, a, sizeof a)) draws = atoi(a);
    if (arg(&cl, a, sizeof a)) secs = atoi(a);
    if (arg(&cl, a, sizeof a)) { W = atoi(a); char *x = a; while (*x && *x != 'x') x++; if (*x) H = atoi(x + 1); }
    outf = CreateFileA(rp, GENERIC_WRITE, FILE_SHARE_READ, NULL, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
    HMODULE hc = LoadLibraryA("d3dcompiler_47.dll"); pD3DCompile comp = hc ? (pD3DCompile)GetProcAddress(hc, "D3DCompile") : NULL;
    if (!comp) { P("SUMMARY FAIL no d3dcompiler_47\n"); return 1; }
    WNDCLASSA wc = { 0 }; wc.lpfnWndProc = WP; wc.hInstance = GetModuleHandleA(NULL); wc.lpszClassName = "heavy11"; RegisterClassA(&wc);
    RECT r = { 0, 0, W, H }; AdjustWindowRect(&r, WS_OVERLAPPEDWINDOW, FALSE);
    HWND w = CreateWindowExA(0, "heavy11", "d3d11heavy", WS_OVERLAPPEDWINDOW | WS_VISIBLE, 0, 0, r.right - r.left, r.bottom - r.top, NULL, NULL, wc.hInstance, NULL);
    GetClientRect(w, &r); W = r.right; H = r.bottom;
    DXGI_SWAP_CHAIN_DESC sd; ZeroMemory(&sd, sizeof sd);
    sd.BufferDesc.Width = W; sd.BufferDesc.Height = H; sd.BufferDesc.Format = DXGI_FORMAT_B8G8R8A8_UNORM; sd.SampleDesc.Count = 1;
    sd.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT; sd.BufferCount = 2; sd.OutputWindow = w; sd.Windowed = TRUE; sd.SwapEffect = 4; /* FLIP_DISCARD */
    IDXGISwapChain *sc = NULL; ID3D11Device *dev = NULL; ID3D11DeviceContext *ctx = NULL; D3D_FEATURE_LEVEL fl = D3D_FEATURE_LEVEL_11_0;
    HRESULT hr = D3D11CreateDeviceAndSwapChain(NULL, D3D_DRIVER_TYPE_HARDWARE, NULL, 0, &fl, 1, D3D11_SDK_VERSION, &sd, &sc, &dev, NULL, &ctx);
    if (FAILED(hr)) { P("SUMMARY FAIL CreateDeviceAndSwapChain %08lx\n", hr); return 1; }
    ID3DBlob *vb = NULL, *pb = NULL, *err = NULL;
    if (FAILED(comp(vs_src, sizeof vs_src - 1, "vs", NULL, NULL, "main", "vs_5_0", 0, 0, &vb, &err)) ||
        FAILED(comp(ps_src, sizeof ps_src - 1, "ps", NULL, NULL, "main", "ps_5_0", 0, 0, &pb, &err))) { P("SUMMARY FAIL compile %s\n", err ? (char *)ID3D10Blob_GetBufferPointer(err) : "?"); return 1; }
    ID3D11VertexShader *vs; ID3D11PixelShader *ps;
    ID3D11Device_CreateVertexShader(dev, ID3D10Blob_GetBufferPointer(vb), ID3D10Blob_GetBufferSize(vb), NULL, &vs);
    ID3D11Device_CreatePixelShader(dev, ID3D10Blob_GetBufferPointer(pb), ID3D10Blob_GetBufferSize(pb), NULL, &ps);
    /* 16 textures 64x64: texture t is a solid colour (t*16, 255-t*16, 128) */
    ID3D11ShaderResourceView *srv[16]; static DWORD px[64 * 64];
    for (int t = 0; t < 16; t++) {
        for (int i = 0; i < 64 * 64; i++) px[i] = 0xff000000u | (t * 16) << 16 | (255 - t * 16) << 8 | 128;   /* BGRA in memory */
        D3D11_TEXTURE2D_DESC td = { 64, 64, 1, 1, DXGI_FORMAT_B8G8R8A8_UNORM, { 1, 0 }, D3D11_USAGE_IMMUTABLE, D3D11_BIND_SHADER_RESOURCE, 0, 0 };
        D3D11_SUBRESOURCE_DATA id = { px, 64 * 4, 0 }; ID3D11Texture2D *tx;
        ID3D11Device_CreateTexture2D(dev, &td, &id, &tx); ID3D11Device_CreateShaderResourceView(dev, (ID3D11Resource *)tx, NULL, &srv[t]);
    }
    D3D11_BUFFER_DESC bd = { sizeof(struct cb), D3D11_USAGE_DYNAMIC, D3D11_BIND_CONSTANT_BUFFER, D3D11_CPU_ACCESS_WRITE, 0, 0 };
    ID3D11Buffer *cbuf; ID3D11Device_CreateBuffer(dev, &bd, NULL, &cbuf);
    D3D11_SAMPLER_DESC smp; ZeroMemory(&smp, sizeof smp); smp.Filter = D3D11_FILTER_MIN_MAG_MIP_POINT; smp.AddressU = smp.AddressV = smp.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
    smp.MaxLOD = D3D11_FLOAT32_MAX; ID3D11SamplerState *ss; ID3D11Device_CreateSamplerState(dev, &smp, &ss);
    D3D11_BLEND_DESC bl; ZeroMemory(&bl, sizeof bl); ID3D11BlendState *bs[2];
    bl.RenderTarget[0].RenderTargetWriteMask = 0xf; ID3D11Device_CreateBlendState(dev, &bl, &bs[0]);
    bl.RenderTarget[0].BlendEnable = TRUE; bl.RenderTarget[0].SrcBlend = D3D11_BLEND_SRC_ALPHA; bl.RenderTarget[0].DestBlend = D3D11_BLEND_INV_SRC_ALPHA; bl.RenderTarget[0].BlendOp = D3D11_BLEND_OP_ADD;
    bl.RenderTarget[0].SrcBlendAlpha = D3D11_BLEND_ONE; bl.RenderTarget[0].DestBlendAlpha = D3D11_BLEND_ZERO; bl.RenderTarget[0].BlendOpAlpha = D3D11_BLEND_OP_ADD;
    ID3D11Device_CreateBlendState(dev, &bl, &bs[1]);
    D3D11_RASTERIZER_DESC rd; ZeroMemory(&rd, sizeof rd); rd.FillMode = D3D11_FILL_SOLID; rd.CullMode = D3D11_CULL_NONE; rd.DepthClipEnable = TRUE;
    ID3D11RasterizerState *rs; ID3D11Device_CreateRasterizerState(dev, &rd, &rs);
    ID3D11Texture2D *bbt = NULL; ID3D11RenderTargetView *rtv = NULL;
    IDXGISwapChain_GetBuffer(sc, 0, &IID_ID3D11Texture2D, (void **)&bbt); ID3D11Device_CreateRenderTargetView(dev, (ID3D11Resource *)bbt, NULL, &rtv);
    D3D11_VIEWPORT vp = { 0, 0, (float)W, (float)H, 0, 1 };
    LARGE_INTEGER f, t0, t1; QueryPerformanceFrequency(&f); QueryPerformanceCounter(&t0);
    int frames = 0, cols = 50; MSG m; HRESULT phr = S_OK; const float clr[4] = { 0, 0, 0.25f, 1 };
    do {
        while (PeekMessageA(&m, NULL, 0, 0, PM_REMOVE)) DispatchMessageA(&m);
        ID3D11DeviceContext_OMSetRenderTargets(ctx, 1, &rtv, NULL); ID3D11DeviceContext_RSSetViewports(ctx, 1, &vp); ID3D11DeviceContext_RSSetState(ctx, rs);
        ID3D11DeviceContext_ClearRenderTargetView(ctx, rtv, clr);
        ID3D11DeviceContext_IASetPrimitiveTopology(ctx, D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST); ID3D11DeviceContext_IASetInputLayout(ctx, NULL);
        ID3D11DeviceContext_VSSetShader(ctx, vs, NULL, 0); ID3D11DeviceContext_PSSetShader(ctx, ps, NULL, 0);
        ID3D11DeviceContext_PSSetSamplers(ctx, 0, 1, &ss); ID3D11DeviceContext_VSSetConstantBuffers(ctx, 0, 1, &cbuf);
        for (int i = 0; i < draws; i++) {
            int last = i == draws - 1;
            float x0 = (float)(i % cols) / cols * 2 - 1, y0 = (float)((i / cols) % 40) / 40 * 2 - 1, sx = 4.0f / cols, sy = 4.0f / 40;
            if (last) { sx = 100.0f * 2 / W; sy = 100.0f * 2 / H; x0 = -sx / 2; y0 = -sy / 2; }
            D3D11_MAPPED_SUBRESOURCE ms;
            if (SUCCEEDED(ID3D11DeviceContext_Map(ctx, (ID3D11Resource *)cbuf, 0, D3D11_MAP_WRITE_DISCARD, 0, &ms))) {
                struct cb *c = ms.pData; c->ofs[0] = x0; c->ofs[1] = y0; c->ofs[2] = sx; c->ofs[3] = sy;
                c->tint[0] = c->tint[1] = c->tint[2] = 1; c->tint[3] = last ? 1 : 0.5f; ID3D11DeviceContext_Unmap(ctx, (ID3D11Resource *)cbuf, 0);
            }
            ID3D11DeviceContext_PSSetShaderResources(ctx, 0, 1, &srv[last ? 0 : (i * 7 + frames) & 15]);
            ID3D11DeviceContext_OMSetBlendState(ctx, bs[last ? 0 : i & 1], NULL, 0xffffffff);
            ID3D11DeviceContext_Draw(ctx, 6, 0);
        }
        if (FAILED(phr = IDXGISwapChain_Present(sc, 0, 0))) break;
        frames++; QueryPerformanceCounter(&t1);
    } while (t1.QuadPart - t0.QuadPart < (LONGLONG)secs * f.QuadPart);
    double el = (double)(t1.QuadPart - t0.QuadPart) / f.QuadPart;
    /* centre pixel of the current back buffer is the last frame only for a copy made before Present: redraw one frame's centre quad and read it */
    DWORD pix = 0; ID3D11Texture2D *st = NULL;
    D3D11_TEXTURE2D_DESC sdsc; ID3D11Texture2D_GetDesc(bbt, &sdsc); sdsc.Usage = D3D11_USAGE_STAGING; sdsc.BindFlags = 0; sdsc.CPUAccessFlags = D3D11_CPU_ACCESS_READ; sdsc.MiscFlags = 0;
    ID3D11Device_CreateTexture2D(dev, &sdsc, NULL, &st);
    ID3D11DeviceContext_OMSetRenderTargets(ctx, 1, &rtv, NULL); ID3D11DeviceContext_ClearRenderTargetView(ctx, rtv, clr);
    { D3D11_MAPPED_SUBRESOURCE ms; float sx = 100.0f * 2 / W, sy = 100.0f * 2 / H;
      if (SUCCEEDED(ID3D11DeviceContext_Map(ctx, (ID3D11Resource *)cbuf, 0, D3D11_MAP_WRITE_DISCARD, 0, &ms))) { struct cb *c = ms.pData;
          c->ofs[0] = -sx / 2; c->ofs[1] = -sy / 2; c->ofs[2] = sx; c->ofs[3] = sy; c->tint[0] = c->tint[1] = c->tint[2] = c->tint[3] = 1; ID3D11DeviceContext_Unmap(ctx, (ID3D11Resource *)cbuf, 0); }
      ID3D11DeviceContext_PSSetShaderResources(ctx, 0, 1, &srv[0]); ID3D11DeviceContext_OMSetBlendState(ctx, bs[0], NULL, 0xffffffff); ID3D11DeviceContext_Draw(ctx, 6, 0); }
    if (st) { ID3D11DeviceContext_CopyResource(ctx, (ID3D11Resource *)st, (ID3D11Resource *)bbt);
        D3D11_MAPPED_SUBRESOURCE ms; if (SUCCEEDED(ID3D11DeviceContext_Map(ctx, (ID3D11Resource *)st, 0, D3D11_MAP_READ, 0, &ms))) {
            pix = ((DWORD *)((BYTE *)ms.pData + H / 2 * ms.RowPitch))[W / 2] & 0xffffff; ID3D11DeviceContext_Unmap(ctx, (ID3D11Resource *)st, 0); } }
    int fps10 = el > 0 ? (int)(frames * 10 / el) : 0;
    P("d3d11heavy %dx%d draws/frame %d frames %d fps x10 %d present %08lx pixel %06lx\n", W, H, draws, frames, fps10, phr, pix);
    P("SUMMARY %s\n", SUCCEEDED(phr) && pix == 0x00ff80 && frames > 0 ? "PASS" : "FAIL");
    return 0;
}
