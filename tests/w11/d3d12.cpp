/* Windows 11 comparison test: Direct3D 12 basics. CHECK <id> <PASS|FAIL> expect=.. actual=..  (same exe on Windows 11 and ntlayer).
   Device on the default adapter, direct queue + fence, a 64x64 render target cleared and read back through a readback buffer, a draw with a
   trivial shader pair, then a window with a flip-discard swapchain: 8 presented frames, the last one read back from its back buffer.
   usage: d3d12.exe [outfile]  (default d3d12_results.txt) */
#include <windows.h>
#include <initguid.h>
#include <d3d12.h>
#include <dxgi1_4.h>
#include <d3dcompiler.h>
static int nfail, ntotal; static HANDLE outf = INVALID_HANDLE_VALUE;
static void P(const char *f, ...) { char b[500]; va_list a; va_start(a, f); int n = wvsprintfA(b, f, a); va_end(a); DWORD w; HANDLE e = GetStdHandle(STD_ERROR_HANDLE);
    if (e && e != INVALID_HANDLE_VALUE) WriteFile(e, b, n, &w, NULL); if (outf != INVALID_HANDLE_VALUE) { WriteFile(outf, b, n, &w, NULL); FlushFileBuffers(outf); } }
static void check(const char *id, long long expect, long long actual) { ntotal++; int ok = expect == actual; nfail += !ok; P("CHECK %s %s expect=%I64d actual=%I64d\n", id, ok ? "PASS" : "FAIL", expect, actual); }
static int done() { P("SUMMARY total=%d fail=%d\n", ntotal, nfail); return nfail != 0; }
#define HR(id, x) do { HRESULT h_ = (x); check(id, 0, (int)h_); if (FAILED(h_)) return done(); } while (0)
#define SYM(dll, name) decltype(&name) p##name = (decltype(&name))(void *)GetProcAddress(dll, #name); check("sym." #name, 1, p##name != NULL); if (!p##name) return done()
static const char *hlsl = "float4 vs(uint id : SV_VertexID) : SV_Position { float2 p = float2((id << 1) & 2, id & 2); return float4(p * float2(2, -2) + float2(-1, 1), 0, 1); }\n"
                          "float4 ps() : SV_Target { return float4(0, 1, 0, 1); }";
static ID3D12Device *dev; static ID3D12CommandQueue *q; static ID3D12CommandAllocator *ca; static ID3D12GraphicsCommandList *cl;
static ID3D12Fence *fence; static UINT64 fv; static HANDLE ev; static ID3D12Resource *rb; static D3D12_PLACED_SUBRESOURCE_FOOTPRINT fp;
static bool submit() { if (FAILED(cl->Close())) return false; ID3D12CommandList *l = cl; q->ExecuteCommandLists(1, &l); q->Signal(fence, ++fv);
    if (fence->GetCompletedValue() < fv) { fence->SetEventOnCompletion(fv, ev); if (WaitForSingleObject(ev, 10000) != WAIT_OBJECT_0) return false; } return true; }
static bool reset() { return SUCCEEDED(ca->Reset()) && SUCCEEDED(cl->Reset(ca, NULL)); }
static void barrier(ID3D12Resource *r, D3D12_RESOURCE_STATES a, D3D12_RESOURCE_STATES b) { D3D12_RESOURCE_BARRIER x = {}; x.Transition.pResource = r;
    x.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES; x.Transition.StateBefore = a; x.Transition.StateAfter = b; cl->ResourceBarrier(1, &x); }
/* copy a 64x64 texture in state `st` into the readback buffer, submit, return pixel (5,5) */
static UINT readpx(ID3D12Resource *tex, D3D12_RESOURCE_STATES st) {
    barrier(tex, st, D3D12_RESOURCE_STATE_COPY_SOURCE);
    D3D12_TEXTURE_COPY_LOCATION d = {}, s = {}; d.pResource = rb; d.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT; d.PlacedFootprint = fp;
    s.pResource = tex; s.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX; cl->CopyTextureRegion(&d, 0, 0, 0, &s, NULL);
    barrier(tex, D3D12_RESOURCE_STATE_COPY_SOURCE, st);
    if (!submit()) return 1;
    UINT *p = NULL, v = 2; if (SUCCEEDED(rb->Map(0, NULL, (void **)&p))) { v = p[5 * (fp.Footprint.RowPitch / 4) + 5]; rb->Unmap(0, NULL); }
    reset(); return v;
}
int WINAPI WinMain(HINSTANCE hi, HINSTANCE, LPSTR cmd, int)
{
    { char rp[MAX_PATH] = "d3d12_results.txt"; if (cmd && *cmd) { int i = 0; while (*cmd == ' ' || *cmd == '"') cmd++; while (*cmd && *cmd != '"' && i < MAX_PATH - 1) rp[i++] = *cmd++; rp[i] = 0; }
      outf = CreateFileA(rp, GENERIC_WRITE, FILE_SHARE_READ, NULL, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL); P("# d3d12 start\n"); }
    HMODULE hdx = LoadLibraryA("dxgi.dll"), h12 = LoadLibraryA("d3d12.dll"), hcc = LoadLibraryA("d3dcompiler_47.dll");
    check("load.dxgi", 1, hdx != NULL); check("load.d3d12", 1, h12 != NULL); check("load.d3dcompiler_47", 1, hcc != NULL); if (!hdx || !h12 || !hcc) return done();
    SYM(hdx, CreateDXGIFactory1); SYM(h12, D3D12CreateDevice); SYM(h12, D3D12SerializeRootSignature); SYM(hcc, D3DCompile);
    IDXGIFactory4 *fac = NULL; HR("dxgi.CreateFactory", pCreateDXGIFactory1(IID_IDXGIFactory4, (void **)&fac));
    HR("d3d12.CreateDevice", pD3D12CreateDevice(NULL, D3D_FEATURE_LEVEL_11_0, IID_ID3D12Device, (void **)&dev));
    { D3D_FEATURE_LEVEL want[] = { D3D_FEATURE_LEVEL_11_0, D3D_FEATURE_LEVEL_11_1, D3D_FEATURE_LEVEL_12_0, D3D_FEATURE_LEVEL_12_1, (D3D_FEATURE_LEVEL)0xc200 };
      D3D12_FEATURE_DATA_FEATURE_LEVELS f = { 5, want, D3D_FEATURE_LEVEL_11_0 }; HR("d3d12.feature_levels", dev->CheckFeatureSupport(D3D12_FEATURE_FEATURE_LEVELS, &f, sizeof f));
      P("# max feature level 0x%x\n", (int)f.MaxSupportedFeatureLevel); }
    D3D12_COMMAND_QUEUE_DESC qd = {}; HR("d3d12.CreateCommandQueue", dev->CreateCommandQueue(&qd, IID_ID3D12CommandQueue, (void **)&q));
    HR("d3d12.CreateCommandAllocator", dev->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_ID3D12CommandAllocator, (void **)&ca));
    HR("d3d12.CreateCommandList", dev->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, ca, NULL, IID_ID3D12GraphicsCommandList, (void **)&cl));
    HR("d3d12.CreateFence", dev->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_ID3D12Fence, (void **)&fence)); ev = CreateEventA(NULL, FALSE, FALSE, NULL);
    D3D12_HEAP_PROPERTIES hdef = {}, hrb = {}; hdef.Type = D3D12_HEAP_TYPE_DEFAULT; hrb.Type = D3D12_HEAP_TYPE_READBACK;
    D3D12_RESOURCE_DESC td = {}; td.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D; td.Width = 64; td.Height = 64; td.DepthOrArraySize = 1; td.MipLevels = 1;
    td.Format = DXGI_FORMAT_B8G8R8A8_UNORM; td.SampleDesc.Count = 1; td.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
    ID3D12Resource *rt = NULL; HR("d3d12.CreateRT", dev->CreateCommittedResource(&hdef, D3D12_HEAP_FLAG_NONE, &td, D3D12_RESOURCE_STATE_RENDER_TARGET, NULL, IID_ID3D12Resource, (void **)&rt));
    UINT64 bytes = 0; dev->GetCopyableFootprints(&td, 0, 1, 0, &fp, NULL, NULL, &bytes);
    D3D12_RESOURCE_DESC bd = {}; bd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER; bd.Width = bytes; bd.Height = 1; bd.DepthOrArraySize = 1; bd.MipLevels = 1; bd.SampleDesc.Count = 1; bd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    HR("d3d12.CreateReadback", dev->CreateCommittedResource(&hrb, D3D12_HEAP_FLAG_NONE, &bd, D3D12_RESOURCE_STATE_COPY_DEST, NULL, IID_ID3D12Resource, (void **)&rb));
    D3D12_DESCRIPTOR_HEAP_DESC dh = {}; dh.Type = D3D12_DESCRIPTOR_HEAP_TYPE_RTV; dh.NumDescriptors = 3;
    ID3D12DescriptorHeap *heap = NULL; HR("d3d12.CreateDescriptorHeap", dev->CreateDescriptorHeap(&dh, IID_ID3D12DescriptorHeap, (void **)&heap));
    D3D12_CPU_DESCRIPTOR_HANDLE rtv = heap->GetCPUDescriptorHandleForHeapStart(); UINT inc = dev->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_RTV);
    dev->CreateRenderTargetView(rt, NULL, rtv);
    const float red[4] = { 1, 0, 0, 1 }, blue[4] = { 0, 0, 1, 1 };
    cl->ClearRenderTargetView(rtv, red, 0, NULL);
    check("d3d12.clear.red.pixel", 0xFFFF0000, readpx(rt, D3D12_RESOURCE_STATE_RENDER_TARGET));
    D3D12_ROOT_SIGNATURE_DESC rsd = {}; ID3DBlob *sig = NULL, *err = NULL; HR("d3d12.SerializeRootSignature", pD3D12SerializeRootSignature(&rsd, D3D_ROOT_SIGNATURE_VERSION_1, &sig, &err));
    ID3D12RootSignature *rs = NULL; HR("d3d12.CreateRootSignature", dev->CreateRootSignature(0, sig->GetBufferPointer(), sig->GetBufferSize(), IID_ID3D12RootSignature, (void **)&rs));
    ID3DBlob *vs = NULL, *ps = NULL;
    HR("d3dcompile.vs", pD3DCompile(hlsl, lstrlenA(hlsl), NULL, NULL, NULL, "vs", "vs_5_0", 0, 0, &vs, &err));
    HR("d3dcompile.ps", pD3DCompile(hlsl, lstrlenA(hlsl), NULL, NULL, NULL, "ps", "ps_5_0", 0, 0, &ps, &err));
    D3D12_GRAPHICS_PIPELINE_STATE_DESC pd = {}; pd.pRootSignature = rs; pd.VS = { vs->GetBufferPointer(), vs->GetBufferSize() }; pd.PS = { ps->GetBufferPointer(), ps->GetBufferSize() };
    pd.BlendState.RenderTarget[0].RenderTargetWriteMask = 0xf; pd.SampleMask = ~0u; pd.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID; pd.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
    pd.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE; pd.NumRenderTargets = 1; pd.RTVFormats[0] = DXGI_FORMAT_B8G8R8A8_UNORM; pd.SampleDesc.Count = 1;
    ID3D12PipelineState *pso = NULL; HR("d3d12.CreateGraphicsPipelineState", dev->CreateGraphicsPipelineState(&pd, IID_ID3D12PipelineState, (void **)&pso));
    D3D12_VIEWPORT vp = { 0, 0, 64, 64, 0, 1 }; D3D12_RECT sc = { 0, 0, 64, 64 };
    cl->SetPipelineState(pso); cl->SetGraphicsRootSignature(rs); cl->OMSetRenderTargets(1, &rtv, FALSE, NULL); cl->RSSetViewports(1, &vp); cl->RSSetScissorRects(1, &sc);
    cl->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST); cl->DrawInstanced(3, 1, 0, 0);
    check("d3d12.draw.green.pixel", 0xFF00FF00, readpx(rt, D3D12_RESOURCE_STATE_RENDER_TARGET));
    /* swapchain */
    WNDCLASSA wc = {}; wc.lpfnWndProc = DefWindowProcA; wc.hInstance = hi; wc.lpszClassName = "d3d12t"; RegisterClassA(&wc);
    HWND w = CreateWindowExA(0, "d3d12t", "d3d12", WS_OVERLAPPEDWINDOW | WS_VISIBLE, 40, 40, 320, 240, NULL, NULL, hi, NULL); check("window.create", 1, w != NULL); if (!w) return done();
    DXGI_SWAP_CHAIN_DESC1 sd = {}; sd.Width = 64; sd.Height = 64; sd.Format = DXGI_FORMAT_B8G8R8A8_UNORM; sd.SampleDesc.Count = 1; sd.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT; sd.BufferCount = 2; sd.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
    IDXGISwapChain1 *s1 = NULL; HR("dxgi.CreateSwapChainForHwnd", fac->CreateSwapChainForHwnd(q, w, &sd, NULL, NULL, &s1));
    IDXGISwapChain3 *s3 = NULL; HR("dxgi.QI.SwapChain3", s1->QueryInterface(IID_IDXGISwapChain3, (void **)&s3));
    ID3D12Resource *bb[2] = {}; D3D12_CPU_DESCRIPTOR_HANDLE brtv[2];
    for (int i = 0; i < 2; i++) { HR("dxgi.GetBuffer", s3->GetBuffer(i, IID_ID3D12Resource, (void **)&bb[i])); brtv[i] = rtv; brtv[i].ptr += (SIZE_T)(i + 1) * inc; dev->CreateRenderTargetView(bb[i], NULL, brtv[i]); }
    int presented = 0; UINT last = 0;
    for (int f = 0; f < 8; f++) {
        MSG m; while (PeekMessageA(&m, NULL, 0, 0, PM_REMOVE)) DispatchMessageA(&m);
        UINT i = s3->GetCurrentBackBufferIndex();
        barrier(bb[i], D3D12_RESOURCE_STATE_PRESENT, D3D12_RESOURCE_STATE_RENDER_TARGET); cl->ClearRenderTargetView(brtv[i], blue, 0, NULL); barrier(bb[i], D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_PRESENT);
        if (f == 7) last = readpx(bb[i], D3D12_RESOURCE_STATE_PRESENT); else { if (!submit()) break; reset(); }
        if (SUCCEEDED(s3->Present(1, 0))) presented++;
    }
    q->Signal(fence, ++fv); fence->SetEventOnCompletion(fv, ev); check("d3d12.final_fence", WAIT_OBJECT_0, WaitForSingleObject(ev, 10000));
    check("dxgi.presented_frames", 8, presented); check("d3d12.backbuffer.blue.pixel", 0xFF0000FF, last);
    Sleep(300); HDC dc = GetDC(w); P("# window pixel (20,20) = 0x%x (blue = 0xff0000)\n", (int)GetPixel(dc, 20, 20)); ReleaseDC(w, dc);
    check("d3d12.device_removed_reason", 0, (int)dev->GetDeviceRemovedReason());
    return done();
}
