/* vkmt.exe - GPU bridge test (ours): many threads record command buffers and update descriptor sets at the same time.
   usage: vkmt.exe <result-file> [threads=8] [iters=200] [churn]
   Each thread owns a command pool, a descriptor pool, a descriptor-set array and a fence. Each iteration it resets its descriptor pool (set
   ids are released and reused while other threads allocate), allocates 256 sets, points each set's binding 1 at a source word holding a value
   unique to (thread, iteration, k), records 256 bind / push-constant / dispatch commands, submits under the application's own lock (a queue
   is externally synchronized), waits on its fence and compares all 256 results. A command that is lost, corrupted or replayed out of order
   shows up as a wrong word. churn: every iteration runs on a new thread that exits afterwards.
   Build: gpu/build-nekovk.sh */
#define VK_NO_PROTOTYPES
#include <windows.h>
#include <vulkan/vulkan.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "vkmt_spv.h"

#define SETS 256
#define MAXT 32
#define INST_FNS(X) X(vkEnumeratePhysicalDevices) X(vkGetPhysicalDeviceProperties) X(vkGetPhysicalDeviceQueueFamilyProperties) X(vkCreateDevice) \
    X(vkGetDeviceQueue) X(vkCreateBuffer) X(vkGetBufferMemoryRequirements) X(vkGetPhysicalDeviceMemoryProperties) X(vkAllocateMemory) \
    X(vkBindBufferMemory) X(vkMapMemory) X(vkCreateShaderModule) X(vkCreateDescriptorSetLayout) X(vkCreatePipelineLayout) \
    X(vkCreateComputePipelines) X(vkCreateDescriptorPool) X(vkResetDescriptorPool) X(vkAllocateDescriptorSets) X(vkUpdateDescriptorSets) \
    X(vkCreateCommandPool) X(vkAllocateCommandBuffers) X(vkResetCommandPool) X(vkBeginCommandBuffer) X(vkCmdBindPipeline) \
    X(vkCmdBindDescriptorSets) X(vkCmdPushConstants) X(vkCmdDispatch) X(vkCmdPipelineBarrier) X(vkEndCommandBuffer) X(vkCreateFence) \
    X(vkResetFences) X(vkQueueSubmit) X(vkWaitForFences) X(vkDeviceWaitIdle)
#define DECL(n) static PFN_##n n;
INST_FNS(DECL)
#define CK(x) do { VkResult r_ = (x); if (r_) { fail(#x, r_); } } while (0)
static const char *out_path;
static void fail(const char *what, int r) { FILE *o = fopen(out_path, "w"); if (o) { fprintf(o, "SUMMARY FAIL %s = %d\n", what, r); fclose(o); } ExitProcess(2); }

static VkDevice dev; static VkQueue queue; static CRITICAL_SECTION qlock;
static VkPipeline pipe; static VkPipelineLayout playout; static VkDescriptorSetLayout slayout;
static VkBuffer srcbuf, resbuf; static unsigned char *srcmap; static volatile unsigned *resmap; static VkDeviceSize align;
static volatile LONG mismatches, checked;
static int work;   /* diagnostic: CPU work of the application's own between Vulkan calls (VKMT_WORK); on the thread's stack, so the threads share nothing */
static void app_work(void) { volatile unsigned sink = 0; for (int i = 0; i < work; i++) sink += i; }
struct slot { VkCommandPool cpool; VkCommandBuffer cb; VkDescriptorPool dpool; VkFence fence; int t, iters, first; };

static void iteration(struct slot *s, int iter)
{
    CK(vkResetDescriptorPool(dev, s->dpool, 0));
    VkDescriptorSetLayout lays[SETS]; VkDescriptorSet sets[SETS];
    for (int k = 0; k < SETS; k++) lays[k] = slayout;
    VkDescriptorSetAllocateInfo ai = { VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO, 0, s->dpool, SETS, lays };
    CK(vkAllocateDescriptorSets(dev, &ai, sets));
    for (int k = 0; k < SETS; k++) {
        unsigned slotno = s->t * SETS + k, value = ((unsigned)(s->t + 1) << 24) | ((unsigned)(iter & 0xffff) << 8) | (unsigned)k;
        memcpy(srcmap + (size_t)(slotno * align), &value, 4); resmap[slotno] = 0xdeadbeefu;
        VkDescriptorBufferInfo bi[2] = { { resbuf, 0, VK_WHOLE_SIZE }, { srcbuf, slotno * align, 4 } };
        VkWriteDescriptorSet w[2];
        for (int b = 0; b < 2; b++) w[b] = (VkWriteDescriptorSet){ VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, 0, sets[k], b, 0, 1, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 0, &bi[b], 0 };
        vkUpdateDescriptorSets(dev, 2, w, 0, 0);
        app_work();
    }
    CK(vkResetCommandPool(dev, s->cpool, 0));
    VkCommandBufferBeginInfo bgi = { VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO, 0, VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT, 0 };
    CK(vkBeginCommandBuffer(s->cb, &bgi));
    vkCmdBindPipeline(s->cb, VK_PIPELINE_BIND_POINT_COMPUTE, pipe);
    for (int k = 0; k < SETS; k++) {
        unsigned slotno = s->t * SETS + k;
        vkCmdBindDescriptorSets(s->cb, VK_PIPELINE_BIND_POINT_COMPUTE, playout, 0, 1, &sets[k], 0, 0);
        vkCmdPushConstants(s->cb, playout, VK_SHADER_STAGE_COMPUTE_BIT, 0, 4, &slotno);
        vkCmdDispatch(s->cb, 1, 1, 1);
        app_work();
    }
    VkMemoryBarrier mb = { VK_STRUCTURE_TYPE_MEMORY_BARRIER, 0, VK_ACCESS_SHADER_WRITE_BIT, VK_ACCESS_HOST_READ_BIT };
    vkCmdPipelineBarrier(s->cb, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_HOST_BIT, 0, 1, &mb, 0, 0, 0, 0);
    CK(vkEndCommandBuffer(s->cb));
    CK(vkResetFences(dev, 1, &s->fence));
    VkSubmitInfo si = { VK_STRUCTURE_TYPE_SUBMIT_INFO, 0, 0, 0, 0, 1, &s->cb, 0, 0 };
    EnterCriticalSection(&qlock); VkResult sr = vkQueueSubmit(queue, 1, &si, s->fence); LeaveCriticalSection(&qlock);
    CK(sr);
    CK(vkWaitForFences(dev, 1, &s->fence, VK_TRUE, 10000000000ull));
    for (int k = 0; k < SETS; k++) {
        unsigned slotno = s->t * SETS + k, value = ((unsigned)(s->t + 1) << 24) | ((unsigned)(iter & 0xffff) << 8) | (unsigned)k;
        if (resmap[slotno] != value) InterlockedIncrement(&mismatches);
        InterlockedIncrement(&checked);
    }
}
static DWORD WINAPI run_thread(void *p) { struct slot *s = p; for (int i = 0; i < s->iters; i++) iteration(s, s->first + i); return 0; }

static int host_type(const VkPhysicalDeviceMemoryProperties *mp, unsigned bits)
{
    const VkMemoryPropertyFlags want = VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;
    for (unsigned i = 0; i < mp->memoryTypeCount; i++) if ((bits & (1u << i)) && (mp->memoryTypes[i].propertyFlags & want) == want) return (int)i;
    return -1;
}
static void *host_buffer(const VkPhysicalDeviceMemoryProperties *mp, VkDeviceSize size, VkBuffer *buf)
{
    VkBufferCreateInfo bc = { VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, 0, 0, size, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT, VK_SHARING_MODE_EXCLUSIVE, 0, 0 };
    CK(vkCreateBuffer(dev, &bc, 0, buf));
    VkMemoryRequirements mr; vkGetBufferMemoryRequirements(dev, *buf, &mr);
    int mt = host_type(mp, mr.memoryTypeBits); if (mt < 0) fail("no host-visible memory type", -1);
    VkMemoryAllocateInfo ma = { VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, 0, mr.size, (unsigned)mt };
    VkDeviceMemory mem; void *p; CK(vkAllocateMemory(dev, &ma, 0, &mem)); CK(vkBindBufferMemory(dev, *buf, mem, 0)); CK(vkMapMemory(dev, mem, 0, VK_WHOLE_SIZE, 0, &p));
    return p;
}
static unsigned private_mb(void)   /* committed private memory, from a walk of the address space */
{
    unsigned long long sum = 0; MEMORY_BASIC_INFORMATION m;
    for (char *p = 0; VirtualQuery(p, &m, sizeof m) == sizeof m; ) {
        if (m.State == MEM_COMMIT && m.Type == MEM_PRIVATE) sum += m.RegionSize;
        char *next = (char *)m.BaseAddress + m.RegionSize; if (next <= p) break; p = next;
    }
    return (unsigned)(sum >> 20);
}

int main(int argc, char **argv)
{
    out_path = argc > 1 ? argv[1] : "C:\\vkmt.txt";
    int nt = argc > 2 ? atoi(argv[2]) : 8, iters = argc > 3 ? atoi(argv[3]) : 200, churn = argc > 4 && !strcmp(argv[4], "churn");
    if (nt < 1 || nt > MAXT) nt = 8;
    { char b[16]; if (GetEnvironmentVariableA("VKMT_WORK", b, sizeof b) > 0) work = atoi(b); }
    HMODULE vk = LoadLibraryA("vulkan-1.dll"); if (!vk) fail("LoadLibrary vulkan-1.dll", -1);
    PFN_vkGetInstanceProcAddr gipa = (PFN_vkGetInstanceProcAddr)(void *)GetProcAddress(vk, "vkGetInstanceProcAddr");
    PFN_vkCreateInstance mkinst = (PFN_vkCreateInstance)gipa(0, "vkCreateInstance");
    VkApplicationInfo app = { VK_STRUCTURE_TYPE_APPLICATION_INFO, 0, "vkmt", 1, "nekont", 1, VK_API_VERSION_1_1 };
    VkInstanceCreateInfo ic = { VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO, 0, 0, &app, 0, 0, 0, 0 };
    VkInstance inst; CK(mkinst(&ic, 0, &inst));
#define LOAD(n) n = (PFN_##n)gipa(inst, #n); if (!n) fail("missing " #n, -1);
    INST_FNS(LOAD)
    uint32_t npd = 8; VkPhysicalDevice pds[8]; CK(vkEnumeratePhysicalDevices(inst, &npd, pds));
    VkPhysicalDevice pd = pds[0]; VkPhysicalDeviceProperties prop;
    for (uint32_t i = 0; i < npd; i++) { vkGetPhysicalDeviceProperties(pds[i], &prop); if (prop.deviceType == VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU) { pd = pds[i]; break; } }
    vkGetPhysicalDeviceProperties(pd, &prop);
    align = prop.limits.minStorageBufferOffsetAlignment; if (align < 4) align = 4;
    uint32_t nq = 16; VkQueueFamilyProperties qf[16]; vkGetPhysicalDeviceQueueFamilyProperties(pd, &nq, qf);
    uint32_t fam = 0; while (fam < nq && !(qf[fam].queueFlags & VK_QUEUE_COMPUTE_BIT)) fam++;
    float prio = 1; VkDeviceQueueCreateInfo qc = { VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO, 0, 0, fam, 1, &prio };
    VkDeviceCreateInfo dc = { VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO, 0, 0, 1, &qc, 0, 0, 0, 0, 0 };
    CK(vkCreateDevice(pd, &dc, 0, &dev)); vkGetDeviceQueue(dev, fam, 0, &queue); InitializeCriticalSection(&qlock);
    VkPhysicalDeviceMemoryProperties mp; vkGetPhysicalDeviceMemoryProperties(pd, &mp);
    srcmap = host_buffer(&mp, (VkDeviceSize)MAXT * SETS * align, &srcbuf);
    resmap = host_buffer(&mp, (VkDeviceSize)MAXT * SETS * 4, &resbuf);

    VkShaderModuleCreateInfo sm = { VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO, 0, 0, sizeof vkmt_spv, vkmt_spv };
    VkShaderModule mod; CK(vkCreateShaderModule(dev, &sm, 0, &mod));
    VkDescriptorSetLayoutBinding lb[2] = { { 0, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT, 0 }, { 1, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT, 0 } };
    VkDescriptorSetLayoutCreateInfo lc = { VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO, 0, 0, 2, lb };
    CK(vkCreateDescriptorSetLayout(dev, &lc, 0, &slayout));
    VkPushConstantRange pr = { VK_SHADER_STAGE_COMPUTE_BIT, 0, 4 };
    VkPipelineLayoutCreateInfo pl = { VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO, 0, 0, 1, &slayout, 1, &pr };
    CK(vkCreatePipelineLayout(dev, &pl, 0, &playout));
    VkComputePipelineCreateInfo cp = { VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO, 0, 0,
        { VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, 0, 0, VK_SHADER_STAGE_COMPUTE_BIT, mod, "main", 0 }, playout, 0, 0 };
    CK(vkCreateComputePipelines(dev, 0, 1, &cp, 0, &pipe));

    static struct slot slots[MAXT];
    for (int t = 0; t < nt; t++) {
        struct slot *s = &slots[t]; s->t = t;
        VkCommandPoolCreateInfo pc = { VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO, 0, 0, fam }; CK(vkCreateCommandPool(dev, &pc, 0, &s->cpool));
        VkCommandBufferAllocateInfo ca = { VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO, 0, s->cpool, VK_COMMAND_BUFFER_LEVEL_PRIMARY, 1 }; CK(vkAllocateCommandBuffers(dev, &ca, &s->cb));
        VkDescriptorPoolSize ps = { VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, SETS * 2 };
        VkDescriptorPoolCreateInfo dp = { VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO, 0, 0, SETS, 1, &ps }; CK(vkCreateDescriptorPool(dev, &dp, 0, &s->dpool));
        VkFenceCreateInfo fc = { VK_STRUCTURE_TYPE_FENCE_CREATE_INFO, 0, 0 }; CK(vkCreateFence(dev, &fc, 0, &s->fence));
    }
    DWORD t0 = GetTickCount(); HANDLE th[MAXT];
    for (int round = 0; round < (churn ? iters : 1); round++) {
        for (int t = 0; t < nt; t++) { slots[t].iters = churn ? 1 : iters; slots[t].first = churn ? round : 0; th[t] = CreateThread(0, 0, run_thread, &slots[t], 0, 0); }
        WaitForMultipleObjects(nt, th, TRUE, INFINITE);
        for (int t = 0; t < nt; t++) CloseHandle(th[t]);
    }
    DWORD ms = GetTickCount() - t0;
    CK(vkDeviceWaitIdle(dev));
    FILE *o = fopen(out_path, "w"); if (!o) return 3;
    fprintf(o, "SUMMARY threads=%d iters=%d checked=%ld mismatches=%ld", nt, iters, checked, mismatches);
    if (churn) fprintf(o, " privmb=%u", private_mb());
    fprintf(o, "\nms=%lu\n", ms); fclose(o);
    ExitProcess(mismatches || checked != (long)nt * iters * SETS ? 1 : 0);
}
