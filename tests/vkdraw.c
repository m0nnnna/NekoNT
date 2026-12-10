/* vkdraw - one Vulkan draw benchmark, built for Linux (native) and for Windows (nekoNT / Proton), so the same work runs on each.
   usage: vkdraw <result-file> [workers=6] [draws=1500] [seconds=10] [iters=0] [scale=0.02] [size=1280] [spin=0] [torture=0]
   Each worker owns an offscreen size x size colour image and, every frame, records its own command buffer: clear, then `draws` draws of
   one triangle (push constants per draw). `iters` is fragment-shader ALU loop iterations per pixel, `scale` the triangle size (1 = the whole
   target), so draws=1500 iters=0 scale=0.02 is CPU/submission bound and draws=8 iters=300 scale=1 is GPU bound. The main thread waits
   for the workers, submits all buffers in one vkQueueSubmit and keeps at most two frames in flight. No window, no presentation.
   Build: tests/build_vkdraw.sh */
#define VK_NO_PROTOTYPES
#include <vulkan/vulkan.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#ifdef _WIN32
#include <windows.h>
typedef struct { HANDLE h; volatile int n; } sem_h;
static int spinmode;   /* argument 8 = 1: the main thread and the workers hand over with atomic counters and spin, no system call (isolates the draw path) */
static void sem_mk(sem_h *s) { s->n = 0; s->h = CreateSemaphoreA(0, 0, 1 << 20, 0); }
static void sem_up(sem_h *s) { if (spinmode) __atomic_add_fetch(&s->n, 1, __ATOMIC_RELEASE); else ReleaseSemaphore(s->h, 1, 0); }
static void sem_dn(sem_h *s) { if (spinmode) { while (!__atomic_load_n(&s->n, __ATOMIC_ACQUIRE)) __builtin_ia32_pause(); __atomic_sub_fetch(&s->n, 1, __ATOMIC_RELAXED); } else WaitForSingleObject(s->h, INFINITE); }
static double now(void) { LARGE_INTEGER f, c; QueryPerformanceFrequency(&f); QueryPerformanceCounter(&c); return (double)c.QuadPart / f.QuadPart; }
static unsigned long long wallms(void) { FILETIME f; GetSystemTimeAsFileTime(&f); return ((((unsigned long long)f.dwHighDateTime << 32) | f.dwLowDateTime) - 116444736000000000ull) / 10000; }
#define THREAD_RET DWORD WINAPI
static void spawn(DWORD (WINAPI *fn)(void *), void *a) { CreateThread(0, 0, fn, a, 0, 0); }
#define LOADLIB() LoadLibraryA("vulkan-1.dll")
#define SYM(h, n) ((void *)GetProcAddress((HMODULE)(h), n))
#else
#include <dlfcn.h>
#include <pthread.h>
#include <semaphore.h>
#include <time.h>
typedef struct { sem_t s; volatile int n; } sem_h;
static int spinmode;   /* argument 8 = 1: hand over with atomic counters and spin, no system call (isolates the draw path) */
static void sem_mk(sem_h *s) { s->n = 0; sem_init(&s->s, 0, 0); }
static void sem_up(sem_h *s) { if (spinmode) __atomic_add_fetch(&s->n, 1, __ATOMIC_RELEASE); else sem_post(&s->s); }
static void sem_dn(sem_h *s) { if (spinmode) { while (!__atomic_load_n(&s->n, __ATOMIC_ACQUIRE)) __builtin_ia32_pause(); __atomic_sub_fetch(&s->n, 1, __ATOMIC_RELAXED); } else while (sem_wait(&s->s)) ; }
static double now(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return t.tv_sec + t.tv_nsec / 1e9; }
static unsigned long long wallms(void) { struct timespec t; clock_gettime(CLOCK_REALTIME, &t); return (unsigned long long)t.tv_sec * 1000 + t.tv_nsec / 1000000; }
#define THREAD_RET void *
static void spawn(void *(*fn)(void *), void *a) { pthread_t t; pthread_create(&t, 0, fn, a); pthread_detach(t); }
#define LOADLIB() dlopen("libvulkan.so.1", RTLD_NOW)
#define SYM(h, n) dlsym(h, n)
#endif
#include "vkdraw_shaders/vert.h"
#include "vkdraw_shaders/frag.h"

#define MAXW 32
#define FRAMES 2
#define FNS(X) X(vkEnumeratePhysicalDevices) X(vkGetPhysicalDeviceProperties) X(vkGetPhysicalDeviceQueueFamilyProperties) \
    X(vkGetPhysicalDeviceMemoryProperties) X(vkCreateDevice) X(vkGetDeviceQueue) X(vkCreateImage) X(vkGetImageMemoryRequirements) X(vkAllocateMemory) \
    X(vkBindImageMemory) X(vkCreateImageView) X(vkCreateRenderPass) X(vkCreateFramebuffer) X(vkCreateShaderModule) X(vkCreatePipelineLayout) \
    X(vkCreateGraphicsPipelines) X(vkCreateCommandPool) X(vkAllocateCommandBuffers) X(vkResetCommandPool) X(vkBeginCommandBuffer) \
    X(vkEndCommandBuffer) X(vkCmdBeginRenderPass) X(vkCmdEndRenderPass) X(vkCmdBindPipeline) X(vkCmdPushConstants) X(vkCmdDraw) \
    X(vkCreateFence) X(vkResetFences) X(vkWaitForFences) X(vkQueueSubmit) X(vkDeviceWaitIdle)
#define DECL(n) static PFN_##n n;
FNS(DECL)
static PFN_vkGetInstanceProcAddr gipa;
static const char *out_path;
static void fail(const char *what, int r) {
    FILE *o = fopen(out_path, "w"); if (o) { fprintf(o, "FAIL %s = %d\n", what, r); fclose(o); }
    fprintf(stderr, "FAIL %s = %d\n", what, r); exit(2);
}
#define CK(x) do { VkResult r_ = (x); if (r_) fail(#x, r_); } while (0)

typedef struct { float off[2], scale; uint32_t iters; float color[4]; } PC;
typedef struct { int index, frame; volatile unsigned long long progress; void *stk_lo, *stk_hi; void *th; sem_h go, done; VkCommandPool pool[FRAMES]; VkCommandBuffer cb[FRAMES]; VkFramebuffer fb; } W_t;
static W_t W[MAXW];
static int nworkers = 6, ndraws = 1500, size = 1280, quit;
static uint32_t iters;
static float scale = 0.02f;
static VkDevice dev;
static VkPipeline pipe;
static VkPipelineLayout pl;
static VkRenderPass rp;

static THREAD_RET worker(void *arg) {
    W_t *w = arg;
#ifdef _WIN32
    { NT_TIB *tib = (NT_TIB *)NtCurrentTeb(); w->stk_lo = tib->StackLimit; w->stk_hi = tib->StackBase; DuplicateHandle(GetCurrentProcess(), GetCurrentThread(), GetCurrentProcess(), (HANDLE *)&w->th, 0, FALSE, DUPLICATE_SAME_ACCESS); }
#endif
    for (;;) {
        sem_dn(&w->go);
        if (quit) break;
        VkCommandBuffer cb = w->cb[w->frame];
        CK(vkResetCommandPool(dev, w->pool[w->frame], 0));
        VkCommandBufferBeginInfo bi = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO, 0, VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT, 0};
        CK(vkBeginCommandBuffer(cb, &bi));
        VkClearValue cv = {{{0.f, 0.f, 0.f, 1.f}}};
        VkRenderPassBeginInfo rb = {VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO, 0, rp, w->fb, {{0, 0}, {(uint32_t)size, (uint32_t)size}}, 1, &cv};
        vkCmdBeginRenderPass(cb, &rb, VK_SUBPASS_CONTENTS_INLINE);
        vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, pipe);
        for (int d = 0; d < ndraws; d++) {
            PC pc = {{(float)((d * 37) % 200) / 100.f - 1.f, (float)((d * 91) % 200) / 100.f - 1.f}, scale, iters,
                     {(float)(d & 7) / 7.f, (float)((d >> 3) & 7) / 7.f, (float)w->index / nworkers, 1.f}};
            vkCmdPushConstants(cb, pl, VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT, 0, sizeof pc, &pc);
            vkCmdDraw(cb, 3, 1, 0, 0);
            w->progress++;
        }
        vkCmdEndRenderPass(cb);
        CK(vkEndCommandBuffer(cb));
        sem_up(&w->done);
    }
    return 0;
}

#ifdef _WIN32
/* arg 9 = N: for N ms a thread suspends the workers one after another while they record (each call is a short driver call), asks for the
   context, checks it is a program context (not the host's) and that the worker does not advance while suspended, and resumes it. Failures are counted. */
static volatile int tort_stop; static volatile long tort_fail, tort_n; static int tort_workers;
static DWORD WINAPI torture(void *a) {
    (void)a;
    while (!tort_stop) for (int i = 0; i < tort_workers && !tort_stop; i++) {
        W_t *w = &W[i]; if (!w->th) continue;
        if (SuspendThread((HANDLE)w->th) == (DWORD)-1) { tort_fail++; continue; }
        CONTEXT c; memset(&c, 0, sizeof c); c.ContextFlags = CONTEXT_CONTROL | CONTEXT_INTEGER;
        if (!GetThreadContext((HANDLE)w->th, &c)) tort_fail++;
        else if (!c.Rip || (c.Rip >= 0x7b000000ull && c.Rip < 0x7d000000ull) || (void *)c.Rsp < w->stk_lo || (void *)c.Rsp > w->stk_hi) { tort_fail++; fprintf(stderr, "bad context rip=%llx rsp=%llx stack=%p..%p\n", (unsigned long long)c.Rip, (unsigned long long)c.Rsp, w->stk_lo, w->stk_hi); }
        unsigned long long p0 = w->progress; Sleep(1);
        if (w->progress != p0) { tort_fail++; fprintf(stderr, "worker %d ran while suspended\n", i); }
        ResumeThread((HANDLE)w->th); tort_n++;
    }
    return 0;
}
#endif
static uint32_t memtype(VkPhysicalDevice pd, uint32_t bits, VkMemoryPropertyFlags want) {
    VkPhysicalDeviceMemoryProperties mp; vkGetPhysicalDeviceMemoryProperties(pd, &mp);
    for (uint32_t i = 0; i < mp.memoryTypeCount; i++)
        if ((bits & (1u << i)) && (mp.memoryTypes[i].propertyFlags & want) == want) return i;
    fail("memtype", -1); return 0;
}

static int cmpd(const void *a, const void *b) { double x = *(const double *)a, y = *(const double *)b; return x < y ? -1 : x > y; }

int main(int argc, char **argv) {
    out_path = argc > 1 ? argv[1] : "vkdraw.txt";
    if (argc > 2) nworkers = atoi(argv[2]);
    if (argc > 3) ndraws = atoi(argv[3]);
    int seconds = argc > 4 ? atoi(argv[4]) : 10;
    if (argc > 5) iters = (uint32_t)atoi(argv[5]);
    if (argc > 6) scale = (float)atof(argv[6]);
    if (argc > 7) size = atoi(argv[7]);
    if (argc > 8) spinmode = atoi(argv[8]);
    int tort_ms = argc > 9 ? atoi(argv[9]) : 0;
    if (nworkers < 1 || nworkers > MAXW) fail("workers", nworkers);

    void *vk = LOADLIB(); if (!vk) fail("load vulkan", 0);
    gipa = (PFN_vkGetInstanceProcAddr)SYM(vk, "vkGetInstanceProcAddr");
    PFN_vkCreateInstance ci = (PFN_vkCreateInstance)gipa(0, "vkCreateInstance");
    VkApplicationInfo ai = {VK_STRUCTURE_TYPE_APPLICATION_INFO, 0, "vkdraw", 1, "vkdraw", 1, VK_API_VERSION_1_1};
    VkInstanceCreateInfo ic = {VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO, 0, 0, &ai, 0, 0, 0, 0};
    VkInstance inst; CK(ci(&ic, 0, &inst));
#define LOAD(n) n = (PFN_##n)gipa(inst, #n); if (!n) fail("no " #n, 0);
    FNS(LOAD)
    uint32_t n = 0; CK(vkEnumeratePhysicalDevices(inst, &n, 0));
    VkPhysicalDevice pds[8]; if (n > 8) n = 8; CK(vkEnumeratePhysicalDevices(inst, &n, pds));
    int pick = 0;
    for (uint32_t i = 0; i < n; i++) { VkPhysicalDeviceProperties p; vkGetPhysicalDeviceProperties(pds[i], &p); if (p.deviceType == VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU) { pick = (int)i; break; } }
    VkPhysicalDevice pd = pds[pick];
    VkPhysicalDeviceProperties pp; vkGetPhysicalDeviceProperties(pd, &pp);
    uint32_t qn = 0; vkGetPhysicalDeviceQueueFamilyProperties(pd, &qn, 0);
    VkQueueFamilyProperties qf[16]; if (qn > 16) qn = 16; vkGetPhysicalDeviceQueueFamilyProperties(pd, &qn, qf);
    uint32_t qfam = 0; for (uint32_t i = 0; i < qn; i++) if (qf[i].queueFlags & VK_QUEUE_GRAPHICS_BIT) { qfam = i; break; }
    float prio = 1.f;
    VkDeviceQueueCreateInfo qc = {VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO, 0, 0, qfam, 1, &prio};
    VkDeviceCreateInfo dc = {VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO, 0, 0, 1, &qc, 0, 0, 0, 0, 0};
    CK(vkCreateDevice(pd, &dc, 0, &dev));
    VkQueue q; vkGetDeviceQueue(dev, qfam, 0, &q);

    VkAttachmentDescription ad = {0, VK_FORMAT_R8G8B8A8_UNORM, VK_SAMPLE_COUNT_1_BIT, VK_ATTACHMENT_LOAD_OP_CLEAR, VK_ATTACHMENT_STORE_OP_STORE,
        VK_ATTACHMENT_LOAD_OP_DONT_CARE, VK_ATTACHMENT_STORE_OP_DONT_CARE, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL};
    VkAttachmentReference ar = {0, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL};
    VkSubpassDescription sp = {0, VK_PIPELINE_BIND_POINT_GRAPHICS, 0, 0, 1, &ar, 0, 0, 0, 0};
    VkRenderPassCreateInfo rpc = {VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO, 0, 0, 1, &ad, 1, &sp, 0, 0};
    CK(vkCreateRenderPass(dev, &rpc, 0, &rp));

    VkPushConstantRange pcr = {VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT, 0, sizeof(PC)};
    VkPipelineLayoutCreateInfo plc = {VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO, 0, 0, 0, 0, 1, &pcr};
    CK(vkCreatePipelineLayout(dev, &plc, 0, &pl));
    VkShaderModule vs, fs;
    VkShaderModuleCreateInfo sm = {VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO, 0, 0, sizeof vert_spv, vert_spv};
    CK(vkCreateShaderModule(dev, &sm, 0, &vs));
    sm.codeSize = sizeof frag_spv; sm.pCode = frag_spv;
    CK(vkCreateShaderModule(dev, &sm, 0, &fs));
    VkPipelineShaderStageCreateInfo st[2] = {
        {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, 0, 0, VK_SHADER_STAGE_VERTEX_BIT, vs, "main", 0},
        {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, 0, 0, VK_SHADER_STAGE_FRAGMENT_BIT, fs, "main", 0}};
    VkPipelineVertexInputStateCreateInfo vi = {VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO};
    VkPipelineInputAssemblyStateCreateInfo ia = {VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO, 0, 0, VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST, 0};
    VkViewport vp = {0, 0, (float)size, (float)size, 0, 1};
    VkRect2D sc = {{0, 0}, {(uint32_t)size, (uint32_t)size}};
    VkPipelineViewportStateCreateInfo vps = {VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO, 0, 0, 1, &vp, 1, &sc};
    VkPipelineRasterizationStateCreateInfo rs = {VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO};
    rs.polygonMode = VK_POLYGON_MODE_FILL; rs.cullMode = VK_CULL_MODE_NONE; rs.frontFace = VK_FRONT_FACE_COUNTER_CLOCKWISE; rs.lineWidth = 1.f;
    VkPipelineMultisampleStateCreateInfo ms = {VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO};
    ms.rasterizationSamples = VK_SAMPLE_COUNT_1_BIT;
    VkPipelineColorBlendAttachmentState cba = {0}; cba.colorWriteMask = 0xF;
    VkPipelineColorBlendStateCreateInfo cb = {VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO};
    cb.attachmentCount = 1; cb.pAttachments = &cba;
    VkGraphicsPipelineCreateInfo gp = {VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO};
    gp.stageCount = 2; gp.pStages = st; gp.pVertexInputState = &vi; gp.pInputAssemblyState = &ia; gp.pViewportState = &vps;
    gp.pRasterizationState = &rs; gp.pMultisampleState = &ms; gp.pColorBlendState = &cb; gp.layout = pl; gp.renderPass = rp;
    CK(vkCreateGraphicsPipelines(dev, 0, 1, &gp, 0, &pipe));

    for (int i = 0; i < nworkers; i++) {
        W_t *w = &W[i]; w->index = i; sem_mk(&w->go); sem_mk(&w->done);
        VkImageCreateInfo imc = {VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
        imc.imageType = VK_IMAGE_TYPE_2D; imc.format = VK_FORMAT_R8G8B8A8_UNORM; imc.extent.width = imc.extent.height = (uint32_t)size; imc.extent.depth = 1;
        imc.mipLevels = imc.arrayLayers = 1; imc.samples = VK_SAMPLE_COUNT_1_BIT; imc.tiling = VK_IMAGE_TILING_OPTIMAL;
        imc.usage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT; imc.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
        VkImage im; CK(vkCreateImage(dev, &imc, 0, &im));
        VkMemoryRequirements mr; vkGetImageMemoryRequirements(dev, im, &mr);
        VkMemoryAllocateInfo mai = {VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, 0, mr.size, memtype(pd, mr.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT)};
        VkDeviceMemory mem; CK(vkAllocateMemory(dev, &mai, 0, &mem)); CK(vkBindImageMemory(dev, im, mem, 0));
        VkImageViewCreateInfo vc = {VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
        vc.image = im; vc.viewType = VK_IMAGE_VIEW_TYPE_2D; vc.format = VK_FORMAT_R8G8B8A8_UNORM;
        vc.subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT; vc.subresourceRange.levelCount = vc.subresourceRange.layerCount = 1;
        VkImageView iv; CK(vkCreateImageView(dev, &vc, 0, &iv));
        VkFramebufferCreateInfo fc = {VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO, 0, 0, rp, 1, &iv, (uint32_t)size, (uint32_t)size, 1};
        CK(vkCreateFramebuffer(dev, &fc, 0, &w->fb));
        VkCommandPoolCreateInfo pc = {VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO, 0, 0, qfam};
        for (int k = 0; k < FRAMES; k++) {
            CK(vkCreateCommandPool(dev, &pc, 0, &w->pool[k]));
            VkCommandBufferAllocateInfo cai = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO, 0, w->pool[k], VK_COMMAND_BUFFER_LEVEL_PRIMARY, 1};
            CK(vkAllocateCommandBuffers(dev, &cai, &w->cb[k]));
        }
        spawn(worker, w);
    }
    VkFence fence[FRAMES];
    VkFenceCreateInfo fci = {VK_STRUCTURE_TYPE_FENCE_CREATE_INFO, 0, VK_FENCE_CREATE_SIGNALED_BIT};
    for (int i = 0; i < FRAMES; i++) CK(vkCreateFence(dev, &fci, 0, &fence[i]));

#ifdef _WIN32
    if (tort_ms) { tort_workers = nworkers; CreateThread(0, 0, torture, 0, 0, 0); }
#endif
    size_t cap = 1 << 20; double *ft = malloc(cap * sizeof *ft); size_t nf = 0;
    double warm = now() + 2.0, t0 = 0, t1 = 0, last = 0; unsigned long long w0 = 0, w1 = 0; unsigned long long frame = 0, counted = 0;
    for (;;) {
        double t = now();
        if (!t0 && t >= warm) { t0 = t; last = t; w0 = wallms(); }
        if (t0 && t >= t0 + seconds) { t1 = t; w1 = wallms(); break; }
        int f = (int)(frame % FRAMES);
        CK(vkWaitForFences(dev, 1, &fence[f], VK_TRUE, ~0ull));
        CK(vkResetFences(dev, 1, &fence[f]));
        for (int i = 0; i < nworkers; i++) { W[i].frame = f; sem_up(&W[i].go); }
        VkCommandBuffer cbs[MAXW];
        for (int i = 0; i < nworkers; i++) { sem_dn(&W[i].done); cbs[i] = W[i].cb[f]; }
        VkSubmitInfo si = {VK_STRUCTURE_TYPE_SUBMIT_INFO, 0, 0, 0, 0, (uint32_t)nworkers, cbs, 0, 0};
        CK(vkQueueSubmit(q, 1, &si, fence[f]));
        frame++;
        if (t0) { counted++; if (nf < cap) ft[nf++] = t - last; last = t; }
    }
#ifdef _WIN32
    if (tort_ms) { tort_stop = 1; Sleep(5); }
#endif
    CK(vkDeviceWaitIdle(dev));
    quit = 1; for (int i = 0; i < nworkers; i++) sem_up(&W[i].go);
    double fps = counted / (t1 - t0), low = 0;
    if (nf > 10) { qsort(ft, nf, sizeof *ft, cmpd); low = 1.0 / ft[nf - 1 - nf / 100]; }
    FILE *o = fopen(out_path, "w");
    fprintf(o, "device: %s\nRESULT fps=%.1f low1=%.1f frames=%llu workers=%d draws=%d iters=%u scale=%g size=%d start_ms=%llu stop_ms=%llu\n",
            pp.deviceName, fps, low, counted, nworkers, ndraws, iters, scale, size, w0, w1);
    #ifdef _WIN32
    if (tort_ms) fprintf(o, "TORTURE suspends=%ld failures=%ld\n", tort_n, tort_fail);
#endif
    fclose(o);
    return 0;
}
