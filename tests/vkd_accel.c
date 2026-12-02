/* vkd_accel.exe - direct driver calls (ours): VK_KHR_acceleration_structure, which the bridge cannot carry (its build commands take pointers to
   pointers) but a program in the direct driver's own address space can use. D3D12 reports DXR 1.1 only with it, and World of Warcraft picks its
   SM6 shaders only then. Checks that the extension is listed, that the commands resolve, and that a bottom-level structure is sized, built on the GPU
   (vkCmdBuildAccelerationStructuresKHR with ppBuildRangeInfos) and has a device address.
   usage: vkd_accel.exe <result-file>     Build: gpu/build-nekovk.sh     Run: DIRECT=1 tests/gpu_regress.sh (bridge: reports NOT LISTED) */
#define VK_NO_PROTOTYPES
#include <windows.h>
#include <vulkan/vulkan.h>
#include <stdarg.h>
#include <stdio.h>
#include <string.h>
#define FNS(X) X(vkEnumeratePhysicalDevices) X(vkGetPhysicalDeviceProperties) X(vkGetPhysicalDeviceQueueFamilyProperties) X(vkCreateDevice) \
    X(vkGetDeviceProcAddr) X(vkEnumerateDeviceExtensionProperties) X(vkGetPhysicalDeviceFeatures2) X(vkGetPhysicalDeviceMemoryProperties)
#define DFNS(X) X(vkGetDeviceQueue) X(vkCreateBuffer) X(vkGetBufferMemoryRequirements) X(vkAllocateMemory) X(vkBindBufferMemory) X(vkMapMemory) \
    X(vkGetBufferDeviceAddress) X(vkCreateCommandPool) X(vkAllocateCommandBuffers) X(vkBeginCommandBuffer) X(vkEndCommandBuffer) X(vkQueueSubmit) \
    X(vkQueueWaitIdle) X(vkGetAccelerationStructureBuildSizesKHR) X(vkCreateAccelerationStructureKHR) X(vkDestroyAccelerationStructureKHR) \
    X(vkCmdBuildAccelerationStructuresKHR) X(vkGetAccelerationStructureDeviceAddressKHR)
#define DECL(n) static PFN_##n n;
FNS(DECL) DFNS(DECL)
static FILE *out; static int ntotal, nfail;
static void say(const char *f, ...) { va_list a; va_start(a, f); vfprintf(out, f, a); va_end(a); fflush(out); va_start(a, f); vprintf(f, a); va_end(a); fflush(stdout); }
#define CHECK(x, ...) do { ntotal++; if (!(x)) { nfail++; say("FAIL line %d: ", __LINE__); say(__VA_ARGS__); say("\n"); } } while (0)
#define CK(x) do { VkResult r_ = (x); if (r_) { say("FAIL %s = %d\nSUMMARY total=%d fail=%d\n", #x, r_, ntotal + 1, nfail + 1); ExitProcess(2); } } while (0)
static VkDevice dev; static VkPhysicalDeviceMemoryProperties mp;
static VkBuffer buffer(VkDeviceSize size, VkBufferUsageFlags usage, void **map)
{
    VkBufferCreateInfo bc = { VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, 0, 0, size, usage | VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT }; VkBuffer b; CK(vkCreateBuffer(dev, &bc, 0, &b));
    VkMemoryRequirements mr; vkGetBufferMemoryRequirements(dev, b, &mr);
    const VkMemoryPropertyFlags hv = VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT; uint32_t t = 99;
    for (uint32_t i = 0; i < mp.memoryTypeCount; i++) if ((mr.memoryTypeBits & (1u << i)) && (mp.memoryTypes[i].propertyFlags & hv) == hv) { t = i; break; }
    if (t == 99) { say("FAIL no host-visible memory type\nSUMMARY total=%d fail=%d\n", ntotal + 1, nfail + 1); ExitProcess(2); }
    VkMemoryAllocateFlagsInfo fi = { VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_FLAGS_INFO, 0, VK_MEMORY_ALLOCATE_DEVICE_ADDRESS_BIT };
    VkMemoryAllocateInfo ma = { VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, &fi, mr.size, t }; VkDeviceMemory m; CK(vkAllocateMemory(dev, &ma, 0, &m));
    CK(vkBindBufferMemory(dev, b, m, 0)); if (map) CK(vkMapMemory(dev, m, 0, VK_WHOLE_SIZE, 0, map));
    return b;
}
static VkDeviceAddress addr(VkBuffer b) { VkBufferDeviceAddressInfo i = { VK_STRUCTURE_TYPE_BUFFER_DEVICE_ADDRESS_INFO, 0, b }; return vkGetBufferDeviceAddress(dev, &i); }

int main(int argc, char **argv)
{
    out = fopen(argc > 1 ? argv[1] : "C:\\res.txt", "w"); if (!out) return 2;
    HMODULE vk = LoadLibraryA("vulkan-1.dll"); if (!vk) { say("FAIL no vulkan-1.dll\nSUMMARY total=1 fail=1\n"); return 2; }
    PFN_vkGetInstanceProcAddr gipa = (void *)GetProcAddress(vk, "vkGetInstanceProcAddr");
    PFN_vkCreateInstance create = (void *)gipa(0, "vkCreateInstance");
    VkApplicationInfo ai = { VK_STRUCTURE_TYPE_APPLICATION_INFO, 0, "vkd_accel", 1, "nekont", 1, VK_API_VERSION_1_3 };
    VkInstanceCreateInfo ic = { VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO, 0, 0, &ai }; VkInstance inst; CK(create(&ic, 0, &inst));
#define LOAD(n) n = (PFN_##n)gipa(inst, #n); if (!n) { say("FAIL no %s\nSUMMARY total=1 fail=1\n", #n); return 2; }
    FNS(LOAD)
    uint32_t n = 8; VkPhysicalDevice pds[8], pd = 0; vkEnumeratePhysicalDevices(inst, &n, pds);
    for (uint32_t i = 0; i < n; i++) { VkPhysicalDeviceProperties pp; vkGetPhysicalDeviceProperties(pds[i], &pp); if (pp.deviceType == VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU && !pd) pd = pds[i]; }
    if (!pd) pd = pds[0];
    /* listed? */
    uint32_t ne = 0; vkEnumerateDeviceExtensionProperties(pd, 0, &ne, 0); VkExtensionProperties *ex = calloc(ne + 1, sizeof *ex); vkEnumerateDeviceExtensionProperties(pd, 0, &ne, ex);
    int listed = 0; for (uint32_t i = 0; i < ne; i++) if (!strcmp(ex[i].extensionName, VK_KHR_ACCELERATION_STRUCTURE_EXTENSION_NAME)) listed = 1;
    CHECK(listed, "VK_KHR_acceleration_structure is not listed (NOT LISTED: the bridge, or a host without it)");
    if (!listed) { say("SUMMARY total=%d fail=%d\n", ntotal, nfail); return 1; }
    /* the features the host offers */
    VkPhysicalDeviceAccelerationStructureFeaturesKHR af = { VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ACCELERATION_STRUCTURE_FEATURES_KHR };
    VkPhysicalDeviceVulkan12Features f12 = { VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES, &af };
    VkPhysicalDeviceFeatures2 f2 = { VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2, &f12 }; vkGetPhysicalDeviceFeatures2(pd, &f2);
    CHECK(af.accelerationStructure, "the host reports no accelerationStructure feature through the chain");
    CHECK(f12.bufferDeviceAddress, "the host reports no bufferDeviceAddress");
    uint32_t qn = 16, q; VkQueueFamilyProperties qf[16]; vkGetPhysicalDeviceQueueFamilyProperties(pd, &qn, qf);
    for (q = 0; q < qn && !(qf[q].queueFlags & VK_QUEUE_COMPUTE_BIT); q++) ;
    float prio = 1; VkDeviceQueueCreateInfo qc = { VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO, 0, 0, q, 1, &prio };
    const char *exts[] = { VK_KHR_ACCELERATION_STRUCTURE_EXTENSION_NAME, VK_KHR_DEFERRED_HOST_OPERATIONS_EXTENSION_NAME };
    VkPhysicalDeviceAccelerationStructureFeaturesKHR eaf = { VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ACCELERATION_STRUCTURE_FEATURES_KHR, 0, VK_TRUE };
    VkPhysicalDeviceVulkan12Features e12 = { VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES, &eaf, 0 }; e12.bufferDeviceAddress = VK_TRUE;
    VkDeviceCreateInfo dc = { VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO, &e12, 0, 1, &qc, 0, 0, 2, exts };
    CK(vkCreateDevice(pd, &dc, 0, &dev));
    vkGetPhysicalDeviceMemoryProperties(pd, &mp);
#define DLOAD(n) n = (PFN_##n)vkGetDeviceProcAddr(dev, #n); CHECK(n != 0, "vkGetDeviceProcAddr(%s) is NULL", #n);
    DFNS(DLOAD)
    if (nfail) { say("SUMMARY total=%d fail=%d\n", ntotal, nfail); return 1; }
    VkQueue queue; vkGetDeviceQueue(dev, q, 0, &queue);
    VkCommandPoolCreateInfo pc = { VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO, 0, 0, q }; VkCommandPool pool; CK(vkCreateCommandPool(dev, &pc, 0, &pool));
    VkCommandBufferAllocateInfo ca = { VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO, 0, pool, VK_COMMAND_BUFFER_LEVEL_PRIMARY, 1 }; VkCommandBuffer cb; CK(vkAllocateCommandBuffers(dev, &ca, &cb));

    /* one triangle */
    float *v; VkBuffer vb = buffer(256, VK_BUFFER_USAGE_ACCELERATION_STRUCTURE_BUILD_INPUT_READ_ONLY_BIT_KHR, (void **)&v);
    static const float tri[9] = { 0, 0, 0, 1, 0, 0, 0, 1, 0 }; memcpy(v, tri, sizeof tri);
    VkAccelerationStructureGeometryKHR g = { VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_GEOMETRY_KHR }; g.geometryType = VK_GEOMETRY_TYPE_TRIANGLES_KHR; g.flags = VK_GEOMETRY_OPAQUE_BIT_KHR;
    g.geometry.triangles = (VkAccelerationStructureGeometryTrianglesDataKHR){ VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_GEOMETRY_TRIANGLES_DATA_KHR };
    g.geometry.triangles.vertexFormat = VK_FORMAT_R32G32B32_SFLOAT; g.geometry.triangles.vertexData.deviceAddress = addr(vb);
    g.geometry.triangles.vertexStride = 12; g.geometry.triangles.maxVertex = 2; g.geometry.triangles.indexType = VK_INDEX_TYPE_NONE_KHR;
    VkAccelerationStructureBuildGeometryInfoKHR bi = { VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_BUILD_GEOMETRY_INFO_KHR };
    bi.type = VK_ACCELERATION_STRUCTURE_TYPE_BOTTOM_LEVEL_KHR; bi.mode = VK_BUILD_ACCELERATION_STRUCTURE_MODE_BUILD_KHR; bi.geometryCount = 1; bi.pGeometries = &g;
    uint32_t prims = 1; VkAccelerationStructureBuildSizesInfoKHR sz = { VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_BUILD_SIZES_INFO_KHR };
    vkGetAccelerationStructureBuildSizesKHR(dev, VK_ACCELERATION_STRUCTURE_BUILD_TYPE_DEVICE_KHR, &bi, &prims, &sz);
    say("build sizes: structure %llu, scratch %llu\n", (unsigned long long)sz.accelerationStructureSize, (unsigned long long)sz.buildScratchSize);
    CHECK(sz.accelerationStructureSize > 0 && sz.buildScratchSize > 0, "vkGetAccelerationStructureBuildSizesKHR gave 0 (the pointer to the geometry did not arrive)");
    VkBuffer sb = buffer(sz.buildScratchSize + 4096, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT, 0);
    VkBuffer ab = buffer(sz.accelerationStructureSize, VK_BUFFER_USAGE_ACCELERATION_STRUCTURE_STORAGE_BIT_KHR, 0);
    VkAccelerationStructureCreateInfoKHR ci = { VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_CREATE_INFO_KHR }; ci.buffer = ab; ci.size = sz.accelerationStructureSize; ci.type = VK_ACCELERATION_STRUCTURE_TYPE_BOTTOM_LEVEL_KHR;
    VkAccelerationStructureKHR as; CK(vkCreateAccelerationStructureKHR(dev, &ci, 0, &as));
    bi.dstAccelerationStructure = as; bi.scratchData.deviceAddress = (addr(sb) + 255) & ~255ull;
    VkAccelerationStructureBuildRangeInfoKHR range = { 1, 0, 0, 0 }; const VkAccelerationStructureBuildRangeInfoKHR *ranges = &range;
    VkCommandBufferBeginInfo cbi = { VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO }; CK(vkBeginCommandBuffer(cb, &cbi));
    vkCmdBuildAccelerationStructuresKHR(cb, 1, &bi, &ranges);   /* the pointer to a pointer */
    CK(vkEndCommandBuffer(cb));
    VkSubmitInfo si = { VK_STRUCTURE_TYPE_SUBMIT_INFO, 0, 0, 0, 0, 1, &cb }; CK(vkQueueSubmit(queue, 1, &si, 0)); CK(vkQueueWaitIdle(queue));
    VkAccelerationStructureDeviceAddressInfoKHR da = { VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_DEVICE_ADDRESS_INFO_KHR, 0, as };
    VkDeviceAddress a = vkGetAccelerationStructureDeviceAddressKHR(dev, &da); CHECK(a != 0, "the structure has no device address");
    say("structure device address %#llx\n", (unsigned long long)a);
    vkDestroyAccelerationStructureKHR(dev, as, 0);
    say("SUMMARY total=%d fail=%d\n", ntotal, nfail);
    return nfail != 0;
}
