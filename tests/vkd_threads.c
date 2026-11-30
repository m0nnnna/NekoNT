/* vkd_threads.exe - direct driver calls (ours): threads that are making Vulkan calls are paused, inspected, resumed and terminated.
   usage: vkd_threads.exe <result-file> [bridge | crash]
     pause      (also: the registers Windows keeps come back unchanged from calls made all through it) six workers record / submit / wait / verify; for 20 s one at a time is suspended, its context read, and - while it is still
                suspended - the main thread makes Vulkan calls of its own (the paused thread must not be holding a driver lock)
     self       a thread suspends itself between Vulkan calls
     terminate  TerminateThread on a thread inside a 500 ms vkWaitForFences
     exit       (last) ExitProcess while another thread is in a 10 s wait; the runner checks the process ends promptly
     bridge     leave out the calls made while a worker is paused (through the bridge the paused worker can hold nekovk's lock for good)
     exitstorm  ExitProcess while twelve threads go in and out of the driver
     exitrace   ExitProcess while a thread that has yet to start an endless driver wait is still in its own code
     crash      a bad handle makes the driver fault: the process must end with ntlayer's report, never reaching the program's handlers
   Build: gpu/build-nekovk.sh */
#define VK_NO_PROTOTYPES
#include <windows.h>
#include <vulkan/vulkan.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define NW 6
#define NFILL 256
#define INST_FNS(X) X(vkEnumeratePhysicalDevices) X(vkGetPhysicalDeviceProperties) X(vkGetPhysicalDeviceQueueFamilyProperties) X(vkCreateDevice) \
    X(vkGetDeviceQueue) X(vkCreateBuffer) X(vkDestroyBuffer) X(vkGetBufferMemoryRequirements) X(vkGetPhysicalDeviceMemoryProperties) X(vkAllocateMemory) \
    X(vkFreeMemory) X(vkBindBufferMemory) X(vkMapMemory) X(vkCreateCommandPool) X(vkDestroyCommandPool) X(vkAllocateCommandBuffers) X(vkResetCommandPool) \
    X(vkBeginCommandBuffer) X(vkCmdFillBuffer) X(vkCmdSetStencilReference) X(vkEndCommandBuffer) X(vkCreateFence) X(vkDestroyFence) X(vkResetFences) X(vkQueueSubmit) X(vkWaitForFences) X(vkGetFenceStatus)
#define DECL(n) static PFN_##n n;
INST_FNS(DECL)

static FILE *out; static int ntotal, nfail;
static void say(const char *f, ...) { va_list a; va_start(a, f); vfprintf(out, f, a); va_end(a); fflush(out); va_start(a, f); vprintf(f, a); va_end(a); fflush(stdout); }
#define CHECK(x, what) do { ntotal++; if (!(x)) { nfail++; say("FAIL %s (line %d)\n", what, __LINE__); } } while (0)
#define CK(x) do { VkResult r_ = (x); if (r_) { say("FAIL %s = %d\nSUMMARY total=1 fail=1\n", #x, r_); ExitProcess(2); } } while (0)

static VkDevice dev; static VkQueue queue; static int qfam, memtype_hv; static CRITICAL_SECTION qlock;
static volatile LONG stop, bad_words, bad_regs, probes;
/* keep_probe(fn, a, b, c, in, got): fn(a, b, c) with in[0..27] in the registers Windows keeps (rbx rbp rsi rdi r12-r15, xmm6-xmm15);
   got[0..27] is what they hold when it returns */
void keep_probe(void *fn, void *a, uint64_t b, uint64_t c, const uint64_t *in, uint64_t *got);
#define GPRS(OP) OP(rbx, 0) OP(rbp, 8) OP(rsi, 16) OP(rdi, 24) OP(r12, 32) OP(r13, 40) OP(r14, 48) OP(r15, 56)
#define XMMS(OP) OP(xmm6, 64) OP(xmm7, 80) OP(xmm8, 96) OP(xmm9, 112) OP(xmm10, 128) OP(xmm11, 144) OP(xmm12, 160) OP(xmm13, 176) OP(xmm14, 192) OP(xmm15, 208)
#define LDG(r, o) "  movq " #o "(%r11), %" #r "\n"
#define STG(r, o) "  movq %" #r ", " #o "(%r11)\n"
#define LDX(r, o) "  movdqu " #o "(%r11), %" #r "\n"
#define STX(r, o) "  movdqu %" #r ", " #o "(%r11)\n"
#define KEEPX(r, o) "  movdqu %" #r ", " #o "-32(%rsp)\n"
#define BACKX(r, o) "  movdqu " #o "-32(%rsp), %" #r "\n"
__asm__(".text\n.globl keep_probe\nkeep_probe:\n"
        "  pushq %rbx\n  pushq %rbp\n  pushq %rsi\n  pushq %rdi\n  pushq %r12\n  pushq %r13\n  pushq %r14\n  pushq %r15\n  subq $200, %rsp\n"
        XMMS(KEEPX)
        "  movq %rcx, %rax\n  movq %rdx, %rcx\n  movq %r8, %rdx\n  movq %r9, %r8\n  movq 304(%rsp), %r11\n"
        GPRS(LDG) XMMS(LDX)
        "  call *%rax\n  movq 312(%rsp), %r11\n"
        GPRS(STG) XMMS(STX)
        XMMS(BACKX)
        "  addq $200, %rsp\n  popq %r15\n  popq %r14\n  popq %r13\n  popq %r12\n  popq %rdi\n  popq %rsi\n  popq %rbp\n  popq %rbx\n  ret\n");
static struct worker { HANDLE th; volatile LONG iters; char *stack_base; } W[NW];

static VkBuffer make_buffer(VkDeviceSize size, VkDeviceMemory *mem, void **map)
{
    VkBufferCreateInfo bc = { VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, 0, 0, size, VK_BUFFER_USAGE_TRANSFER_DST_BIT };
    VkBuffer b; CK(vkCreateBuffer(dev, &bc, 0, &b));
    VkMemoryRequirements mr; vkGetBufferMemoryRequirements(dev, b, &mr);
    VkMemoryAllocateInfo ma = { VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, 0, mr.size, memtype_hv };
    CK(vkAllocateMemory(dev, &ma, 0, mem)); CK(vkBindBufferMemory(dev, b, *mem, 0));
    if (map) CK(vkMapMemory(dev, *mem, 0, VK_WHOLE_SIZE, 0, map));
    return b;
}
static DWORD WINAPI worker(void *a)
{
    struct worker *w = a; w->stack_base = (char *)((NT_TIB *)NtCurrentTeb())->StackBase;
    VkCommandPoolCreateInfo pc = { VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO, 0, 0, qfam };
    VkCommandPool pool; CK(vkCreateCommandPool(dev, &pc, 0, &pool));
    VkCommandBufferAllocateInfo ca = { VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO, 0, pool, VK_COMMAND_BUFFER_LEVEL_PRIMARY, 1 };
    VkCommandBuffer cb; CK(vkAllocateCommandBuffers(dev, &ca, &cb));
    VkFenceCreateInfo fc = { VK_STRUCTURE_TYPE_FENCE_CREATE_INFO }; VkFence f; CK(vkCreateFence(dev, &fc, 0, &f));
    VkDeviceMemory mem; unsigned *map; VkBuffer buf = make_buffer(NFILL * 64, &mem, (void **)&map);
    for (unsigned it = 0; !stop; it++) {
        CK(vkResetCommandPool(dev, pool, 0));
        VkCommandBufferBeginInfo bi = { VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO }; CK(vkBeginCommandBuffer(cb, &bi));
        for (int k = 0; k < 64; k++) {
            uint64_t in[28], got[28];
            for (int j = 0; j < 28; j++) in[j] = 0x9e3779b97f4a7c15ull * (((uint64_t)GetCurrentThreadId() << 32) + it * 1792ull + k * 28ull + j + 1);
            keep_probe((void *)vkCmdSetStencilReference, cb, VK_STENCIL_FACE_FRONT_BIT, k, in, got);
            if (memcmp(in, got, sizeof in)) InterlockedIncrement(&bad_regs);
            InterlockedIncrement(&probes);
        }
        for (int k = 0; k < NFILL; k++) vkCmdFillBuffer(cb, buf, k * 64, 64, it * NFILL + k);
        CK(vkEndCommandBuffer(cb));
        VkSubmitInfo si = { VK_STRUCTURE_TYPE_SUBMIT_INFO, 0, 0, 0, 0, 1, &cb };
        EnterCriticalSection(&qlock); CK(vkQueueSubmit(queue, 1, &si, f)); LeaveCriticalSection(&qlock);
        CK(vkWaitForFences(dev, 1, &f, VK_TRUE, 5000000000ull)); CK(vkResetFences(dev, 1, &f));
        for (int k = 0; k < NFILL; k++) if (map[k * 16] != it * NFILL + k || map[k * 16 + 15] != it * NFILL + k) InterlockedIncrement(&bad_words);
        VkDeviceMemory m2; VkBuffer b2 = make_buffer(4096, &m2, 0); vkDestroyBuffer(dev, b2, 0); vkFreeMemory(dev, m2, 0);
        InterlockedIncrement(&w->iters);
    }
    return 0;
}

/* a hang of the main thread's own Vulkan calls must end the test, not stall it */
static volatile LONG64 op_started;
static DWORD WINAPI watchdog(void *a)
{
    (void)a;
    for (;;) { Sleep(100); LONG64 t = op_started; if (t && (LONG64)GetTickCount64() - t > 2000) { say("FAIL calls made while a worker was paused hung\nSUMMARY total=%d fail=%d\n", ntotal + 1, nfail + 1); TerminateProcess(GetCurrentProcess(), 3); } }
}
static void calls_while_paused(void)
{
    op_started = (LONG64)GetTickCount64();
    VkFenceCreateInfo fc = { VK_STRUCTURE_TYPE_FENCE_CREATE_INFO }; VkFence f; CK(vkCreateFence(dev, &fc, 0, &f)); vkDestroyFence(dev, f, 0);
    VkCommandPoolCreateInfo pc = { VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO, 0, 0, qfam }; VkCommandPool p; CK(vkCreateCommandPool(dev, &pc, 0, &p)); vkDestroyCommandPool(dev, p, 0);
    VkDeviceMemory m; VkBuffer b = make_buffer(1 << 20, &m, 0); vkDestroyBuffer(dev, b, 0); vkFreeMemory(dev, m, 0);
    op_started = 0;
}
static int moved_within(volatile LONG *c, int ms) { LONG a = *c; for (int i = 0; i < ms / 2; i++) { if (*c != a) return 1; Sleep(2); } return *c != a; }

static void test_pause(int bridge)
{
    for (int i = 0; i < NW; i++) W[i].th = CreateThread(0, 0, worker, &W[i], 0, 0);
    for (int i = 0; i < NW; i++) CHECK(moved_within(&W[i].iters, 10000), "worker starts");
    CreateThread(0, 0, watchdog, 0, 0, 0);
    int rounds = 0, badctx = 0, badstack = 0, moved_paused = 0, stuck = 0;
    for (ULONGLONG end = GetTickCount64() + 20000; GetTickCount64() < end && !stuck; rounds++) {
        struct worker *w = &W[rand() % NW];
        Sleep(rand() % 7);
        if (SuspendThread(w->th) == (DWORD)-1) { stuck = 1; break; }
        CONTEXT c; memset(&c, 0, sizeof c); c.ContextFlags = CONTEXT_CONTROL | CONTEXT_INTEGER;
        if (!GetThreadContext(w->th, &c)) badctx++;
        else {
            HMODULE m = 0;
            if (!GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT, (LPCSTR)c.Rip, &m)) { if (!badctx++) say("note: Rip %p is in no module\n", (void *)c.Rip); }
            if (!((char *)c.Rsp < w->stack_base && (char *)c.Rsp > w->stack_base - (16 << 20))) { if (!badstack++) say("note: Rsp %p outside the stack below %p\n", (void *)c.Rsp, w->stack_base); }
        }
        if (!bridge) calls_while_paused();
        LONG a = w->iters; Sleep(20); if (w->iters != a) moved_paused++;
        ResumeThread(w->th);
        if (!moved_within(&w->iters, 1000)) { stuck = 1; say("note: worker %d did not move after ResumeThread (round %d)\n", (int)(w - W), rounds); }
    }
    say("pause: %d rounds\n", rounds);
    CHECK(rounds > 100, "enough pause rounds");
    CHECK(!badctx, "a paused thread's Rip is in a module");
    CHECK(!badstack, "a paused thread's Rsp is on its stack");
    CHECK(!moved_paused, "a paused worker does not move");
    CHECK(!stuck, "every resumed worker moves again");
    stop = 1;
    for (int i = 0; i < NW; i++) CHECK(WaitForSingleObject(W[i].th, 10000) == WAIT_OBJECT_0, "worker finishes");
    CHECK(!bad_words, "every word the GPU filled is right");
    say("registers: %ld probed calls, %ld changed\n", probes, bad_regs);
    CHECK(probes > 1000 && !bad_regs, "the registers Windows keeps come back unchanged from driver calls");
}

static volatile LONG self_step;
static DWORD WINAPI self_thread(void *a)
{
    (void)a; VkFenceCreateInfo fc = { VK_STRUCTURE_TYPE_FENCE_CREATE_INFO }; VkFence f; CK(vkCreateFence(dev, &fc, 0, &f));
    InterlockedExchange(&self_step, 1); SuspendThread(GetCurrentThread()); InterlockedExchange(&self_step, 2);
    vkDestroyFence(dev, f, 0); InterlockedExchange(&self_step, 3); return 0;
}
static void test_self(void)
{
    HANDLE t = CreateThread(0, 0, self_thread, 0, 0, 0);
    for (int i = 0; i < 1000 && self_step < 1; i++) Sleep(2);
    Sleep(100); CHECK(self_step == 1, "a self-suspended thread stays put");
    CHECK(ResumeThread(t) == 1, "its suspend count was 1");
    CHECK(WaitForSingleObject(t, 5000) == WAIT_OBJECT_0 && self_step == 3, "it finishes after resume");
}

static VkFence never; static volatile LONG in_wait;
static DWORD WINAPI wait_thread(void *a)
{
    InterlockedExchange(&in_wait, 1);
    vkWaitForFences(dev, 1, &never, VK_TRUE, (uint64_t)(UINT_PTR)a * 1000000ull);
    Sleep(INFINITE);   /* only a thread that was not terminated gets here */
    return 0;
}
static HANDLE start_waiter(unsigned ms)
{
    in_wait = 0; HANDLE t = CreateThread(0, 0, wait_thread, (void *)(UINT_PTR)ms, 0, 0);
    for (int i = 0; i < 1000 && !in_wait; i++) Sleep(2);
    Sleep(100);
    return t;
}
static void test_terminate(void)
{
    HANDLE t = start_waiter(500);
    CHECK(TerminateThread(t, 7), "TerminateThread");
    CHECK(WaitForSingleObject(t, 2000) == WAIT_OBJECT_0, "a thread terminated inside a driver wait ends when the wait returns");
}

/* still in its own code when ExitProcess marks it for termination (and past the half second the exit waits), then into a wait that never ends */
static DWORD WINAPI late_waiter(void *a)
{
    (void)a; InterlockedExchange(&in_wait, 1);
    for (ULONGLONG end = GetTickCount64() + 1500; GetTickCount64() < end; ) ;
    vkWaitForFences(dev, 1, &never, VK_TRUE, UINT64_MAX);
    return 0;
}
/* threads going in and out of the driver all the time, some inside it right when the exit stops waiting for them (about half a second) */
static DWORD WINAPI storm_worker(void *a)
{
    unsigned i = (unsigned)(UINT_PTR)a; InterlockedIncrement(&in_wait);
    for (unsigned r = 0; ; r++) {
        for (int k = 0; k < 2000; k++) vkGetFenceStatus(dev, never);
        if (i & 1) vkWaitForFences(dev, 1, &never, VK_TRUE, (500 + (r * 137 + i * 53) % 400) * 1000000ull);
    }
    return 0;
}
static LONG CALLBACK veh(EXCEPTION_POINTERS *e) { (void)e; say("VEH RAN\n"); return EXCEPTION_CONTINUE_SEARCH; }

int main(int argc, char **argv)
{
    const char *mode = argc > 2 ? argv[2] : "";
    out = fopen(argc > 1 ? argv[1] : "C:\\res.txt", "w"); if (!out) return 2;
    InitializeCriticalSection(&qlock);
    HMODULE vk = LoadLibraryA("vulkan-1.dll"); if (!vk) { say("FAIL no vulkan-1.dll\nSUMMARY total=1 fail=1\n"); return 2; }
    PFN_vkGetInstanceProcAddr gipa = (void *)GetProcAddress(vk, "vkGetInstanceProcAddr");
    PFN_vkCreateInstance create = (void *)gipa(0, "vkCreateInstance");
    VkApplicationInfo ai = { VK_STRUCTURE_TYPE_APPLICATION_INFO, 0, "vkd_threads", 1, "nekont", 1, VK_API_VERSION_1_1 };
    VkInstanceCreateInfo ic = { VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO, 0, 0, &ai }; VkInstance inst; CK(create(&ic, 0, &inst));
#define LOAD(n) n = (PFN_##n)gipa(inst, #n); if (!n) { say("FAIL no %s\nSUMMARY total=1 fail=1\n", #n); return 2; }
    INST_FNS(LOAD)
    uint32_t n = 8; VkPhysicalDevice pds[8], pd = 0; vkEnumeratePhysicalDevices(inst, &n, pds);
    for (uint32_t i = 0; i < n; i++) { VkPhysicalDeviceProperties p; vkGetPhysicalDeviceProperties(pds[i], &p); if (p.deviceType == VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU && !pd) pd = pds[i]; }
    if (!pd) pd = pds[0];
    uint32_t qn = 16; VkQueueFamilyProperties qf[16]; vkGetPhysicalDeviceQueueFamilyProperties(pd, &qn, qf);
    for (qfam = 0; qfam < (int)qn && !(qf[qfam].queueFlags & VK_QUEUE_GRAPHICS_BIT); qfam++) ;
    float prio = 1; VkDeviceQueueCreateInfo qc = { VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO, 0, 0, qfam, 1, &prio };
    VkDeviceCreateInfo dc = { VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO, 0, 0, 1, &qc }; CK(vkCreateDevice(pd, &dc, 0, &dev));
    vkGetDeviceQueue(dev, qfam, 0, &queue);
    VkPhysicalDeviceMemoryProperties mp; vkGetPhysicalDeviceMemoryProperties(pd, &mp);
    VkMemoryPropertyFlags want = VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;
    for (memtype_hv = 0; memtype_hv < (int)mp.memoryTypeCount && (mp.memoryTypes[memtype_hv].propertyFlags & want) != want; memtype_hv++) ;

    if (!strcmp(mode, "crash")) {
        AddVectoredExceptionHandler(1, veh);
        say("calling the driver with a bad handle\n");
        VkMemoryRequirements mr; vkGetBufferMemoryRequirements(dev, (VkBuffer)0x10, &mr);
        say("FAIL the call returned\n"); return 1;
    }
    if (!strcmp(mode, "exitstorm")) {
        VkFenceCreateInfo fc3 = { VK_STRUCTURE_TYPE_FENCE_CREATE_INFO }; CK(vkCreateFence(dev, &fc3, 0, &never));
        for (int i = 0; i < 12; i++) CreateThread(0, 0, storm_worker, (void *)(UINT_PTR)i, 0, 0);
        for (int i = 0; i < 1000 && in_wait < 12; i++) Sleep(2);
        Sleep(50 + GetTickCount() % 400);
        say("SUMMARY total=1 fail=0\n"); fclose(out);
        ExitProcess(0);
    }
    if (!strcmp(mode, "exitrace")) {
        VkFenceCreateInfo fc2 = { VK_STRUCTURE_TYPE_FENCE_CREATE_INFO }; CK(vkCreateFence(dev, &fc2, 0, &never));
        CreateThread(0, 0, late_waiter, 0, 0, 0); for (int i = 0; i < 1000 && !in_wait; i++) Sleep(2);
        Sleep(100);
        say("SUMMARY total=1 fail=0\n"); fclose(out);
        ExitProcess(0);
    }
    test_pause(!strcmp(mode, "bridge"));
    test_self();
    VkFenceCreateInfo fc = { VK_STRUCTURE_TYPE_FENCE_CREATE_INFO }; CK(vkCreateFence(dev, &fc, 0, &never));
    test_terminate();
    start_waiter(10000);
    say("SUMMARY total=%d fail=%d\n", ntotal, nfail);
    fclose(out);
    ExitProcess(nfail != 0);   /* with a thread in a 10 s wait */
}
