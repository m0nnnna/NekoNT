/* vkd_mem.exe - direct driver calls (ours): mapped GPU memory is the driver's own mapping in this process. Windows memory operations must not
   release or replace it, VirtualQuery must not call it free, and ordinary allocations must never land on it.
   usage: vkd_mem.exe <result-file>     Build: gpu/build-nekovk.sh */
#define VK_NO_PROTOTYPES
#include <windows.h>
#include <vulkan/vulkan.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#define FNS(X) X(vkEnumeratePhysicalDevices) X(vkGetPhysicalDeviceProperties) X(vkGetPhysicalDeviceQueueFamilyProperties) X(vkCreateDevice) \
    X(vkGetDeviceQueue) X(vkCreateBuffer) X(vkGetBufferMemoryRequirements) X(vkGetPhysicalDeviceMemoryProperties) X(vkAllocateMemory) X(vkBindBufferMemory) \
    X(vkMapMemory) X(vkCreateCommandPool) X(vkAllocateCommandBuffers) X(vkResetCommandPool) X(vkBeginCommandBuffer) X(vkCmdCopyBuffer) X(vkEndCommandBuffer) \
    X(vkQueueSubmit) X(vkQueueWaitIdle)
#define DECL(n) static PFN_##n n;
FNS(DECL)
static FILE *out; static int ntotal, nfail;
static void say(const char *f, ...) { va_list a; va_start(a, f); vfprintf(out, f, a); va_end(a); fflush(out); va_start(a, f); vprintf(f, a); va_end(a); fflush(stdout); }
#define CHECK(x, ...) do { ntotal++; if (!(x)) { nfail++; say("FAIL line %d: ", __LINE__); say(__VA_ARGS__); say("\n"); } } while (0)
#define CK(x) do { VkResult r_ = (x); if (r_) { say("FAIL %s = %d\nSUMMARY total=1 fail=1\n", #x, r_); ExitProcess(2); } } while (0)
#define SIZE (1 << 20)
static VkDevice dev; static VkQueue queue; static VkCommandPool pool; static VkCommandBuffer cb;
static VkBuffer buffer(int type, void **map)
{
    VkBufferCreateInfo bc = { VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, 0, 0, SIZE, VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT };
    VkBuffer b; CK(vkCreateBuffer(dev, &bc, 0, &b));
    VkMemoryRequirements mr; vkGetBufferMemoryRequirements(dev, b, &mr);
    VkMemoryAllocateInfo ma = { VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, 0, mr.size, type }; VkDeviceMemory m; CK(vkAllocateMemory(dev, &ma, 0, &m));
    CK(vkBindBufferMemory(dev, b, m, 0)); CK(vkMapMemory(dev, m, 0, VK_WHOLE_SIZE, 0, map));
    return b;
}
/* 1: the mapping still reads back as the pattern. Read directly (ReadProcessMemory cannot read a graphics card's own memory): were the
   mapping gone, the program would crash here, and the last call printed is the one that took it */
static int intact(const unsigned char *p)
{
    const volatile unsigned char *v = p;
    for (int i = 0; i < SIZE; i += 509) if (v[i] != (unsigned char)(i * 7)) return 0;
    return 1;
}
#define REFUSED(call) do { say("  %s\n", #call); int ok_ = !(call); CHECK(ok_, "%s succeeded on a driver mapping", #call); \
    if (!intact(p)) { CHECK(0, "the mapping is gone after %s", #call); say("SUMMARY total=%d fail=%d\n", ntotal, nfail); ExitProcess(1); } } while (0)

static void one_type(int type, const char *what, VkBuffer dst, volatile unsigned char *dstmap)
{
    unsigned char *p; VkBuffer src = buffer(type, (void **)&p);
    for (int i = 0; i < SIZE; i++) p[i] = (unsigned char)(i * 7);
    say("%s (type %d): mapped at %p\n", what, type, p);
    REFUSED(VirtualFree(p, 4096, MEM_DECOMMIT));
    REFUSED(VirtualFree(p, 0, MEM_RELEASE));
    REFUSED(VirtualFree(p, 4096, MEM_RELEASE));
    REFUSED(VirtualFree(p + 4096, 8192, MEM_DECOMMIT));
    REFUSED(VirtualAlloc(p, 4096, MEM_RESERVE, PAGE_READWRITE));
    REFUSED(VirtualAlloc(p, 4096, MEM_COMMIT, PAGE_READWRITE));
    REFUSED(VirtualAlloc(p, 4096, MEM_RESET, PAGE_READWRITE));
    REFUSED(UnmapViewOfFile(p));
    MEMORY_BASIC_INFORMATION mi; CHECK(VirtualQuery(p, &mi, sizeof mi) == sizeof mi && mi.State != MEM_FREE, "VirtualQuery calls the mapping free");
    p[12345] ^= 0xff; CHECK(p[12345] == (unsigned char)~(unsigned char)(12345 * 7), "the mapping is writable"); p[12345] ^= 0xff;
    /* the GPU still reads what the CPU wrote */
    memset((void *)dstmap, 0, SIZE);
    CK(vkResetCommandPool(dev, pool, 0)); VkCommandBufferBeginInfo bi = { VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO }; CK(vkBeginCommandBuffer(cb, &bi));
    VkBufferCopy rg = { 0, 0, SIZE }; vkCmdCopyBuffer(cb, src, dst, 1, &rg); CK(vkEndCommandBuffer(cb));
    VkSubmitInfo si = { VK_STRUCTURE_TYPE_SUBMIT_INFO, 0, 0, 0, 0, 1, &cb }; CK(vkQueueSubmit(queue, 1, &si, 0)); CK(vkQueueWaitIdle(queue));
    int bad = 0; for (int i = 0; i < SIZE; i += 509) if (dstmap[i] != (unsigned char)(i * 7)) bad++;
    CHECK(!bad, "a GPU copy from the mapping reads %d wrong bytes", bad);
    /* ordinary allocations never land on it */
    static void *a[64]; int overlap = 0, failed = 0;
    for (int i = 0; i < 2000; i++) {
        int k = rand() % 64; if (a[k]) { if (!VirtualFree(a[k], 0, MEM_RELEASE)) failed++; a[k] = 0; continue; }
        SIZE_T n = (SIZE_T)4096 << (rand() % 15); a[k] = VirtualAlloc(0, n, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
        if (!a[k]) { failed++; continue; }
        if ((unsigned char *)a[k] < p + SIZE && (unsigned char *)a[k] + n > p) overlap++;
        *(volatile char *)a[k] = 1;
    }
    for (int k = 0; k < 64; k++) if (a[k]) { if (!VirtualFree(a[k], 0, MEM_RELEASE)) failed++; a[k] = 0; }
    CHECK(!overlap, "%d allocations overlap the mapping", overlap);
    CHECK(!failed, "%d ordinary VirtualAlloc / VirtualFree calls failed", failed);
    CHECK(intact(p), "the mapping is intact after the allocation churn");
}

int main(int argc, char **argv)
{
    out = fopen(argc > 1 ? argv[1] : "C:\\res.txt", "w"); if (!out) return 2;
    HMODULE vk = LoadLibraryA("vulkan-1.dll"); if (!vk) { say("FAIL no vulkan-1.dll\nSUMMARY total=1 fail=1\n"); return 2; }
    PFN_vkGetInstanceProcAddr gipa = (void *)GetProcAddress(vk, "vkGetInstanceProcAddr");
    PFN_vkCreateInstance create = (void *)gipa(0, "vkCreateInstance");
    VkApplicationInfo ai = { VK_STRUCTURE_TYPE_APPLICATION_INFO, 0, "vkd_mem", 1, "nekont", 1, VK_API_VERSION_1_1 };
    VkInstanceCreateInfo ic = { VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO, 0, 0, &ai }; VkInstance inst; CK(create(&ic, 0, &inst));
#define LOAD(n) n = (PFN_##n)gipa(inst, #n); if (!n) { say("FAIL no %s\nSUMMARY total=1 fail=1\n", #n); return 2; }
    FNS(LOAD)
    uint32_t n = 8; VkPhysicalDevice pds[8], pd = 0; vkEnumeratePhysicalDevices(inst, &n, pds);
    for (uint32_t i = 0; i < n; i++) { VkPhysicalDeviceProperties pp; vkGetPhysicalDeviceProperties(pds[i], &pp); if (pp.deviceType == VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU && !pd) pd = pds[i]; }
    if (!pd) pd = pds[0];
    uint32_t qn = 16, q; VkQueueFamilyProperties qf[16]; vkGetPhysicalDeviceQueueFamilyProperties(pd, &qn, qf);
    for (q = 0; q < qn && !(qf[q].queueFlags & VK_QUEUE_GRAPHICS_BIT); q++) ;
    float prio = 1; VkDeviceQueueCreateInfo qc = { VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO, 0, 0, q, 1, &prio };
    VkDeviceCreateInfo dc = { VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO, 0, 0, 1, &qc }; CK(vkCreateDevice(pd, &dc, 0, &dev));
    vkGetDeviceQueue(dev, q, 0, &queue);
    VkCommandPoolCreateInfo pc = { VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO, 0, 0, q }; CK(vkCreateCommandPool(dev, &pc, 0, &pool));
    VkCommandBufferAllocateInfo ca = { VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO, 0, pool, VK_COMMAND_BUFFER_LEVEL_PRIMARY, 1 }; CK(vkAllocateCommandBuffers(dev, &ca, &cb));
    VkPhysicalDeviceMemoryProperties mp; vkGetPhysicalDeviceMemoryProperties(pd, &mp);
    const VkMemoryPropertyFlags hv = VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;
    int sys = -1, bar = -1;
    for (int i = 0; i < (int)mp.memoryTypeCount; i++) if ((mp.memoryTypes[i].propertyFlags & hv) == hv) {
        if (mp.memoryTypes[i].propertyFlags & VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT) { if (bar < 0) bar = i; } else if (sys < 0) sys = i; }
    CHECK(sys >= 0, "a system memory type");
    volatile unsigned char *dstmap; VkBuffer dst = buffer(sys, (void **)&dstmap);
    one_type(sys, "system memory", dst, dstmap);
    if (bar >= 0) one_type(bar, "device-local memory", dst, dstmap); else say("note: no device-local host-visible type\n");
    say("SUMMARY total=%d fail=%d\n", ntotal, nfail);
    return nfail != 0;
}
