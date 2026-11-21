/* ntgpu - NekoNT GPU bridge, host side (ours). Spawned by ntlayer (gpu.inc) as: ntgpu <memfd> <socket>.
   Replays the Vulkan calls the guest ICD (nekovk.dll) encodes into the shared memfd on the host's Vulkan loader (so on the real GPU).
   Marshalling: vkb_gen.h, generated from vk.xml by gen_vkbridge.py. Hand-written here: the loop, the per-call arena and the hooks that make
   guest-visible memory work: every HOST_VISIBLE allocation is carved from the memfd heap and imported with VK_EXT_external_memory_host, so the
   guest maps it at the same bytes without copies (memory types that cannot import host memory lose their HOST_VISIBLE bits).
   build: gcc -O2 -o ntgpu gpu/ntgpu.c -lvulkan */
#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <unistd.h>
#include <errno.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <signal.h>
#include <execinfo.h>
#include "vkb_wire.h"

#define VKB_DH2U(h) ((uint64_t)(uintptr_t)(h))
#define VKB_U2DH(v) ((void *)(uintptr_t)(v))
static int vkb_trace;
#define VKB_SKIPPED(t) do { if (vkb_trace) fprintf(stderr, "[ntgpu] pNext sType %d not carried\n", (int)(t)); } while (0)

/* per-call arena: chunks kept across calls, reset at the start of each */
struct chunk { struct chunk *next; size_t size, used; } ;
static struct chunk *ar_head, *ar_cur;
void *vkb_alloc(size_t n)
{
    n = (n + 15) & ~(size_t)15;
    for (;;) {
        if (ar_cur && ar_cur->size - ar_cur->used >= n) { void *p = (char *)(ar_cur + 1) + ar_cur->used; ar_cur->used += n; memset(p, 0, n); return p; }
        if (ar_cur && ar_cur->next) { ar_cur = ar_cur->next; ar_cur->used = 0; continue; }
        size_t sz = n > (1u << 20) ? n : (1u << 20);
        struct chunk *c = malloc(sizeof *c + sz); if (!c) { fprintf(stderr, "[ntgpu] out of memory\n"); exit(1); }
        c->next = NULL; c->size = sz; c->used = 0;
        if (ar_cur) ar_cur->next = c; else ar_head = c;
        ar_cur = c;
    }
}
static void ar_reset(void) { ar_cur = ar_head; if (ar_cur) ar_cur->used = 0; }

static VkInstance g_inst;
struct dev { struct dev *next; VkDevice d; struct phys *ph; int ext; };
static struct dev *devl;
/* names = the command and its aliases. The loader hands out a trampoline for every core name, also for core commands newer than the
   application's apiVersion (vkCmdBindDescriptorSets2 is core 1.4; DXVK asks for 1.3 and enables VK_KHR_maintenance6), and that trampoline
   jumps through NULL. So, once a device exists, prefer the first name the device itself resolves. */
PFN_vkVoidFunction vkb_hproc(const char *names)
{
    if (devl) for (const char *n = names; *n; n += strlen(n) + 1) if (vkGetDeviceProcAddr(devl->d, n)) return vkGetInstanceProcAddr(g_inst, n);
    for (const char *n = names; *n; n += strlen(n) + 1) { PFN_vkVoidFunction f = vkGetInstanceProcAddr(g_inst, n); if (f) return f; }
    return NULL;
}
/* guest descriptor set id -> host set (VKB_CMD_ALLOCDS fills it; every decoded VkDescriptorSet goes through vkb_xds) */
static VkDescriptorSet *dstab; static uint32_t dscap;
static void vkb_xds(VkDescriptorSet *p, uint32_t n)
{
    for (uint32_t i = 0; i < n; i++) {
        uint64_t v = (uint64_t)(uintptr_t)p[i];
        if (v && v < dscap) p[i] = dstab[v];
        else { if (v) fprintf(stderr, "[ntgpu] unknown descriptor set id %llu\n", (unsigned long long)v); p[i] = VK_NULL_HANDLE; }
    }
}
#define VKB_XDS(p, n) vkb_xds((VkDescriptorSet *)(p), (n))
static void vkb_qres(uint32_t id, VkResult ret);   /* a QUEUED command failed: nobody waits for its result, so say so */
#define VKB_QRES(id, ret) do { if ((ret) < 0) vkb_qres((id), (ret)); } while (0)
#define VKB_HOST
#include "vkb_gen.h"
static void vkb_qres(uint32_t id, VkResult ret) { fprintf(stderr, "[ntgpu] queued %s failed: %d\n", vkb_cmdname[id], (int)ret); }

/* ---- shared heap (first fit, coalescing free list of [off, off+size)) ---- */
static uint8_t *shm; static struct vkb_ctl *ctl;
struct span { struct span *next; uint64_t off, size; };
static struct span *freel;
static uint64_t heap_get(uint64_t size)
{
    for (struct span **pp = &freel; *pp; pp = &(*pp)->next) {
        struct span *s = *pp; if (s->size < size) continue;
        uint64_t off = s->off; s->off += size; s->size -= size;
        if (!s->size) { *pp = s->next; free(s); }
        return off;
    }
    return ~0ull;
}
static void heap_put(uint64_t off, uint64_t size)
{
    struct span **pp = &freel; while (*pp && (*pp)->off < off) pp = &(*pp)->next;
    struct span *n = malloc(sizeof *n); n->off = off; n->size = size; n->next = *pp; *pp = n;
    if (n->next && n->off + n->size == n->next->off) { struct span *x = n->next; n->size += x->size; n->next = x->next; free(x); }
    for (struct span *p = freel; p && p != n; p = p->next) if (p->next == n && p->off + p->size == n->off) { p->size += n->size; p->next = n->next; free(n); break; }
}

/* ---- per physical device: memory types, and which of them can import host memory ---- */
struct phys { struct phys *next; VkPhysicalDevice p; VkPhysicalDeviceMemoryProperties mp; uint32_t imp; uint64_t align; int ext; };
static struct phys *physl;
static int has_dev_ext(VkPhysicalDevice p, const char *name)
{
    uint32_t n = 0; if (vkEnumerateDeviceExtensionProperties(p, NULL, &n, NULL) || !n) return 0;
    VkExtensionProperties *e = calloc(n, sizeof *e); int r = 0;
    if (vkEnumerateDeviceExtensionProperties(p, NULL, &n, e) == VK_SUCCESS) for (uint32_t i = 0; i < n; i++) if (!strcmp(e[i].extensionName, name)) r = 1;
    free(e); return r;
}
static struct phys *phys_of(VkPhysicalDevice p)
{
    for (struct phys *x = physl; x; x = x->next) if (x->p == p) return x;
    struct phys *x = calloc(1, sizeof *x); x->p = p; x->next = physl; physl = x; x->align = 4096;
    vkGetPhysicalDeviceMemoryProperties(p, &x->mp);
    x->ext = has_dev_ext(p, VK_EXT_EXTERNAL_MEMORY_HOST_EXTENSION_NAME);
    if (x->ext) {   /* a throw-away device just to ask which types accept a pointer into the heap */
        VkPhysicalDeviceExternalMemoryHostPropertiesEXT hp = { VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_EXTERNAL_MEMORY_HOST_PROPERTIES_EXT };
        VkPhysicalDeviceProperties2 p2 = { VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2, &hp };
        vkGetPhysicalDeviceProperties2(p, &p2); if (hp.minImportedHostPointerAlignment > x->align) x->align = hp.minImportedHostPointerAlignment;
        float pr = 1; const char *en[] = { VK_EXT_EXTERNAL_MEMORY_HOST_EXTENSION_NAME };
        VkDeviceQueueCreateInfo q = { VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO, NULL, 0, 0, 1, &pr };
        VkDeviceCreateInfo di = { VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO, NULL, 0, 1, &q, 0, NULL, 1, en, NULL };
        VkDevice d;
        if (vkCreateDevice(p, &di, NULL, &d) == VK_SUCCESS) {
            PFN_vkGetMemoryHostPointerPropertiesEXT gp = (PFN_vkGetMemoryHostPointerPropertiesEXT)vkGetDeviceProcAddr(d, "vkGetMemoryHostPointerPropertiesEXT");
            VkMemoryHostPointerPropertiesEXT mp = { VK_STRUCTURE_TYPE_MEMORY_HOST_POINTER_PROPERTIES_EXT };
            if (gp && gp(d, VK_EXTERNAL_MEMORY_HANDLE_TYPE_HOST_ALLOCATION_BIT_EXT, shm + VKB_HEAP_OFF, &mp) == VK_SUCCESS) x->imp = mp.memoryTypeBits;
            vkDestroyDevice(d, NULL);
        }
    }
    if (vkb_trace) fprintf(stderr, "[ntgpu] phys %p: host import %s, types %#x, align %#llx\n", (void *)p, x->ext ? "yes" : "no", x->imp, (unsigned long long)x->align);
    return x;
}
static void fix_memprops(VkPhysicalDevice p, VkPhysicalDeviceMemoryProperties *m)
{
    struct phys *x = phys_of(p);
    for (uint32_t i = 0; i < m->memoryTypeCount; i++)
        if (!(x->imp & (1u << i))) m->memoryTypes[i].propertyFlags &= ~(VkMemoryPropertyFlags)(VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT | VK_MEMORY_PROPERTY_HOST_CACHED_BIT);
}
static struct dev *dev_of(VkDevice d) { for (struct dev *x = devl; x; x = x->next) if (x->d == d) return x; return NULL; }
struct mem { struct mem *next; VkDeviceMemory m; uint64_t off, size; };
static struct mem *meml;

static VKAPI_ATTR VkResult VKAPI_CALL hk_vkCreateInstance(const VkInstanceCreateInfo *ci, const VkAllocationCallbacks *a, VkInstance *pi)
{
    (void)a;   /* external_memory_host needs Vulkan 1.1 (or its KHR prerequisites) */
    VkInstanceCreateInfo c = *ci; VkApplicationInfo ai = { VK_STRUCTURE_TYPE_APPLICATION_INFO };
    if (ci->pApplicationInfo) ai = *ci->pApplicationInfo;
    if (ai.apiVersion < VK_API_VERSION_1_1) ai.apiVersion = VK_API_VERSION_1_1;
    c.pApplicationInfo = &ai;
    VkResult r = vkCreateInstance(&c, NULL, pi);
    if (r == VK_SUCCESS) g_inst = *pi;
    return r;
}
static VKAPI_ATTR void VKAPI_CALL hk_vkDestroyInstance(VkInstance i, const VkAllocationCallbacks *a)
{
    (void)a; vkDestroyInstance(i, NULL);
    if (i == g_inst) { g_inst = NULL; while (physl) { struct phys *n = physl->next; free(physl); physl = n; } }
}
static VKAPI_ATTR VkResult VKAPI_CALL hk_vkCreateDevice(VkPhysicalDevice p, const VkDeviceCreateInfo *ci, const VkAllocationCallbacks *a, VkDevice *pd)
{
    (void)a; struct phys *x = phys_of(p);
    VkDeviceCreateInfo c = *ci; const char **en = vkb_alloc(sizeof *en * (ci->enabledExtensionCount + 1)); int have = 0;
    for (uint32_t i = 0; i < ci->enabledExtensionCount; i++) { en[i] = ci->ppEnabledExtensionNames[i]; if (!strcmp(en[i], VK_EXT_EXTERNAL_MEMORY_HOST_EXTENSION_NAME)) have = 1; }
    if (x->ext && !have) en[c.enabledExtensionCount++] = VK_EXT_EXTERNAL_MEMORY_HOST_EXTENSION_NAME;
    c.ppEnabledExtensionNames = en;
    VkResult r = vkCreateDevice(p, &c, NULL, pd);
    if (r == VK_SUCCESS) { struct dev *d = calloc(1, sizeof *d); d->d = *pd; d->ph = x; d->ext = x->ext; d->next = devl; devl = d; }
    return r;
}
static VKAPI_ATTR void VKAPI_CALL hk_vkGetPhysicalDeviceMemoryProperties(VkPhysicalDevice p, VkPhysicalDeviceMemoryProperties *m)
{
    vkGetPhysicalDeviceMemoryProperties(p, m); fix_memprops(p, m);
}
static VKAPI_ATTR void VKAPI_CALL hk_vkGetPhysicalDeviceMemoryProperties2(VkPhysicalDevice p, VkPhysicalDeviceMemoryProperties2 *m)
{
    P_vkGetPhysicalDeviceMemoryProperties2()(p, m); fix_memprops(p, &m->memoryProperties);
}
static VKAPI_ATTR VkResult VKAPI_CALL hk_vkCreateBuffer(VkDevice d, const VkBufferCreateInfo *ci, const VkAllocationCallbacks *a, VkBuffer *pb)
{
    (void)a; struct dev *x = dev_of(d); VkBufferCreateInfo c = *ci;
    VkExternalMemoryBufferCreateInfo e = { VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_BUFFER_CREATE_INFO, ci->pNext, VK_EXTERNAL_MEMORY_HANDLE_TYPE_HOST_ALLOCATION_BIT_EXT };
    int already = 0; for (const VkBaseInStructure *p = ci->pNext; p; p = p->pNext) if (p->sType == VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_BUFFER_CREATE_INFO) already = 1;
    if (x && x->ext && !already) c.pNext = &e;
    return vkCreateBuffer(d, &c, NULL, pb);
}
static VKAPI_ATTR VkResult VKAPI_CALL hk_vkAllocateMemory(VkDevice d, const VkMemoryAllocateInfo *ai, const VkAllocationCallbacks *a, VkDeviceMemory *pm)
{
    (void)a; struct dev *x = dev_of(d);
    if (!x || ai->memoryTypeIndex >= x->ph->mp.memoryTypeCount || !(x->ph->imp & (1u << ai->memoryTypeIndex))) return vkAllocateMemory(d, ai, NULL, pm);
    uint64_t al = x->ph->align > 65536 ? x->ph->align : 65536, size = (ai->allocationSize + al - 1) & ~(al - 1), off = heap_get(size);
    if (off == ~0ull) { fprintf(stderr, "[ntgpu] shared heap full (%llu bytes asked; NT_GPU_HEAP=<MB> raises it)\n", (unsigned long long)ai->allocationSize); return VK_ERROR_OUT_OF_DEVICE_MEMORY; }
    VkImportMemoryHostPointerInfoEXT im = { VK_STRUCTURE_TYPE_IMPORT_MEMORY_HOST_POINTER_INFO_EXT, ai->pNext, VK_EXTERNAL_MEMORY_HANDLE_TYPE_HOST_ALLOCATION_BIT_EXT, shm + VKB_HEAP_OFF + off };
    VkMemoryAllocateInfo c = *ai; c.pNext = &im; c.allocationSize = size;
    memset(shm + VKB_HEAP_OFF + off, 0, size);
    VkResult r = vkAllocateMemory(d, &c, NULL, pm);
    if (r != VK_SUCCESS) { heap_put(off, size); return r; }
    struct mem *m = malloc(sizeof *m); m->m = *pm; m->off = off; m->size = size; m->next = meml; meml = m;
    return r;
}
static VKAPI_ATTR void VKAPI_CALL hk_vkFreeMemory(VkDevice d, VkDeviceMemory mm, const VkAllocationCallbacks *a)
{
    (void)a; vkFreeMemory(d, mm, NULL);
    for (struct mem **pp = &meml; *pp; pp = &(*pp)->next) if ((*pp)->m == mm) { struct mem *m = *pp; *pp = m->next; heap_put(m->off, m->size); free(m); break; }
}

static volatile uint32_t cur_cmd = ~0u;
static void on_crash(int sig)   /* a crash in the host driver or a replay thunk: name the command (the guest then sees "ntgpu went away") */
{
    char b[160]; int n = snprintf(b, sizeof b, "[ntgpu] signal %d in %s\n", sig, cur_cmd < VKB_NCMD ? vkb_cmdname[cur_cmd] : "?"); if (write(2, b, n)) {}
    void *bt[32]; backtrace_symbols_fd(bt, backtrace(bt, 32), 2); _exit(128 + sig);
}
int main(int argc, char **argv)
{
    signal(SIGSEGV, on_crash); signal(SIGBUS, on_crash); signal(SIGILL, on_crash); signal(SIGFPE, on_crash); signal(SIGABRT, on_crash);
    if (argc < 3) { fprintf(stderr, "usage: ntgpu <memfd> <socket> (spawned by ntlayer)\n"); return 2; }
    int fd = atoi(argv[1]), sk = atoi(argv[2]); struct stat sb;
    vkb_trace = getenv("NT_GPU_TRACE") != NULL;
    if (fstat(fd, &sb) || (size_t)sb.st_size < VKB_HEAP_OFF) { fprintf(stderr, "[ntgpu] bad memfd\n"); return 1; }
    shm = mmap(NULL, sb.st_size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0); if (shm == MAP_FAILED) { perror("ntgpu: mmap"); return 1; }
    ctl = (struct vkb_ctl *)shm; if (ctl->magic != VKB_MAGIC) { fprintf(stderr, "[ntgpu] bad magic\n"); return 1; }
    freel = calloc(1, sizeof *freel); freel->off = 0; freel->size = ctl->heap_size;
    for (;;) {
        char b; ssize_t n = read(sk, &b, 1);
        if (n < 0 && errno == EINTR) continue;
        if (n != 1) return 0;   /* ntlayer exited */
        /* records [u32 len][u32 cmd][params]: queued void commands first, the synchronous call last; its reply is the one kept */
        uint8_t *q = shm + VKB_REQ_OFF, *qe = q + (ctl->req_len <= VKB_REQ_SIZE ? ctl->req_len : 0);
        W w = { 0 };
        while (qe - q >= 4) {
            uint32_t len; memcpy(&len, q, 4); q += 4;
            if (len > (size_t)(qe - q)) { fprintf(stderr, "[ntgpu] truncated request\n"); break; }
            ar_reset();
            R r = { q, q + len, 0 }; q += len;
            w = (W){ shm + VKB_REP_OFF, shm + VKB_REP_OFF + VKB_REP_SIZE, 0 };
            uint32_t id = r_u32(&r);
            if (id == VKB_CMD_MAPINFO) {
                uint64_t m = r_u64(&r), off = ~0ull;
                for (struct mem *x = meml; x; x = x->next) if ((uint64_t)(uintptr_t)x->m == m) off = x->off;
                w_u64(&w, off);
            } else if (id == VKB_CMD_ALLOCDS) {
                VkDevice d = (VkDevice)VKB_U2DH(r_u64(&r)); uint32_t queued = r_u32(&r);
                VkDescriptorSetAllocateInfo ai; DF_VkDescriptorSetAllocateInfo(&r, &ai, 0);
                uint32_t n = ai.descriptorSetCount, *ids = vkb_alloc((size_t)(n ? n : 1) * 4); r_get(&r, ids, (size_t)n * 4);
                VkDescriptorSet *ds = vkb_alloc((size_t)(n ? n : 1) * sizeof *ds);
                VkResult res = r.err ? VK_ERROR_INITIALIZATION_FAILED : P_vkAllocateDescriptorSets()(d, &ai, ds);
                for (uint32_t i = 0; i < n && !r.err; i++) {
                    if (ids[i] >= dscap) { uint32_t c = dscap ? dscap : 4096; while (c <= ids[i]) c *= 2; dstab = realloc(dstab, c * sizeof *dstab); memset(dstab + dscap, 0, (c - dscap) * sizeof *dstab); dscap = c; }
                    dstab[ids[i]] = res == VK_SUCCESS ? ds[i] : VK_NULL_HANDLE;
                }
                if (res != VK_SUCCESS && queued) fprintf(stderr, "[ntgpu] queued vkAllocateDescriptorSets failed: %d\n", (int)res);
                w_u32(&w, (uint32_t)res);
            } else if (id < VKB_NCMD && vkb_htab[id]) {
                if (vkb_trace) fprintf(stderr, "[ntgpu] %s\n", vkb_cmdname[id]);
                cur_cmd = id; vkb_htab[id](&r, &w); cur_cmd = ~0u;
                if (r.err) fprintf(stderr, "[ntgpu] %s: malformed request\n", vkb_cmdname[id]);
            } else fprintf(stderr, "[ntgpu] unknown command %u\n", id);
        }
        ctl->rep_len = w.err || !w.p ? 0 : (uint32_t)(w.p - (shm + VKB_REP_OFF));
        if (w.err) fprintf(stderr, "[ntgpu] reply overflow\n");
        if (write(sk, &b, 1) != 1) return 0;
    }
}
