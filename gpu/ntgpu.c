/* ntgpu - NekoNT GPU bridge, host side (ours). Spawned by ntlayer (gpu.inc) as: ntgpu <memfd> <socket>.
   Replays the Vulkan calls the guest ICD (nekovk.dll) encodes into the shared memfd on the host's Vulkan loader (so on the real GPU).
   Marshalling: vkb_gen.h, generated from vk.xml by gen_vkbridge.py. Hand-written here: the loop, the per-call arena and the hooks that make
   guest-visible memory work: every HOST_VISIBLE allocation is carved from the memfd heap and imported with VK_EXT_external_memory_host, so the
   guest maps it at the same bytes without copies (memory types that cannot import host memory lose their HOST_VISIBLE bits).
   Zero-copy present (VKB_CMD_DMASC / VKB_CMD_DMAPRESENT, see vkb_wire.h): swapchain images exported as dmabufs to the Wayland viewer.
   build: gcc -O2 -o ntgpu gpu/ntgpu.c -lvulkan -lpthread */
#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <unistd.h>
#include <errno.h>
#include <fcntl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <signal.h>
#include <execinfo.h>
#include <dlfcn.h>
#include <ucontext.h>
#include <pthread.h>
#include <poll.h>
#include <limits.h>
#include <stddef.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <sys/syscall.h>
#include <linux/futex.h>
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

/* live instances (an app may hold several: WoW's DXGI/D3D12 probes create and destroy their own next to D3D11's); g_inst is one of them,
   used only to resolve command pointers (the loader's trampolines dispatch through the device or object, so any live instance does) */
struct inst { struct inst *next; VkInstance i; };
static struct inst *instl;
static VkInstance g_inst;
struct dev { struct dev *next; VkDevice d; struct phys *ph; int ext, dma; };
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
static uint8_t *shm; static struct vkb_ctl *ctl; static int shm_fd = -1;
/* zero [off, off+size) of the heap by punching it out of the memfd: reads back as zeros and gives the pages back (a memset kept every page
   ever allocated resident). Done on free (after the driver dropped its import) and again on allocation (cheap when already a hole). */
static void heap_zero(uint64_t off, uint64_t size)
{
    if (shm_fd < 0 || fallocate(shm_fd, FALLOC_FL_PUNCH_HOLE | FALLOC_FL_KEEP_SIZE, (off_t)(VKB_HEAP_OFF + off), (off_t)size))
        memset(shm + VKB_HEAP_OFF + off, 0, size);
}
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
struct phys { struct phys *next; VkPhysicalDevice p; VkPhysicalDeviceMemoryProperties mp; uint32_t imp, bar, dl; uint64_t align; int ext; };   /* bar: ReBAR types (below) */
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
    for (uint32_t i = 0; i < x->mp.memoryTypeCount && i < 32; i++) {
        VkMemoryPropertyFlags f = x->mp.memoryTypes[i].propertyFlags;
        if (f & VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT) x->dl |= 1u << i;
        if ((f & VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT) && (f & VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT) && (f & VK_MEMORY_PROPERTY_HOST_COHERENT_BIT) && !(x->imp & (1u << i))) x->bar |= 1u << i;
    }
    if (vkb_trace) fprintf(stderr, "[ntgpu] phys %p: host import %s, types %#x, ReBAR types %#x, align %#llx\n", (void *)p, x->ext ? "yes" : "no", x->imp, x->bar, (unsigned long long)x->align);
    return x;
}
/* also returns the heaps whose memory all comes from the shared heap (used by an importable type and by no non-importable DEVICE_LOCAL one),
   whose size is clamped to the shared heap's: else the app budgets e.g. NVIDIA's 48 GB system heap and hits "shared heap full" */
static int bar_on(void);
static uint32_t fix_memprops(VkPhysicalDevice p, VkPhysicalDeviceMemoryProperties *m)
{
    struct phys *x = phys_of(p); uint32_t ours = 0, theirs = 0, bar = bar_on() ? x->bar : 0;
    for (uint32_t i = 0; i < m->memoryTypeCount; i++) {
        uint32_t h = m->memoryTypes[i].heapIndex; if (h >= 32) continue;
        if (x->imp & (1u << i)) ours |= 1u << h;
        else {
            if (m->memoryTypes[i].propertyFlags & VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT) theirs |= 1u << h;
            if (i < 32 && (bar & (1u << i))) continue;   /* ReBAR: mapped into the guest by ntlayer (vkb_wire.h VKB_BAR_MAP) */
            m->memoryTypes[i].propertyFlags &= ~(VkMemoryPropertyFlags)(VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT | VK_MEMORY_PROPERTY_HOST_CACHED_BIT);
        }
    }
    ours &= ~theirs;
    for (uint32_t h = 0; h < m->memoryHeapCount && h < 32; h++) if ((ours & (1u << h)) && m->memoryHeaps[h].size > ctl->heap_size) m->memoryHeaps[h].size = ctl->heap_size;
    return ours;
}
static struct dev *dev_of(VkDevice d) { for (struct dev *x = devl; x; x = x->next) if (x->d == d) return x; return NULL; }
struct mem { struct mem *next; VkDeviceMemory m; uint64_t off, size, gbase, glen, gaddr; };   /* gaddr: ReBAR memory's guest address (off = ~0) */
static struct mem *meml;

/* ---- ReBAR memory in the guest (Session 8s; vkb_wire.h VKB_BAR_MAP) ----
   NVIDIA maps a DEVICE_LOCAL|HOST_VISIBLE allocation inside vkAllocateMemory with mmap(/dev/nvidiaN). This executable's mmap (exported with
   -rdynamic, so it wins over libc's for the driver) sends that mmap's fd and arguments to ntlayer, which repeats it in the guest's address
   space (the driver's mmap context on the fd is not consumed: both mappings work and see the same bytes; /tmp/s8r/bt/xp.c), then does its own.
   Only on the replay thread, during the allocation (bar_grab), for a shared map of a character device at least as large as the allocation. */
static int g_sk = -1;
static __thread int bar_grab;
static uint64_t bar_min, bar_ga, bar_hp, bar_len;
struct barun { uint64_t a, len; }; static struct barun *barq; static size_t nbarq, capbarq;   /* guest unmaps not sent yet */
static int bar_on(void)
{
    static int env = -1; if (env < 0) { const char *e = getenv("NT_GPU_BAR"); env = !(e && *e == '0'); }
    return env && g_sk >= 0 && (__atomic_load_n(&ctl->pad, __ATOMIC_ACQUIRE) & (VKB_CTLF_LBAR | VKB_CTLF_GBAR)) == (VKB_CTLF_LBAR | VKB_CTLF_GBAR);
}
static int sk_readn(void *p, size_t n)
{
    while (n) { ssize_t r = read(g_sk, p, n); if (r < 0 && errno == EINTR) continue; if (r <= 0) return -1; p = (char *)p + r; n -= (size_t)r; }
    return 0;
}
static uint64_t bar_send_map(int fd, size_t l, int pr, int fl, off_t o)
{
    struct vkb_barmsg m; memset(&m, 0, sizeof m); m.op = VKB_BAR_MAP; m.len = l; m.off = (uint64_t)o; m.prot = (uint32_t)pr; m.flags = (uint32_t)fl;
    char cb[CMSG_SPACE(sizeof(int))]; memset(cb, 0, sizeof cb); struct iovec io = { &m, sizeof m }; struct msghdr h; memset(&h, 0, sizeof h);
    h.msg_iov = &io; h.msg_iovlen = 1; h.msg_control = cb; h.msg_controllen = sizeof cb;
    struct cmsghdr *c = CMSG_FIRSTHDR(&h); c->cmsg_level = SOL_SOCKET; c->cmsg_type = SCM_RIGHTS; c->cmsg_len = CMSG_LEN(sizeof(int)); memcpy(CMSG_DATA(c), &fd, sizeof fd);
    ssize_t r; do r = sendmsg(g_sk, &h, MSG_NOSIGNAL); while (r < 0 && errno == EINTR);
    uint64_t a = 0; if (r != (ssize_t)sizeof m || sk_readn(&a, 8)) return 0;
    return a;
}
static void *bar_mmap(void *a, size_t l, int pr, int fl, int fd, off_t o)
{
    int grab = 0;
    if (bar_grab && fd >= 0 && (fl & MAP_TYPE) == MAP_SHARED && !(fl & MAP_FIXED) && l >= bar_min) { struct stat st; grab = !fstat(fd, &st) && S_ISCHR(st.st_mode); }
    if (grab) { bar_grab = 0; bar_ga = bar_send_map(fd, l, pr, fl, o); bar_len = l; }
    void *p = (void *)syscall(SYS_mmap, a, l, pr, fl, fd, o);
    if (grab) bar_hp = p == MAP_FAILED ? 0 : (uint64_t)(uintptr_t)p;
    return p;
}
void *mmap(void *a, size_t l, int pr, int fl, int fd, off_t o) { return bar_mmap(a, l, pr, fl, fd, o); }
void *mmap64(void *a, size_t l, int pr, int fl, int fd, off64_t o) { return bar_mmap(a, l, pr, fl, fd, (off_t)o); }
static void bar_unmap_later(uint64_t a, uint64_t len)
{
    if (!a) return;
    if (nbarq == capbarq) { capbarq = capbarq ? capbarq * 2 : 64; barq = realloc(barq, capbarq * sizeof *barq); }
    barq[nbarq].a = a; barq[nbarq].len = len; nbarq++;
}
static void bar_flush(void)   /* while ntlayer waits for the reply byte of a synchronous call */
{
    for (size_t i = 0; i < nbarq; i++) {
        struct vkb_barmsg m; memset(&m, 0, sizeof m); m.op = VKB_BAR_UNMAP; m.addr = barq[i].a; m.len = barq[i].len;
        ssize_t r; do r = write(g_sk, &m, sizeof m); while (r < 0 && errno == EINTR);
        if (r != (ssize_t)sizeof m) break;
    }
    nbarq = 0;
}
static uint32_t bar_bits(VkDevice d, uint32_t bits)   /* buffers carry HOST_ALLOCATION (hk_vkCreateBuffer), which drops the ReBAR type; binding works */
{
    struct dev *x = dev_of(d);
    if (x && x->ph->bar && (bits & x->ph->dl) && bar_on()) bits |= x->ph->bar;
    return bits;
}
static VKAPI_ATTR void VKAPI_CALL hk_vkGetBufferMemoryRequirements(VkDevice d, VkBuffer b, VkMemoryRequirements *r)
{
    vkGetBufferMemoryRequirements(d, b, r); r->memoryTypeBits = bar_bits(d, r->memoryTypeBits);
}
static VKAPI_ATTR void VKAPI_CALL hk_vkGetDeviceBufferMemoryRequirements(VkDevice d, const VkDeviceBufferMemoryRequirements *i, VkMemoryRequirements2 *r)
{
    P_vkGetDeviceBufferMemoryRequirements()(d, i, r); r->memoryRequirements.memoryTypeBits = bar_bits(d, r->memoryRequirements.memoryTypeBits);
}
static VKAPI_ATTR void VKAPI_CALL hk_vkGetBufferMemoryRequirements2(VkDevice d, const VkBufferMemoryRequirementsInfo2 *i, VkMemoryRequirements2 *r)
{
    P_vkGetBufferMemoryRequirements2()(d, i, r); r->memoryRequirements.memoryTypeBits = bar_bits(d, r->memoryRequirements.memoryTypeBits);
}

static VKAPI_ATTR VkResult VKAPI_CALL hk_vkCreateInstance(const VkInstanceCreateInfo *ci, const VkAllocationCallbacks *a, VkInstance *pi)
{
    (void)a;   /* external_memory_host needs Vulkan 1.1 (or its KHR prerequisites) */
    VkInstanceCreateInfo c = *ci; VkApplicationInfo ai = { VK_STRUCTURE_TYPE_APPLICATION_INFO };
    if (ci->pApplicationInfo) ai = *ci->pApplicationInfo;
    if (ai.apiVersion < VK_API_VERSION_1_1) ai.apiVersion = VK_API_VERSION_1_1;
    c.pApplicationInfo = &ai;
    VkResult r = vkCreateInstance(&c, NULL, pi);
    if (r == VK_SUCCESS) { struct inst *x = calloc(1, sizeof *x); x->i = *pi; x->next = instl; instl = x; g_inst = *pi; }
    return r;
}
static VKAPI_ATTR void VKAPI_CALL hk_vkDestroyInstance(VkInstance i, const VkAllocationCallbacks *a)
{
    (void)a;
    /* forget this instance's physical devices (their handles die with it and may be reused) and nothing else's */
    uint32_t n = 0; VkPhysicalDevice *pd = NULL;
    if (i && vkEnumeratePhysicalDevices(i, &n, NULL) == VK_SUCCESS && n && (pd = calloc(n, sizeof *pd)) && vkEnumeratePhysicalDevices(i, &n, pd) >= 0)
        for (struct phys **pp = &physl; *pp;) {
            int dead = 0; for (uint32_t k = 0; k < n; k++) if ((*pp)->p == pd[k]) dead = 1;
            if (dead) { struct phys *x = *pp; *pp = x->next; free(x); } else pp = &(*pp)->next;
        }
    free(pd);
    vkDestroyInstance(i, NULL);
    for (struct inst **pp = &instl; *pp; pp = &(*pp)->next) if ((*pp)->i == i) { struct inst *x = *pp; *pp = x->next; free(x); break; }
    g_inst = instl ? instl->i : NULL;   /* was: NULL whenever the newest instance went, so later first-use lookups got NULL (WoW: signal 11) */
}
/* zero-copy present: gpu/vk_dmabuf.inc, with the control words in the shared memory (the waiter is ntlayer, our parent) */
static volatile uint32_t *dma_word(uint32_t slot, int w) { return (volatile uint32_t *)(shm + VKB_DMA_OFF + (slot & 0xff) * VKB_DMA_STRIDE) + w; }
static int dma_owner_pid(void) { return (int)getppid(); }
#define DMA_ALLOC(n) vkb_alloc(n)
#define DMA_TAG "[ntgpu]"
#define dma_trace vkb_trace
#include "vk_dmabuf.inc"
static VKAPI_ATTR VkResult VKAPI_CALL hk_vkCreateDevice(VkPhysicalDevice p, const VkDeviceCreateInfo *ci, const VkAllocationCallbacks *a, VkDevice *pd)
{
    (void)a; struct phys *x = phys_of(p);
    VkDeviceCreateInfo c = *ci; const char **en = vkb_alloc(sizeof *en * (ci->enabledExtensionCount + 1 + NDMAX)); int have = 0, dma = !dma_off();
    for (uint32_t i = 0; i < ci->enabledExtensionCount; i++) { en[i] = ci->ppEnabledExtensionNames[i]; if (!strcmp(en[i], VK_EXT_EXTERNAL_MEMORY_HOST_EXTENSION_NAME)) have = 1; }
    if (x->ext && !have) en[c.enabledExtensionCount++] = VK_EXT_EXTERNAL_MEMORY_HOST_EXTENSION_NAME;
    for (size_t k = 0; k < NDMAX && dma; k++) if (!has_dev_ext(p, dma_exts[k])) dma = 0;
    for (size_t k = 0; k < NDMAX && dma; k++) {
        int on = 0; for (uint32_t i = 0; i < c.enabledExtensionCount; i++) if (!strcmp(en[i], dma_exts[k])) on = 1;
        if (!on) en[c.enabledExtensionCount++] = dma_exts[k];
    }
    c.ppEnabledExtensionNames = en;
    VkResult r = vkCreateDevice(p, &c, NULL, pd);
    if (r == VK_SUCCESS) { struct dev *d = calloc(1, sizeof *d); d->d = *pd; d->ph = x; d->ext = x->ext; d->dma = dma; d->next = devl; devl = d; }
    return r;
}
static VKAPI_ATTR void VKAPI_CALL hk_vkDestroyDevice(VkDevice d, const VkAllocationCallbacks *a)
{
    (void)a; vkDestroyDevice(d, NULL);
    for (struct dev **pp = &devl; *pp; pp = &(*pp)->next) if ((*pp)->d == d) { struct dev *x = *pp; *pp = x->next; free(x); break; }
}
static VKAPI_ATTR void VKAPI_CALL hk_vkGetPhysicalDeviceMemoryProperties(VkPhysicalDevice p, VkPhysicalDeviceMemoryProperties *m)
{
    vkGetPhysicalDeviceMemoryProperties(p, m); fix_memprops(p, m);
}
static VKAPI_ATTR void VKAPI_CALL hk_vkGetPhysicalDeviceMemoryProperties2(VkPhysicalDevice p, VkPhysicalDeviceMemoryProperties2 *m)
{
    P_vkGetPhysicalDeviceMemoryProperties2()(p, m); uint32_t ours = fix_memprops(p, &m->memoryProperties);
    for (VkBaseOutStructure *e = (VkBaseOutStructure *)m->pNext; e; e = e->pNext) if (e->sType == VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MEMORY_BUDGET_PROPERTIES_EXT) {
        VkPhysicalDeviceMemoryBudgetPropertiesEXT *b = (VkPhysicalDeviceMemoryBudgetPropertiesEXT *)e;   /* same clamp for VK_EXT_memory_budget */
        for (uint32_t h = 0; h < m->memoryProperties.memoryHeapCount && h < 32; h++) if ((ours & (1u << h)) && b->heapBudget[h] > ctl->heap_size) b->heapBudget[h] = ctl->heap_size;
    }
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
    if (x && ai->memoryTypeIndex < x->ph->mp.memoryTypeCount && ai->memoryTypeIndex < 32 && (x->ph->bar & (1u << ai->memoryTypeIndex)) && bar_on()) {
        bar_ga = bar_hp = bar_len = 0; bar_min = ai->allocationSize; bar_grab = 1;
        VkResult r = vkAllocateMemory(d, ai, NULL, pm); bar_grab = 0;
        if (r != VK_SUCCESS) { bar_unmap_later(bar_ga, bar_len); return r; }
        void *hp = NULL; uint64_t delta = ~0ull;
        if (bar_ga && bar_hp && vkMapMemory(d, *pm, 0, VK_WHOLE_SIZE, 0, &hp) == VK_SUCCESS) delta = (uint64_t)(uintptr_t)hp - bar_hp;
        if (delta >= bar_len || bar_len - delta < ai->allocationSize) {   /* the driver did not map it the way we know: no ReBAR for the guest */
            static int said; if (!said++) fprintf(stderr, "[ntgpu] ReBAR allocation not mappable into the guest (map %#llx, host %p/%#llx); type %u fails\n",
                                                  (unsigned long long)bar_ga, hp, (unsigned long long)bar_hp, ai->memoryTypeIndex);
            vkFreeMemory(d, *pm, NULL); *pm = VK_NULL_HANDLE; bar_unmap_later(bar_ga, bar_len); return VK_ERROR_OUT_OF_DEVICE_MEMORY;
        }
        struct mem *m = calloc(1, sizeof *m); m->m = *pm; m->off = ~0ull; m->size = ai->allocationSize; m->gbase = bar_ga; m->glen = bar_len; m->gaddr = bar_ga + delta;
        m->next = meml; meml = m;
        return r;
    }
    if (!x || ai->memoryTypeIndex >= x->ph->mp.memoryTypeCount || !(x->ph->imp & (1u << ai->memoryTypeIndex))) return vkAllocateMemory(d, ai, NULL, pm);
    uint64_t al = x->ph->align > 65536 ? x->ph->align : 65536, size = (ai->allocationSize + al - 1) & ~(al - 1), off = heap_get(size);
    if (off == ~0ull) { fprintf(stderr, "[ntgpu] shared heap full (%llu bytes asked; NT_GPU_HEAP=<MB> raises it)\n", (unsigned long long)ai->allocationSize); return VK_ERROR_OUT_OF_DEVICE_MEMORY; }
    VkImportMemoryHostPointerInfoEXT im = { VK_STRUCTURE_TYPE_IMPORT_MEMORY_HOST_POINTER_INFO_EXT, ai->pNext, VK_EXTERNAL_MEMORY_HANDLE_TYPE_HOST_ALLOCATION_BIT_EXT, shm + VKB_HEAP_OFF + off };
    VkMemoryAllocateInfo c = *ai; c.pNext = &im; c.allocationSize = size;
    heap_zero(off, size);
    VkResult r = vkAllocateMemory(d, &c, NULL, pm);
    if (r != VK_SUCCESS) { heap_put(off, size); return r; }
    struct mem *m = calloc(1, sizeof *m); m->m = *pm; m->off = off; m->size = size; m->next = meml; meml = m;
    return r;
}
static VKAPI_ATTR void VKAPI_CALL hk_vkFreeMemory(VkDevice d, VkDeviceMemory mm, const VkAllocationCallbacks *a)
{
    (void)a; vkFreeMemory(d, mm, NULL);
    for (struct mem **pp = &meml; *pp; pp = &(*pp)->next) if ((*pp)->m == mm) {
        struct mem *m = *pp; *pp = m->next;
        if (m->gaddr) bar_unmap_later(m->gbase, m->glen); else { heap_zero(m->off, m->size); heap_put(m->off, m->size); }
        free(m); break;
    }
}

/* DMASC (create): reply (VkResult, slot, gdi_ms, images[n]) */
static void dma_create(R *r, W *w)
{
    VkDevice d = (VkDevice)VKB_U2DH(r_u64(r)); uint32_t n = r_u32(r), width = r_u32(r), height = r_u32(r);
    VkFormat fmt = (VkFormat)r_u32(r); VkImageUsageFlags usage = r_u32(r); VkImageCreateFlags flags = r_u32(r); uint32_t nvf = r_u32(r);
    VkFormat *vf = vkb_alloc((size_t)(nvf ? nvf : 1) * sizeof *vf); if (nvf <= 64) r_get(r, vf, (size_t)nvf * 4); else r->err = 1;
    struct dev *x = dev_of(d); uint32_t slot = 0, gms = 0; uint64_t images[VKB_DMA_IMAGES] = { 0 };
    VkResult res = dma_create_images(d, x ? x->ph->p : VK_NULL_HANDLE, x ? &x->ph->mp : NULL, x && x->dma, n, width, height, fmt, usage, flags, nvf, vf, r->err, &slot, &gms, images);
    w_u32(w, (uint32_t)res); w_u32(w, slot); w_u32(w, gms);
    for (uint32_t k = 0; k < n && k < VKB_DMA_IMAGES; k++) w_u64(w, images[k]);
}
/* DMAPRESENT: (queue, slot, image, hwnd, x, y, w, h, nwait, waits[]) -> (VkResult) */
static void dma_present(R *r, W *w)
{
    VkQueue q = (VkQueue)VKB_U2DH(r_u64(r)); uint32_t sl = r_u32(r), k = r_u32(r);
    struct vkb_vm_present m = { VKB_VM_PRESENT, sl, k, r_u32(r) }; m.x = (int32_t)r_u32(r); m.y = (int32_t)r_u32(r); m.w = r_u32(r); m.h = r_u32(r);
    uint32_t nw = r_u32(r); VkSemaphore *ws = vkb_alloc((size_t)(nw ? nw : 1) * sizeof *ws);
    for (uint32_t i = 0; i < nw && i < 64; i++) ws[i] = (VkSemaphore)(uintptr_t)r_u64(r);
    w_u32(w, (uint32_t)(r->err ? VK_ERROR_SURFACE_LOST_KHR : dma_present_image(q, sl, k, &m, nw, ws)));
}

static volatile uint32_t cur_cmd = ~0u;
static void on_crash(int sig, siginfo_t *si, void *uc_)   /* a crash in the host driver or a replay thunk: name the command and the faulting
                                                              code (the guest then sees "ntgpu went away"); backtrace() stops at the signal frame */
{
    ucontext_t *uc = uc_; void *ip = (void *)uc->uc_mcontext.gregs[REG_RIP]; Dl_info di = { 0 }; dladdr(ip, &di);
    char b[400]; int n = snprintf(b, sizeof b, "[ntgpu] signal %d in %s: ip %p (%s+%#lx %s) addr %p\n", sig, cur_cmd < VKB_NCMD ? vkb_cmdname[cur_cmd] : "?",
                                  ip, di.dli_fname ? di.dli_fname : "?", (unsigned long)((char *)ip - (char *)di.dli_fbase), di.dli_sname ? di.dli_sname : "", si->si_addr);
    if (write(2, b, n)) {}
    /* walk the frame-pointer chain from the faulting context when it looks sane (drivers are often built without frame pointers) */
    uintptr_t *fp = (uintptr_t *)uc->uc_mcontext.gregs[REG_RBP];
    for (int i = 0; i < 16 && fp && !((uintptr_t)fp & 7) && (uintptr_t)fp > 0x10000; i++) {
        void *ra = (void *)fp[1]; Dl_info d2 = { 0 }; if (!dladdr(ra, &d2)) break;
        n = snprintf(b, sizeof b, "  #%d %p %s+%#lx %s\n", i, ra, d2.dli_fname, (unsigned long)((char *)ra - (char *)d2.dli_fbase), d2.dli_sname ? d2.dli_sname : "");
        if (write(2, b, n)) {}
        uintptr_t *nf = (uintptr_t *)fp[0]; if (nf <= fp) break; fp = nf;
    }
    _exit(128 + sig);
}
/* NT_GPU_PROF=1: every ~2 s, the host time spent per command (the top 8), and how busy the replay loop was (diagnostic) */
static int gprof; static double gp_t[VKB_NCMD + 1]; static unsigned gp_n[VKB_NCMD + 1]; static double gp_t0, gp_busy; static unsigned gp_rt, gp_ab;
static double gp_now(void) { struct timespec ts; clock_gettime(CLOCK_MONOTONIC, &ts); return ts.tv_sec + ts.tv_nsec * 1e-9; }
static double gw_busy[VKB_WAIT_N]; static unsigned gw_n[VKB_WAIT_N];   /* NT_GPU_PROF (racy reads by the report: diagnostic only) */
static void gp_report(double now)
{
    double el = now - gp_t0; if (el < 2.0) return;
    fprintf(stderr, "[ntgpu prof] %.1fs: replay busy %.0f%%, %u round trips/s, %u async batches/s; ms/s:", el, gp_busy * 100 / el, (unsigned)(gp_rt / el), (unsigned)(gp_ab / el));
    for (int k = 0; k < 8; k++) { int bi = -1; for (int i = 0; i <= VKB_NCMD; i++) if (gp_t[i] > 0 && (bi < 0 || gp_t[i] > gp_t[bi])) bi = i; if (bi < 0) break;
        fprintf(stderr, " %s %.1f (%u/s)", bi == VKB_NCMD ? "(bridge)" : vkb_cmdname[bi] + 2, gp_t[bi] * 1e3 / el, (unsigned)(gp_n[bi] / el)); gp_t[bi] = 0; }
    { double b = 0; unsigned n = 0; for (int k = 0; k < VKB_WAIT_N; k++) { b += gw_busy[k]; n += gw_n[k]; gw_busy[k] = 0; gw_n[k] = 0; }
      if (n) fprintf(stderr, " | wait threads %.1f (%u/s)", b * 1e3 / el, (unsigned)(n / el)); }
    fprintf(stderr, "\n"); memset(gp_t, 0, sizeof gp_t); memset(gp_n, 0, sizeof gp_n); gp_t0 = now; gp_busy = 0; gp_rt = 0; gp_ab = 0;
}
/* GPU waits off the replay loop (gpu/vkb_wire.h VKB_WAIT_OFF): thread k serves slot k. Only the driver's thread-safe wait entry points are
   used (resolved through vkGetDeviceProcAddr, no shared ntgpu state), so it runs alongside the replay loop. */
static void *wait_thread(void *arg)
{
    int k = (int)(intptr_t)arg; uint8_t *slot = shm + VKB_WAIT_OFF + (size_t)k * VKB_WAIT_STRIDE;
    struct vkb_wait *h = (struct vkb_wait *)slot; uint32_t *st = &h->state;
    VkDevice ld = VK_NULL_HANDLE; PFN_vkWaitForFences wf = NULL; PFN_vkWaitSemaphores ws = NULL;
    for (;;) {
        uint32_t s = __atomic_load_n(st, __ATOMIC_ACQUIRE);
        if (s != 1) { syscall(SYS_futex, st, FUTEX_WAIT, s, NULL, NULL, 0); continue; }
        double t0 = gprof ? gp_now() : 0;
        VkDevice d = (VkDevice)VKB_U2DH(h->device); uint32_t n = h->n; VkResult res = VK_ERROR_INITIALIZATION_FAILED;
        if (d != ld) { ld = d; wf = (PFN_vkWaitForFences)vkGetDeviceProcAddr(d, "vkWaitForFences");
            ws = (PFN_vkWaitSemaphores)vkGetDeviceProcAddr(d, "vkWaitSemaphores"); if (!ws) ws = (PFN_vkWaitSemaphores)vkGetDeviceProcAddr(d, "vkWaitSemaphoresKHR"); }
        const uint64_t *hs = (const uint64_t *)(slot + sizeof *h);
        if (n && n <= VKB_WAIT_MAXN) {
            if (h->cmd == VKB_WAIT_FENCES && wf) {
                VkFence f[VKB_WAIT_MAXN]; for (uint32_t i = 0; i < n; i++) f[i] = (VkFence)(uintptr_t)hs[i];
                res = wf(d, n, f, h->flags ? VK_TRUE : VK_FALSE, h->timeout);
            } else if (h->cmd == VKB_WAIT_SEMS && ws) {
                VkSemaphore sm[VKB_WAIT_MAXN]; for (uint32_t i = 0; i < n; i++) sm[i] = (VkSemaphore)(uintptr_t)hs[i];
                VkSemaphoreWaitInfo wi = { VK_STRUCTURE_TYPE_SEMAPHORE_WAIT_INFO, NULL, h->flags, n, sm, hs + n };
                res = ws(d, &wi, h->timeout);
            }
        }
        h->result = (uint32_t)res;
        if (gprof) { gw_busy[k] += gp_now() - t0; gw_n[k]++; }
        __atomic_store_n(st, 2, __ATOMIC_RELEASE);
        syscall(SYS_futex, st, FUTEX_WAKE, INT_MAX, NULL, NULL, 0);   /* not _PRIVATE: the waiter is ntlayer */
    }
    return NULL;
}
static void wait_start(void)
{
    if (getenv("NT_GPU_NOWAITCH")) return;
    for (int k = 0; k < VKB_WAIT_N; k++) {
        pthread_t t; pthread_attr_t a; pthread_attr_init(&a); pthread_attr_setstacksize(&a, 256 << 10);
        int e = pthread_create(&t, &a, wait_thread, (void *)(intptr_t)k); pthread_attr_destroy(&a);
        if (e) return;   /* no flag: the guest keeps the synchronous waits (threads already started stay idle) */
    }
    __atomic_or_fetch(&ctl->pad, VKB_CTLF_WAIT, __ATOMIC_RELEASE);
}
/* replays the records [u32 len][u32 cmd][params] in [q, qe); each one's reply goes to rb (rsz bytes), *wp is the last one's */
static void replay(uint8_t *q, uint8_t *qe, uint8_t *rb, size_t rsz, W *wp)
{
    *wp = (W){ 0 };
    while (qe - q >= 4) {
        uint32_t len; memcpy(&len, q, 4); q += 4;
        if (len > (size_t)(qe - q)) { fprintf(stderr, "[ntgpu] truncated request\n"); break; }
        ar_reset();
        R r = { q, q + len, 0 }; q += len;
        *wp = (W){ rb, rb + rsz, 0 };
        uint32_t id = r_u32(&r);
        if (id == VKB_CMD_MAPINFO) {
            uint64_t m = r_u64(&r), off = ~0ull;
            for (struct mem *x = meml; x; x = x->next) if ((uint64_t)(uintptr_t)x->m == m) off = x->gaddr ? VKB_MAPINFO_ABS | x->gaddr : x->off;
            w_u64(wp, off);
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
            w_u32(wp, (uint32_t)res);
        } else if (id == VKB_CMD_DMASC) {
            R peek = r; r_u64(&peek); uint32_t n = r_u32(&peek), sl = r_u32(&peek);
            if (!n && !peek.err) { dma_destroy(sl); w_u32(wp, VK_SUCCESS); } else dma_create(&r, wp);
        } else if (id == VKB_CMD_DMAPRESENT) {
            dma_present(&r, wp);
        } else if (id < VKB_NCMD && vkb_htab[id]) {
            if (vkb_trace) fprintf(stderr, "[ntgpu] %s\n", vkb_cmdname[id]);
            double t0 = gprof ? gp_now() : 0;
            cur_cmd = id; vkb_htab[id](&r, wp); cur_cmd = ~0u;
            if (gprof) { gp_t[id] += gp_now() - t0; gp_n[id]++; }
            if (r.err) fprintf(stderr, "[ntgpu] %s: malformed request\n", vkb_cmdname[id]);
        } else fprintf(stderr, "[ntgpu] unknown command %u\n", id);
    }
}
int main(int argc, char **argv)
{
    { struct sigaction sa = { 0 }; sa.sa_sigaction = on_crash; sa.sa_flags = SA_SIGINFO; int sg[] = { SIGSEGV, SIGBUS, SIGILL, SIGFPE, SIGABRT }; for (int i = 0; i < 5; i++) sigaction(sg[i], &sa, NULL); }
    if (argc < 3) { fprintf(stderr, "usage: ntgpu <memfd> <socket> (spawned by ntlayer)\n"); return 2; }
    int fd = atoi(argv[1]), sk = atoi(argv[2]); struct stat sb; g_sk = sk;
    vkb_trace = getenv("NT_GPU_TRACE") != NULL;
    if (fstat(fd, &sb) || (size_t)sb.st_size < VKB_HEAP_OFF) { fprintf(stderr, "[ntgpu] bad memfd\n"); return 1; }
    shm = mmap(NULL, sb.st_size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0); if (shm == MAP_FAILED) { perror("ntgpu: mmap"); return 1; }
    ctl = (struct vkb_ctl *)shm; if (ctl->magic != VKB_MAGIC) { fprintf(stderr, "[ntgpu] bad magic\n"); return 1; }
    shm_fd = fd;
    freel = calloc(1, sizeof *freel); freel->off = 0; freel->size = ctl->heap_size;
    gprof = getenv("NT_GPU_PROF") != NULL; if (gprof) gp_t0 = gp_now();
    wait_start();
    uint8_t *ascr = malloc(VKB_REP_SIZE);   /* replies of asynchronous batches: nobody reads them */
    if (ascr && !getenv("NT_GPU_NOASYNC")) __atomic_or_fetch(&ctl->pad, VKB_CTLF_ASYNC, __ATOMIC_RELEASE);
    struct vkb_async *as = (struct vkb_async *)(shm + VKB_ASYNC_OFF); uint32_t as_tail = 0;
    for (;;) {
        char b; ssize_t n = read(sk, &b, 1);
        if (n < 0 && errno == EINTR) continue;
        if (n != 1) return 0;   /* ntlayer exited */
        double c0 = gprof ? gp_now() : 0;
        W w;
        if (b == 2) {   /* an asynchronous batch (vkb_wire.h VKB_ASYNC_OFF): replay, publish done, no reply */
            uint32_t off = as->ent[as_tail % VKB_ASYNC_N].off, len = as->ent[as_tail % VKB_ASYNC_N].len;
            if (ascr && off <= VKB_REQ_SIZE && len <= VKB_REQ_SIZE - off) replay(shm + VKB_REQ_OFF + off, shm + VKB_REQ_OFF + off + len, ascr, VKB_REP_SIZE, &w);
            else fprintf(stderr, "[ntgpu] bad async batch %u+%u\n", off, len);
            __atomic_store_n(&as->done, ++as_tail, __ATOMIC_RELEASE);
            syscall(SYS_futex, &as->done, FUTEX_WAKE, INT_MAX, NULL, NULL, 0);   /* not _PRIVATE: the waiter is ntlayer */
            if (gprof) { double c1 = gp_now(); gp_busy += c1 - c0; gp_ab++; gp_report(c1); }
            continue;
        }
        /* records [u32 len][u32 cmd][params] at req_off: queued void commands first, the synchronous call last; its reply is the one kept */
        uint32_t ro = ctl->req_off <= VKB_REQ_SIZE ? ctl->req_off : VKB_REQ_SIZE, rl = ctl->req_len <= VKB_REQ_SIZE - ro ? ctl->req_len : 0;
        replay(shm + VKB_REQ_OFF + ro, shm + VKB_REQ_OFF + ro + rl, shm + VKB_REP_OFF, VKB_REP_SIZE, &w);
        ctl->rep_len = w.err || !w.p ? 0 : (uint32_t)(w.p - (shm + VKB_REP_OFF));
        if (w.err) fprintf(stderr, "[ntgpu] reply overflow\n");
        if (gprof) { double c1 = gp_now(); gp_busy += c1 - c0; gp_rt++; gp_report(c1); }
        if (nbarq) bar_flush();
        if (write(sk, &b, 1) != 1) return 0;
    }
}
