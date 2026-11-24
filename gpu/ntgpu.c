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
/* what the dmabuf swapchain (dma_create) needs; enabled on every device that has all of them (NT_DMABUF=0: not asked for) */
static const char *const dma_exts[] = { VK_KHR_EXTERNAL_MEMORY_FD_EXTENSION_NAME, VK_EXT_EXTERNAL_MEMORY_DMA_BUF_EXTENSION_NAME,
                                        VK_EXT_IMAGE_DRM_FORMAT_MODIFIER_EXTENSION_NAME, VK_KHR_IMAGE_FORMAT_LIST_EXTENSION_NAME };
#define NDMAX (sizeof dma_exts / sizeof *dma_exts)
/* NT_VKPACE=n (Session 8n, default 2): the guest's acquire waits while n of its presents are not retired by the compositor yet (frame
   callback of the commit that showed them, or dropped); 0 = never (Session 8m's latest-wins mailbox, which starves the compositor of GPU
   time when the game saturates it). Like Mesa's Wayland WSI FIFO wait for the previous frame callback, but for every present mode. */
static uint32_t dma_pace(void) { const char *e = getenv("NT_VKPACE"); return e && *e ? (uint32_t)atoi(e) : 2; }
static int dma_off(void) { const char *e = getenv("NT_DMABUF"); return e && *e == '0'; }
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

/* ---- zero-copy present (Session 8m): the swapchain images are ours, exportable dmabufs the viewer puts on a wl_subsurface ----
   Ownership of image k of slot s: guest (bit k clear in the freemask, after acquire) -> DMAPRESENT submits the app's wait semaphores and the
   image's fence on the app's queue and queues a job -> the waiter thread waits for the fence (the image is complete) and sends PRESENT ->
   the viewer attaches it and sends RELEASE once the compositor released the wl_buffer (or it was superseded / not shown) -> the reader thread
   sets bit k and FUTEX_WAKEs the freemask (the guest's acquire waits on it through ntlayer, 0xFEE op 2). Without a viewer the waiter frees the
   image itself. The main thread stays the only user of the queues; the threads only wait on/reset fences and do socket I/O. */
struct dslot {
    int used; uint32_t gen, n, fourcc, conn, held, inflight, vseq, drop; VkDevice d; uint64_t mod;   /* vseq + drop: retired presents (NT_VKPACE) */
    VkImage img[VKB_DMA_IMAGES]; VkDeviceMemory mem[VKB_DMA_IMAGES]; VkFence fence[VKB_DMA_IMAGES]; int fd[VKB_DMA_IMAGES];
};
static struct dslot dsl[VKB_DMA_MAX];
struct djob { uint32_t slot, image; struct vkb_vm_present m; };
#define DJOBS 256
static struct djob djq[DJOBS]; static uint32_t djh, djt;
static pthread_mutex_t dmx = PTHREAD_MUTEX_INITIALIZER; static pthread_cond_t dcv = PTHREAD_COND_INITIALIZER;
static int vsock = -1, vtried; static uint32_t vconn; static struct vkb_vm_mod *vmods; static uint32_t nvmods;
static volatile uint32_t *dma_word(uint32_t slot, int w) { return (volatile uint32_t *)(shm + VKB_DMA_OFF + (slot & 0xff) * VKB_DMA_STRIDE) + w; }
static void dma_free_img(uint32_t slot, uint32_t k)   /* under dmx */
{
    volatile uint32_t *fm = dma_word(slot, 0);
    __atomic_fetch_or(fm, 1u << k, __ATOMIC_SEQ_CST);
    syscall(SYS_futex, fm, FUTEX_WAKE, INT_MAX, NULL, NULL, 0);   /* not _PRIVATE: the waiter is ntlayer, another process on the same memfd */
}
static void dma_retired(uint32_t slot, struct dslot *s)   /* under dmx */
{
    volatile uint32_t *rw = dma_word(slot, 2);
    __atomic_store_n(rw, s->vseq + s->drop, __ATOMIC_SEQ_CST);
    syscall(SYS_futex, rw, FUTEX_WAKE, INT_MAX, NULL, NULL, 0);
}
static void *dma_reader(void *arg)
{
    int fd = (int)(intptr_t)arg;
    for (;;) {
        uint8_t b[64]; ssize_t n = recv(fd, b, sizeof b, 0);
        if (n < 0 && errno == EINTR) continue;
        if (n < 8) break;
        uint32_t t, sl; memcpy(&t, b, 4); memcpy(&sl, b + 4, 4);
        pthread_mutex_lock(&dmx);
        struct dslot *s = (sl & 0xff) < VKB_DMA_MAX ? &dsl[sl & 0xff] : NULL;
        if (s && (!s->used || s->gen != sl >> 8)) s = NULL;   /* a slot destroyed (and maybe reused) since */
        if (s && t == VKB_VM_RELEASE && n >= (ssize_t)sizeof(struct vkb_vm_release)) {
            struct vkb_vm_release m; memcpy(&m, b, sizeof m);
            if (m.image < s->n && (s->held & (1u << m.image))) { s->held &= ~(1u << m.image); dma_free_img(sl, m.image); }
        } else if (s && t == VKB_VM_FLAGS && n >= (ssize_t)sizeof(struct vkb_vm_flags)) {
            struct vkb_vm_flags m; memcpy(&m, b, sizeof m); __atomic_store_n(dma_word(sl, 1), m.flags & VKB_DMAF_MIRROR, __ATOMIC_SEQ_CST);
            if (m.flags & VKB_DMAF_MIRROR) dma_retired(sl, s);   /* the guest stops pacing on a hidden window: wake a waiting acquire */
        } else if (s && t == VKB_VM_FRAME && n >= (ssize_t)sizeof(struct vkb_vm_frame)) {
            struct vkb_vm_frame m; memcpy(&m, b, sizeof m);
            if ((int32_t)(m.seq - s->vseq) > 0) { s->vseq = m.seq; dma_retired(sl, s); }
        }
        pthread_mutex_unlock(&dmx);
    }
    /* the viewer went away: what it held is free, and from now on the guest's GDI mirror is the only picture of these swapchains */
    pthread_mutex_lock(&dmx);
    if (vsock == fd) {
        vsock = -1;
        for (uint32_t i = 0; i < VKB_DMA_MAX; i++) if (dsl[i].used) {
            uint32_t sl = i | dsl[i].gen << 8;
            __atomic_store_n(dma_word(sl, 1), VKB_DMAF_MIRROR, __ATOMIC_SEQ_CST); dma_retired(sl, &dsl[i]);
            for (uint32_t k = 0; k < dsl[i].n; k++) if (dsl[i].held & (1u << k)) dma_free_img(sl, k);
            dsl[i].held = 0;
        }
        if (vkb_trace) fprintf(stderr, "[ntgpu] dmabuf viewer gone\n");
    }
    pthread_mutex_unlock(&dmx);
    close(fd);
    return NULL;
}
static void *dma_waiter(void *arg)
{
    (void)arg;
    for (;;) {
        pthread_mutex_lock(&dmx);
        while (djh == djt) pthread_cond_wait(&dcv, &dmx);
        struct djob j = djq[djh % DJOBS]; struct dslot *s = &dsl[j.slot & 0xff];
        VkDevice d = s->d; VkFence f = s->fence[j.image];
        pthread_mutex_unlock(&dmx);
        VkResult r; while ((r = vkWaitForFences(d, 1, &f, VK_TRUE, 1000000000ull)) == VK_TIMEOUT) {}
        if (r != VK_SUCCESS) fprintf(stderr, "[ntgpu] dmabuf present: fence wait failed (%d)\n", (int)r);
        vkResetFences(d, 1, &f);
        pthread_mutex_lock(&dmx);
        djh++; s->inflight--;
        int sent = 0;
        if (r == VK_SUCCESS && vsock >= 0 && s->conn == vconn) {
            if (send(vsock, &j.m, sizeof j.m, MSG_DONTWAIT | MSG_NOSIGNAL) == (ssize_t)sizeof j.m) { s->held |= 1u << j.image; sent = 1; }
        }
        if (!sent) { dma_free_img(j.slot, j.image); s->drop++; dma_retired(j.slot, s); }
        pthread_cond_broadcast(&dcv);
        pthread_mutex_unlock(&dmx);
    }
    return NULL;
}
/* the viewer (ntview-wl) listens on "\0ntview-dmabuf-<ntlayer pid>" (it is ntlayer's child too); it answers with the formats it imports */
static int dma_connect(void)
{
    static pthread_t wt; static int wstarted;
    if (vsock >= 0) return 1;
    struct sockaddr_un a = { AF_UNIX }; int l = snprintf(a.sun_path + 1, sizeof a.sun_path - 1, "ntview-dmabuf-%d", (int)getppid());
    socklen_t al = (socklen_t)(offsetof(struct sockaddr_un, sun_path) + 1 + l);
    int fd = -1;
    /* the viewer starts lazily with the first frame: give it 250 ms the first time; ntlayer spawns one only under NT_PRESENT (ntk.inc), so no wait headless */
    for (int i = 0; i < (vtried || !getenv("NT_PRESENT") ? 1 : 25); i++) {
        fd = socket(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0);
        if (fd >= 0 && !connect(fd, (struct sockaddr *)&a, al)) break;
        if (fd >= 0) close(fd);
        fd = -1; usleep(10000);
    }
    vtried = 1;
    if (fd < 0) { if (vkb_trace) fprintf(stderr, "[ntgpu] no dmabuf viewer\n"); return 0; }
    struct pollfd p = { fd, POLLIN }; uint8_t *b = malloc(65536); ssize_t n = -1;
    if (poll(&p, 1, 500) == 1) n = recv(fd, b, 65536, 0);
    struct vkb_vm_mods *m = (struct vkb_vm_mods *)b;
    if (n < (ssize_t)sizeof *m || m->type != VKB_VM_MODS || (size_t)n < sizeof *m + (size_t)m->n * sizeof *m->m) { free(b); close(fd); return 0; }
    free(vmods); nvmods = m->n; vmods = malloc((nvmods ? nvmods : 1) * sizeof *vmods); memcpy(vmods, m->m, nvmods * sizeof *vmods); free(b);
    pthread_t rt;
    if (!wstarted) { if (pthread_create(&wt, NULL, dma_waiter, NULL)) { close(fd); return 0; } wstarted = 1; }
    pthread_mutex_lock(&dmx); vsock = fd; vconn++; pthread_mutex_unlock(&dmx);
    if (pthread_create(&rt, NULL, dma_reader, (void *)(intptr_t)fd)) { pthread_mutex_lock(&dmx); vsock = -1; pthread_mutex_unlock(&dmx); close(fd); return 0; }
    pthread_detach(rt);
    if (vkb_trace) fprintf(stderr, "[ntgpu] dmabuf viewer connected, %u format modifiers\n", nvmods);
    return 1;
}
static void dma_release(struct dslot *s)   /* the slot's Vulkan objects and fds (not under dmx; the waiter has no job of it) */
{
    for (uint32_t k = 0; k < VKB_DMA_IMAGES; k++) {
        if (s->img[k]) vkDestroyImage(s->d, s->img[k], NULL);
        if (s->mem[k]) vkFreeMemory(s->d, s->mem[k], NULL);
        if (s->fence[k]) vkDestroyFence(s->d, s->fence[k], NULL);
        if (s->fd[k] >= 0) close(s->fd[k]);
        s->img[k] = VK_NULL_HANDLE; s->mem[k] = VK_NULL_HANDLE; s->fence[k] = VK_NULL_HANDLE; s->fd[k] = -1;
    }
}
static uint32_t dma_fourcc(VkFormat f)   /* the DRM fourcc of the same bytes, alpha ignored (the swapchain is opaque) */
{
    switch (f) {
    case VK_FORMAT_B8G8R8A8_UNORM: case VK_FORMAT_B8G8R8A8_SRGB: return 0x34325258;   /* XR24: [B G R X] in memory */
    case VK_FORMAT_R8G8B8A8_UNORM: case VK_FORMAT_R8G8B8A8_SRGB: return 0x34324258;   /* XB24: [R G B X] */
    default: return 0;
    }
}
static int nv_compressed(uint64_t m) { return (m >> 56) == 3 && ((m >> 23) & 7) != 0; }   /* NVIDIA block-linear with compression */
/* DMASC (create): exportable images with a format modifier both the driver and the compositor take; reply (VkResult, slot, gdi_ms, images) */
static void dma_create(R *r, W *w)
{
    VkDevice d = (VkDevice)VKB_U2DH(r_u64(r)); uint32_t n = r_u32(r), width = r_u32(r), height = r_u32(r);
    VkFormat fmt = (VkFormat)r_u32(r); VkImageUsageFlags usage = r_u32(r); VkImageCreateFlags flags = r_u32(r); uint32_t nvf = r_u32(r);
    VkFormat *vf = vkb_alloc((size_t)(nvf ? nvf : 1) * sizeof *vf); if (nvf <= 64) r_get(r, vf, (size_t)nvf * 4); else r->err = 1;
    struct dev *x = dev_of(d); uint32_t fourcc = dma_fourcc(fmt), si = 0; VkResult res = VK_ERROR_INITIALIZATION_FAILED;
    const char *why = NULL;
    if (r->err || !n || n > VKB_DMA_IMAGES) why = "bad request";
    else if (!x || !x->dma) why = "device lacks the dmabuf extensions";
    else if (!fourcc) why = "format has no DRM fourcc";
    else if (!dma_connect()) why = "no viewer";
    if (!why) { for (si = 0; si < VKB_DMA_MAX && dsl[si].used; si++) {} if (si == VKB_DMA_MAX) why = "all slots used"; }
    PFN_vkGetMemoryFdKHR getfd = why ? NULL : (PFN_vkGetMemoryFdKHR)vkGetDeviceProcAddr(d, "vkGetMemoryFdKHR");
    PFN_vkGetImageDrmFormatModifierPropertiesEXT getmod = why ? NULL : (PFN_vkGetImageDrmFormatModifierPropertiesEXT)vkGetDeviceProcAddr(d, "vkGetImageDrmFormatModifierPropertiesEXT");
    if (!why && (!getfd || !getmod)) why = "no vkGetMemoryFdKHR";
    /* candidate modifiers: the driver's single-plane ones for this format that the compositor imports and that fit the usage, exportable */
    uint64_t *mods = NULL; uint32_t nm = 0;
    VkImageFormatListCreateInfo fl = { VK_STRUCTURE_TYPE_IMAGE_FORMAT_LIST_CREATE_INFO, NULL, nvf, vf };
    if (!why) {
        VkPhysicalDevice pd = x->ph->p;
        VkDrmFormatModifierPropertiesListEXT ml = { VK_STRUCTURE_TYPE_DRM_FORMAT_MODIFIER_PROPERTIES_LIST_EXT };
        VkFormatProperties2 fp = { VK_STRUCTURE_TYPE_FORMAT_PROPERTIES_2, &ml };
        vkGetPhysicalDeviceFormatProperties2(pd, fmt, &fp);
        ml.pDrmFormatModifierProperties = vkb_alloc((size_t)(ml.drmFormatModifierCount + 1) * sizeof *ml.pDrmFormatModifierProperties);
        vkGetPhysicalDeviceFormatProperties2(pd, fmt, &fp);
        mods = vkb_alloc((size_t)(ml.drmFormatModifierCount + 1) * 8);
        for (uint32_t i = 0; i < ml.drmFormatModifierCount; i++) {
            const VkDrmFormatModifierPropertiesEXT *p = &ml.pDrmFormatModifierProperties[i]; int ok = 0;
            if (p->drmFormatModifierPlaneCount != 1 || nv_compressed(p->drmFormatModifier)) continue;
            for (uint32_t k = 0; k < nvmods; k++) if (vmods[k].fourcc == fourcc && vmods[k].mod == p->drmFormatModifier) ok = 1;
            if (!ok) continue;
            VkPhysicalDeviceImageDrmFormatModifierInfoEXT mi = { VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_IMAGE_DRM_FORMAT_MODIFIER_INFO_EXT, nvf ? &fl : NULL, p->drmFormatModifier, VK_SHARING_MODE_EXCLUSIVE };
            VkPhysicalDeviceExternalImageFormatInfo ei = { VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_EXTERNAL_IMAGE_FORMAT_INFO, &mi, VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT };
            VkPhysicalDeviceImageFormatInfo2 ii = { VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_IMAGE_FORMAT_INFO_2, &ei, fmt, VK_IMAGE_TYPE_2D, VK_IMAGE_TILING_DRM_FORMAT_MODIFIER_EXT, usage, flags };
            VkExternalImageFormatProperties ep = { VK_STRUCTURE_TYPE_EXTERNAL_IMAGE_FORMAT_PROPERTIES };
            VkImageFormatProperties2 ip = { VK_STRUCTURE_TYPE_IMAGE_FORMAT_PROPERTIES_2, &ep };
            if (vkGetPhysicalDeviceImageFormatProperties2(pd, &ii, &ip) != VK_SUCCESS) continue;
            if (!(ep.externalMemoryProperties.externalMemoryFeatures & VK_EXTERNAL_MEMORY_FEATURE_EXPORTABLE_BIT)) continue;
            if (ip.imageFormatProperties.maxExtent.width < width || ip.imageFormatProperties.maxExtent.height < height) continue;
            mods[nm++] = p->drmFormatModifier;
        }
        if (!nm) why = "no common format modifier";
    }
    struct dslot *s = why ? NULL : &dsl[si];
    if (s) {
        uint32_t gen = s->gen; memset(s, 0, sizeof *s); s->gen = gen; s->d = d; s->n = n; s->fourcc = fourcc;
        for (uint32_t k = 0; k < VKB_DMA_IMAGES; k++) s->fd[k] = -1;
        VkImageDrmFormatModifierListCreateInfoEXT mlc = { VK_STRUCTURE_TYPE_IMAGE_DRM_FORMAT_MODIFIER_LIST_CREATE_INFO_EXT, nvf ? &fl : NULL, nm, mods };
        VkExternalMemoryImageCreateInfo emi = { VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_IMAGE_CREATE_INFO, &mlc, VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT };
        VkImageCreateInfo ic = { VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO, &emi, flags, VK_IMAGE_TYPE_2D, fmt, { width, height, 1 }, 1, 1, VK_SAMPLE_COUNT_1_BIT,
                                 VK_IMAGE_TILING_DRM_FORMAT_MODIFIER_EXT, usage, VK_SHARING_MODE_EXCLUSIVE, 0, NULL, VK_IMAGE_LAYOUT_UNDEFINED };
        VkFenceCreateInfo fc = { VK_STRUCTURE_TYPE_FENCE_CREATE_INFO };
        res = VK_SUCCESS;
        for (uint32_t k = 0; k < n && res == VK_SUCCESS; k++) {
            if ((res = vkCreateImage(d, &ic, NULL, &s->img[k])) != VK_SUCCESS) { why = "vkCreateImage"; break; }
            VkMemoryRequirements mr; vkGetImageMemoryRequirements(d, s->img[k], &mr);
            int t = -1; for (uint32_t i = 0; i < x->ph->mp.memoryTypeCount && t < 0; i++)
                if ((mr.memoryTypeBits & (1u << i)) && (x->ph->mp.memoryTypes[i].propertyFlags & VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT)) t = (int)i;
            for (uint32_t i = 0; i < x->ph->mp.memoryTypeCount && t < 0; i++) if (mr.memoryTypeBits & (1u << i)) t = (int)i;
            VkMemoryDedicatedAllocateInfo da = { VK_STRUCTURE_TYPE_MEMORY_DEDICATED_ALLOCATE_INFO, NULL, s->img[k], VK_NULL_HANDLE };
            VkExportMemoryAllocateInfo ea = { VK_STRUCTURE_TYPE_EXPORT_MEMORY_ALLOCATE_INFO, &da, VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT };
            VkMemoryAllocateInfo ma = { VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, &ea, mr.size, (uint32_t)t };
            if (t < 0 || (res = vkAllocateMemory(d, &ma, NULL, &s->mem[k])) != VK_SUCCESS) { why = "vkAllocateMemory"; if (t < 0) res = VK_ERROR_OUT_OF_DEVICE_MEMORY; break; }
            if ((res = vkBindImageMemory(d, s->img[k], s->mem[k], 0)) != VK_SUCCESS) { why = "vkBindImageMemory"; break; }
            VkMemoryGetFdInfoKHR gi = { VK_STRUCTURE_TYPE_MEMORY_GET_FD_INFO_KHR, NULL, s->mem[k], VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT };
            if ((res = getfd(d, &gi, &s->fd[k])) != VK_SUCCESS) { why = "vkGetMemoryFdKHR"; break; }
            if ((res = vkCreateFence(d, &fc, NULL, &s->fence[k])) != VK_SUCCESS) { why = "vkCreateFence"; break; }
        }
        struct vkb_vm_add m = { VKB_VM_ADD, si | s->gen << 8, n, width, height, fourcc };
        if (res == VK_SUCCESS) {
            VkImageDrmFormatModifierPropertiesEXT mp = { VK_STRUCTURE_TYPE_IMAGE_DRM_FORMAT_MODIFIER_PROPERTIES_EXT };
            VkImageSubresource sr = { VK_IMAGE_ASPECT_MEMORY_PLANE_0_BIT_EXT, 0, 0 }; VkSubresourceLayout lay;
            if ((res = getmod(d, s->img[0], &mp)) != VK_SUCCESS) why = "vkGetImageDrmFormatModifierPropertiesEXT";
            vkGetImageSubresourceLayout(d, s->img[0], &sr, &lay);
            s->mod = m.mod = mp.drmFormatModifier; m.offset = (uint32_t)lay.offset; m.stride = (uint32_t)lay.rowPitch;
            for (uint32_t k = 1; k < n && res == VK_SUCCESS; k++) {   /* one modifier and layout for all images (same create info) */
                VkImageDrmFormatModifierPropertiesEXT mk = { VK_STRUCTURE_TYPE_IMAGE_DRM_FORMAT_MODIFIER_PROPERTIES_EXT };
                if (getmod(d, s->img[k], &mk) != VK_SUCCESS || mk.drmFormatModifier != m.mod) { res = VK_ERROR_INITIALIZATION_FAILED; why = "images got different modifiers"; }
            }
        }
        if (res == VK_SUCCESS) {   /* hand the fds to the viewer */
            char cb[CMSG_SPACE(sizeof(int) * VKB_DMA_IMAGES)]; memset(cb, 0, sizeof cb);
            struct iovec iv = { &m, sizeof m }; struct msghdr mh = { NULL, 0, &iv, 1, cb, CMSG_SPACE(sizeof(int) * n), 0 };
            struct cmsghdr *c = CMSG_FIRSTHDR(&mh); c->cmsg_level = SOL_SOCKET; c->cmsg_type = SCM_RIGHTS; c->cmsg_len = CMSG_LEN(sizeof(int) * n);
            memcpy(CMSG_DATA(c), s->fd, sizeof(int) * n);
            pthread_mutex_lock(&dmx);
            if (vsock < 0 || sendmsg(vsock, &mh, MSG_NOSIGNAL) != (ssize_t)sizeof m) { res = VK_ERROR_INITIALIZATION_FAILED; why = "viewer send failed"; }
            else {
                s->used = 1; s->conn = vconn;
                __atomic_store_n(dma_word(si, 1), 0, __ATOMIC_SEQ_CST); s->vseq = s->drop = 0;
                __atomic_store_n(dma_word(si, 2), 0, __ATOMIC_SEQ_CST); __atomic_store_n(dma_word(si, 3), dma_pace(), __ATOMIC_SEQ_CST);
                __atomic_store_n(dma_word(si, 0), (1u << n) - 1, __ATOMIC_SEQ_CST);
            }
            pthread_mutex_unlock(&dmx);
        }
        if (res != VK_SUCCESS) { dma_release(s); if (res == VK_SUCCESS) res = VK_ERROR_INITIALIZATION_FAILED; }
        else if (vkb_trace) fprintf(stderr, "[ntgpu] dmabuf swapchain %u: %u x %ux%u fourcc %#x modifier %#llx stride %u\n", si, n, width, height, fourcc, (unsigned long long)m.mod, m.stride);
    }
    if (why) fprintf(stderr, "[ntgpu] dmabuf swapchain unavailable (%s): GDI present\n", why);
    const char *g = getenv("NT_DMABUF_GDI_MS");
    w_u32(w, (uint32_t)res); w_u32(w, s && res == VK_SUCCESS ? si | s->gen << 8 : 0); w_u32(w, g ? (uint32_t)atoi(g) : 250);
    for (uint32_t k = 0; k < n && k < VKB_DMA_IMAGES; k++) w_u64(w, res == VK_SUCCESS ? (uint64_t)(uintptr_t)s->img[k] : 0);
}
static struct dslot *dma_slot(uint32_t sl) { struct dslot *s = (sl & 0xff) < VKB_DMA_MAX ? &dsl[sl & 0xff] : NULL; return s && s->used && s->gen == sl >> 8 ? s : NULL; }
static void dma_destroy(uint32_t sl)
{
    pthread_mutex_lock(&dmx);
    struct dslot *s = dma_slot(sl);
    if (!s) { pthread_mutex_unlock(&dmx); return; }
    while (s->inflight) pthread_cond_wait(&dcv, &dmx);   /* the waiter is done with its fences */
    if (vsock >= 0 && s->conn == vconn) { struct vkb_vm_del m = { VKB_VM_DEL, sl }; if (send(vsock, &m, sizeof m, MSG_NOSIGNAL) < 0) {} }
    s->used = 0; s->gen = (s->gen + 1) & 0xffffff; s->held = 0;
    __atomic_store_n(dma_word(sl, 0), 0, __ATOMIC_SEQ_CST); __atomic_store_n(dma_word(sl, 1), 0, __ATOMIC_SEQ_CST);
    __atomic_store_n(dma_word(sl, 2), 0, __ATOMIC_SEQ_CST); __atomic_store_n(dma_word(sl, 3), 0, __ATOMIC_SEQ_CST);
    pthread_mutex_unlock(&dmx);
    dma_release(s);   /* the compositor keeps its own references to buffers it still shows */
}
/* DMAPRESENT: the app's wait semaphores and the image's fence on its queue (no commands), then the waiter passes it on */
static void dma_present(R *r, W *w)
{
    VkQueue q = (VkQueue)VKB_U2DH(r_u64(r)); uint32_t sl = r_u32(r), k = r_u32(r);
    struct vkb_vm_present m = { VKB_VM_PRESENT, sl, k, r_u32(r) }; m.x = (int32_t)r_u32(r); m.y = (int32_t)r_u32(r); m.w = r_u32(r); m.h = r_u32(r);
    uint32_t nw = r_u32(r); VkSemaphore *ws = vkb_alloc((size_t)(nw ? nw : 1) * sizeof *ws); VkPipelineStageFlags *st = vkb_alloc((size_t)(nw ? nw : 1) * sizeof *st);
    for (uint32_t i = 0; i < nw && i < 64; i++) { ws[i] = (VkSemaphore)(uintptr_t)r_u64(r); st[i] = VK_PIPELINE_STAGE_ALL_COMMANDS_BIT; }
    struct dslot *s = dma_slot(sl);
    if (r->err || nw > 64 || !s || k >= s->n) { w_u32(w, (uint32_t)VK_ERROR_SURFACE_LOST_KHR); return; }
    VkSubmitInfo si = { VK_STRUCTURE_TYPE_SUBMIT_INFO, NULL, nw, ws, st, 0, NULL, 0, NULL };
    VkResult res = vkQueueSubmit(q, 1, &si, s->fence[k]);
    if (res == VK_SUCCESS) {
        pthread_mutex_lock(&dmx);
        djq[djt++ % DJOBS] = (struct djob){ sl, k, m }; s->inflight++;
        pthread_cond_broadcast(&dcv);
        pthread_mutex_unlock(&dmx);
    }
    w_u32(w, (uint32_t)res);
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
