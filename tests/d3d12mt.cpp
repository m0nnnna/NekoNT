/* d3d12mt.exe - offline stand-in for WoW's frame under D3D12 (ours; tools/wowbench/offline.py runs it under Proton and nekoNT).
   usage: d3d12mt.exe <result-file> [workers=6] [draws-per-worker=1500] [seconds=10] [work=0]
   Each frame the main thread releases the workers; each records its own command list, and for every draw copies a descriptor into the
   shader-visible heap, sets a descriptor table and root constants, and draws (switching between two pipelines now and then). work = loop
   iterations of the program's own CPU work per draw. The main thread waits for all workers, submits the lists in order and keeps at most two
   frames in flight. Offscreen (no window, no present). The result line gives the frame rate over the measured seconds after a 3 s warm-up. */
#include <windows.h>
#include <d3d12.h>
#include <dxgi1_4.h>
#include <d3dcompiler.h>
#include <stdio.h>
#include <stdlib.h>

#define MAXW 16
#define FRAMES 2
#define WIDTH 1280
#define HEIGHT 720
static const char *out_path;
static void die(const char *what, long hr) { FILE *o = fopen(out_path, "w"); if (o) { fprintf(o, "FAIL %s 0x%08lx\n", what, hr); fclose(o); } ExitProcess(2); }
#define OK(x) do { HRESULT h_ = (x); if (FAILED(h_)) die(#x, h_); } while (0)

static ID3D12Device *dev; static ID3D12RootSignature *rs; static ID3D12PipelineState *pso[2];
static ID3D12DescriptorHeap *cpu_heap, *gpu_heap, *rtv_heap; static UINT inc;
static D3D12_CPU_DESCRIPTOR_HANDLE rtv;
static int nworkers = 6, ndraws = 1500, work;
struct worker { ID3D12CommandAllocator *alloc[FRAMES]; ID3D12GraphicsCommandList *cl; HANDLE go, done; int index, frame; };
static struct worker W[MAXW];
static volatile LONG quit;

static DWORD WINAPI record(void *p)
{
    struct worker *w = (struct worker *)p;
    D3D12_CPU_DESCRIPTOR_HANDLE src = cpu_heap->GetCPUDescriptorHandleForHeapStart(), dst = gpu_heap->GetCPUDescriptorHandleForHeapStart();
    D3D12_GPU_DESCRIPTOR_HANDLE gpu = gpu_heap->GetGPUDescriptorHandleForHeapStart();
    for (;;) {
        WaitForSingleObject(w->go, INFINITE);
        if (quit) return 0;
        int f = w->frame; UINT base = (UINT)((f * nworkers + w->index) * ndraws);
        OK(w->alloc[f]->Reset()); OK(w->cl->Reset(w->alloc[f], pso[0]));
        ID3D12GraphicsCommandList *cl = w->cl;
        cl->SetGraphicsRootSignature(rs); cl->SetDescriptorHeaps(1, &gpu_heap);
        D3D12_VIEWPORT vp = { 0, 0, WIDTH, HEIGHT, 0, 1 }; D3D12_RECT sc = { 0, 0, WIDTH, HEIGHT };
        cl->RSSetViewports(1, &vp); cl->RSSetScissorRects(1, &sc); cl->OMSetRenderTargets(1, &rtv, FALSE, NULL);
        cl->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
        volatile unsigned sink = 0;
        for (int d = 0; d < ndraws; d++) {
            D3D12_CPU_DESCRIPTOR_HANDLE to = { dst.ptr + (SIZE_T)(base + d) * inc }, from = { src.ptr + (SIZE_T)(d & 63) * inc };
            dev->CopyDescriptorsSimple(1, to, from, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
            D3D12_GPU_DESCRIPTOR_HANDLE table = { gpu.ptr + (UINT64)(base + d) * inc };
            cl->SetGraphicsRootDescriptorTable(0, table);
            UINT k[4] = { (UINT)d, (UINT)w->index, (UINT)f, 0 }; cl->SetGraphicsRoot32BitConstants(1, 4, k, 0);
            if ((d & 63) == 0) cl->SetPipelineState(pso[(d >> 6) & 1]);
            cl->DrawInstanced(3, 1, 0, 0);
            for (int i = 0; i < work; i++) sink += i;
        }
        OK(cl->Close());
        SetEvent(w->done);
    }
}
static unsigned long long unix_ms(void) { FILETIME ft; GetSystemTimeAsFileTime(&ft); return ((((unsigned long long)ft.dwHighDateTime << 32) | ft.dwLowDateTime) / 10000ull) - 11644473600000ull; }

int WINAPI WinMain(HINSTANCE, HINSTANCE, LPSTR, int)
{
    int argc = __argc; char **argv = __argv;
    out_path = argc > 1 ? argv[1] : "C:\\d3d12mt.txt";
    if (argc > 2) nworkers = atoi(argv[2]); if (argc > 3) ndraws = atoi(argv[3]);
    int seconds = argc > 4 ? atoi(argv[4]) : 10; if (argc > 5) work = atoi(argv[5]);
    if (nworkers < 1 || nworkers > MAXW) die("workers", nworkers);
    HMODULE h12 = LoadLibraryA("d3d12.dll"), hcc = LoadLibraryA("d3dcompiler_47.dll"); if (!h12 || !hcc) die("LoadLibrary", GetLastError());
    PFN_D3D12_CREATE_DEVICE mkdev = (PFN_D3D12_CREATE_DEVICE)(void *)GetProcAddress(h12, "D3D12CreateDevice");
    PFN_D3D12_SERIALIZE_ROOT_SIGNATURE serialize = (PFN_D3D12_SERIALIZE_ROOT_SIGNATURE)(void *)GetProcAddress(h12, "D3D12SerializeRootSignature");
    pD3DCompile compile = (pD3DCompile)(void *)GetProcAddress(hcc, "D3DCompile");
    OK(mkdev(NULL, D3D_FEATURE_LEVEL_11_0, __uuidof(ID3D12Device), (void **)&dev));
    D3D12_COMMAND_QUEUE_DESC qd = {}; qd.Type = D3D12_COMMAND_LIST_TYPE_DIRECT; ID3D12CommandQueue *q; OK(dev->CreateCommandQueue(&qd, __uuidof(ID3D12CommandQueue), (void **)&q));

    D3D12_DESCRIPTOR_RANGE range = { D3D12_DESCRIPTOR_RANGE_TYPE_CBV, 1, 0, 0, 0 };
    D3D12_ROOT_PARAMETER rp[2] = {};
    rp[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE; rp[0].DescriptorTable.NumDescriptorRanges = 1; rp[0].DescriptorTable.pDescriptorRanges = &range;
    rp[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS; rp[1].Constants.ShaderRegister = 1; rp[1].Constants.Num32BitValues = 4;
    D3D12_ROOT_SIGNATURE_DESC rsd = { 2, rp, 0, NULL, D3D12_ROOT_SIGNATURE_FLAG_NONE };
    ID3DBlob *blob = NULL, *err = NULL; OK(serialize(&rsd, D3D_ROOT_SIGNATURE_VERSION_1, &blob, &err));
    OK(dev->CreateRootSignature(0, blob->GetBufferPointer(), blob->GetBufferSize(), __uuidof(ID3D12RootSignature), (void **)&rs));
    static const char hlsl[] =
        "cbuffer C : register(b0) { float4 tint; }; cbuffer K : register(b1) { uint draw, worker, frame, pad; };\n"
        "float4 vs(uint v : SV_VertexID) : SV_Position { float2 o = float2((draw % 64) / 32.0 - 1.0, (draw / 64 % 32) / 16.0 - 1.0);\n"
        "  return float4(o + float2(v == 1, v == 2) * 0.004, 0, 1); }\n"
        "float4 ps() : SV_Target { return tint + float4(worker * 0.1, 0, 0, 0); }\n"
        "float4 ps2() : SV_Target { return tint.yzxw; }\n";
    ID3DBlob *vs, *ps[2];
    OK(compile(hlsl, sizeof hlsl - 1, NULL, NULL, NULL, "vs", "vs_5_0", 0, 0, &vs, &err));
    OK(compile(hlsl, sizeof hlsl - 1, NULL, NULL, NULL, "ps", "ps_5_0", 0, 0, &ps[0], &err));
    OK(compile(hlsl, sizeof hlsl - 1, NULL, NULL, NULL, "ps2", "ps_5_0", 0, 0, &ps[1], &err));
    for (int i = 0; i < 2; i++) {
        D3D12_GRAPHICS_PIPELINE_STATE_DESC pd = {};
        pd.pRootSignature = rs; pd.VS.pShaderBytecode = vs->GetBufferPointer(); pd.VS.BytecodeLength = vs->GetBufferSize();
        pd.PS.pShaderBytecode = ps[i]->GetBufferPointer(); pd.PS.BytecodeLength = ps[i]->GetBufferSize();
        pd.BlendState.RenderTarget[0].RenderTargetWriteMask = 0xf; pd.SampleMask = ~0u;
        pd.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID; pd.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
        pd.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE; pd.NumRenderTargets = 1; pd.RTVFormats[0] = DXGI_FORMAT_R8G8B8A8_UNORM; pd.SampleDesc.Count = 1;
        OK(dev->CreateGraphicsPipelineState(&pd, __uuidof(ID3D12PipelineState), (void **)&pso[i]));
    }
    /* 64 constant buffers in one upload buffer, their views in a CPU heap; draws copy them into the shader-visible heap */
    D3D12_HEAP_PROPERTIES up = {}; up.Type = D3D12_HEAP_TYPE_UPLOAD;
    D3D12_RESOURCE_DESC bd = {}; bd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER; bd.Width = 64 * 256; bd.Height = 1; bd.DepthOrArraySize = 1; bd.MipLevels = 1; bd.SampleDesc.Count = 1; bd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    ID3D12Resource *cbuf; OK(dev->CreateCommittedResource(&up, D3D12_HEAP_FLAG_NONE, &bd, D3D12_RESOURCE_STATE_GENERIC_READ, NULL, __uuidof(ID3D12Resource), (void **)&cbuf));
    unsigned char *map; OK(cbuf->Map(0, NULL, (void **)&map));
    for (int i = 0; i < 64; i++) { float c[4] = { (i & 3) / 3.0f, ((i >> 2) & 3) / 3.0f, ((i >> 4) & 3) / 3.0f, 1 }; memcpy(map + i * 256, c, 16); }
    D3D12_DESCRIPTOR_HEAP_DESC hd = {}; hd.Type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV; hd.NumDescriptors = 64;
    OK(dev->CreateDescriptorHeap(&hd, __uuidof(ID3D12DescriptorHeap), (void **)&cpu_heap));
    hd.NumDescriptors = (UINT)(FRAMES * nworkers * ndraws); hd.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
    OK(dev->CreateDescriptorHeap(&hd, __uuidof(ID3D12DescriptorHeap), (void **)&gpu_heap));
    inc = dev->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
    for (int i = 0; i < 64; i++) {
        D3D12_CONSTANT_BUFFER_VIEW_DESC cv = { cbuf->GetGPUVirtualAddress() + (UINT64)i * 256, 256 };
        D3D12_CPU_DESCRIPTOR_HANDLE h = { cpu_heap->GetCPUDescriptorHandleForHeapStart().ptr + (SIZE_T)i * inc }; dev->CreateConstantBufferView(&cv, h);
    }
    D3D12_HEAP_PROPERTIES def = {}; def.Type = D3D12_HEAP_TYPE_DEFAULT;
    D3D12_RESOURCE_DESC td = {}; td.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D; td.Width = WIDTH; td.Height = HEIGHT; td.DepthOrArraySize = 1; td.MipLevels = 1; td.Format = DXGI_FORMAT_R8G8B8A8_UNORM; td.SampleDesc.Count = 1; td.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
    ID3D12Resource *target; OK(dev->CreateCommittedResource(&def, D3D12_HEAP_FLAG_NONE, &td, D3D12_RESOURCE_STATE_RENDER_TARGET, NULL, __uuidof(ID3D12Resource), (void **)&target));
    D3D12_DESCRIPTOR_HEAP_DESC rh = {}; rh.Type = D3D12_DESCRIPTOR_HEAP_TYPE_RTV; rh.NumDescriptors = 1;
    OK(dev->CreateDescriptorHeap(&rh, __uuidof(ID3D12DescriptorHeap), (void **)&rtv_heap));
    rtv = rtv_heap->GetCPUDescriptorHandleForHeapStart(); dev->CreateRenderTargetView(target, NULL, rtv);

    for (int i = 0; i < nworkers; i++) {
        W[i].index = i; W[i].go = CreateEventA(0, 0, 0, 0); W[i].done = CreateEventA(0, 0, 0, 0);
        for (int f = 0; f < FRAMES; f++) OK(dev->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, __uuidof(ID3D12CommandAllocator), (void **)&W[i].alloc[f]));
        OK(dev->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, W[i].alloc[0], NULL, __uuidof(ID3D12GraphicsCommandList), (void **)&W[i].cl)); OK(W[i].cl->Close());
        CreateThread(0, 0, record, &W[i], 0, 0);
    }
    ID3D12Fence *fence; OK(dev->CreateFence(0, D3D12_FENCE_FLAG_NONE, __uuidof(ID3D12Fence), (void **)&fence));
    HANDLE fev = CreateEventA(0, 0, 0, 0); UINT64 frame = 0, counted = 0;
    LARGE_INTEGER hz, start, now, t0 = {}; QueryPerformanceFrequency(&hz); QueryPerformanceCounter(&start); unsigned long long wall0 = 0, wall1 = 0;
    for (;;) {
        if (frame >= FRAMES && fence->GetCompletedValue() < frame - FRAMES + 1) { OK(fence->SetEventOnCompletion(frame - FRAMES + 1, fev)); if (WaitForSingleObject(fev, 10000)) die("fence timeout", 0); }
        HANDLE done[MAXW];
        for (int i = 0; i < nworkers; i++) { W[i].frame = (int)(frame % FRAMES); done[i] = W[i].done; SetEvent(W[i].go); }
        WaitForMultipleObjects(nworkers, done, TRUE, INFINITE);
        ID3D12CommandList *lists[MAXW]; for (int i = 0; i < nworkers; i++) lists[i] = W[i].cl;
        q->ExecuteCommandLists(nworkers, lists);
        frame++; OK(q->Signal(fence, frame));
        OK(dev->GetDeviceRemovedReason());
        QueryPerformanceCounter(&now);
        double el = (double)(now.QuadPart - start.QuadPart) / hz.QuadPart;
        if (!t0.QuadPart) { if (el >= 3) { t0 = now; wall0 = unix_ms(); counted = frame; } }
        else if ((double)(now.QuadPart - t0.QuadPart) / hz.QuadPart >= seconds) { wall1 = unix_ms(); break; }
    }
    double span = (double)(now.QuadPart - t0.QuadPart) / hz.QuadPart;
    quit = 1; for (int i = 0; i < nworkers; i++) SetEvent(W[i].go);
    OK(fence->SetEventOnCompletion(frame, fev)); WaitForSingleObject(fev, 10000);
    FILE *o = fopen(out_path, "w"); if (!o) return 3;
    fprintf(o, "RESULT fps=%.1f frames=%llu workers=%d draws=%d work=%d start_ms=%llu stop_ms=%llu\n", (frame - counted) / span, (unsigned long long)(frame - counted), nworkers, ndraws, work, wall0, wall1);
    fclose(o);
    ExitProcess(0);
}
