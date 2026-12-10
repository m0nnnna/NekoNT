/* vkd_host.inc - ntlayer-direct only (NT_VKD): the host Vulkan driver in this process. Loading it, the wrappers of dispatchable handles, the
   per-instance and per-device function tables, and the commands the generator leaves to us (gpu/gen_vkd.py: HAND). Everything here except
   vkd_open / vkd_load runs inside a driver call (vkd_gate.inc). */
#include <dlfcn.h>
#include "vkd_wire.h"

/* ---- per-call scratch: unwrapped copies of the program's arrays and structs (valid until vkd_scratch_reset at the end of the call) ---- */
static __thread u8 vkd_sbuf[32 << 10] __attribute__((aligned(16))); static __thread size_t vkd_sused;
struct vkd_big { struct vkd_big *next; u64 pad; }; static __thread struct vkd_big *vkd_sbig;
static void *vkd_alloc(size_t n)
{
    n = (n + 15) & ~(size_t)15;
    if (n <= sizeof vkd_sbuf - vkd_sused) { void *p = vkd_sbuf + vkd_sused; vkd_sused += n; return p; }
    struct vkd_big *b = malloc(sizeof *b + n); if (!b) { fprintf(stderr, "[gpu] direct: out of memory (%zu bytes)\n", n); _exit(96); }
    b->next = vkd_sbig; vkd_sbig = b; return b + 1;
}
static void *vkd_copy(const void *p, size_t n) { void *c = vkd_alloc(n); memcpy(c, p, n); return c; }
static void vkd_scratch_reset(void) { vkd_sused = 0; while (vkd_sbig) { struct vkd_big *b = vkd_sbig; vkd_sbig = b->next; free(b); } }

/* ---- dispatchable handle wrappers ---- */
/* A queue is externally synchronized: the program sees to that for its own calls, but the window code also submits on the program's queues
   (vkAcquireNextImageKHR's signal, the GDI mirror's copy), outside any lock of the program's. Through the bridge one replay thread serialized
   everything; here each queue has a lock. It is only ever held inside a driver call, so a suspended or terminated thread has let go of it.
   The host's own fields follow what the guest knows of a wrapper. */
struct vkd_objx { struct vkd_obj o; pthread_mutex_t qm; struct vkd_objx *qnext; volatile int qbusy, isq; };
static void vkd_queue_enter(struct vkd_obj *q)
{
    struct vkd_objx *x = (struct vkd_objx *)q;
    pthread_mutex_lock(&x->qm);
    if (__atomic_fetch_add(&x->qbusy, 1, __ATOMIC_SEQ_CST)) { static int said; if (getenv("NT_VKD_QCHECK") && !__atomic_exchange_n(&said, 1, __ATOMIC_RELAXED)) fprintf(stderr, "[gpu] direct: concurrent queue use\n"); }
}
static void vkd_queue_leave(struct vkd_obj *q) { struct vkd_objx *x = (struct vkd_objx *)q; __atomic_fetch_sub(&x->qbusy, 1, __ATOMIC_SEQ_CST); pthread_mutex_unlock(&x->qm); }
#define VKD_NB 1024
static struct vkd_obj *vkd_objs[VKD_NB]; static pthread_mutex_t vkd_obj_lk = PTHREAD_MUTEX_INITIALIZER;
static u64 vkd_h(const void *p) { return p ? ((const struct vkd_obj *)p)->host : 0; }
/* the wrapper of a host handle; one whose object is gone is reused when the driver reuses the handle value (and gets the new table) */
static void *vkd_wrap(u64 host, struct vkd_disp *disp)
{
    if (!host) return NULL;
    pthread_mutex_lock(&vkd_obj_lk);
    struct vkd_obj **b = &vkd_objs[(host >> 4) % VKD_NB], *o = *b;
    while (o && o->host != host) o = o->next;
    if (!o) { o = calloc(1, sizeof(struct vkd_objx)); pthread_mutex_init(&((struct vkd_objx *)o)->qm, NULL); o->loader_data = (void *)(uintptr_t)VKD_LOADER_MAGIC; o->host = host; o->next = *b; *b = o; }
    o->disp = disp;
    pthread_mutex_unlock(&vkd_obj_lk);
    return o;
}
/* queue wrappers are also listed, for vkDeviceWaitIdle (every queue of the device is externally synchronized there too). They are never freed. */
static struct vkd_objx *vkd_queues;
static void *vkd_wrap_queue(u64 host, struct vkd_disp *disp)
{
    struct vkd_objx *x = vkd_wrap(host, disp); if (!x) return NULL;
    pthread_mutex_lock(&vkd_obj_lk);
    if (!x->isq) { x->isq = 1; x->qnext = vkd_queues; __atomic_store_n(&vkd_queues, x, __ATOMIC_RELEASE); }
    pthread_mutex_unlock(&vkd_obj_lk);
    return x;
}
/* all of one device's queues (those that share its function table), always in list order; one such taker at a time */
static pthread_mutex_t vkd_allq_lk = PTHREAD_MUTEX_INITIALIZER;
#define VKD_MAXQ 64
static __thread struct vkd_objx *vkd_held[VKD_MAXQ]; static __thread int vkd_nheld;
static void vkd_device_queues_enter(struct vkd_obj *dev)
{
    pthread_mutex_lock(&vkd_allq_lk); vkd_nheld = 0;
    for (struct vkd_objx *x = __atomic_load_n(&vkd_queues, __ATOMIC_ACQUIRE); x && vkd_nheld < VKD_MAXQ; x = x->qnext)
        if (x->o.disp == dev->disp) { vkd_queue_enter(&x->o); vkd_held[vkd_nheld++] = x; }
}
static void vkd_device_queues_leave(void) { while (vkd_nheld) vkd_queue_leave(&vkd_held[--vkd_nheld]->o); pthread_mutex_unlock(&vkd_allq_lk); }
static void vkd_obj_free(const void *w)
{
    if (!w) return;
    pthread_mutex_lock(&vkd_obj_lk);
    for (struct vkd_obj **p = &vkd_objs[(((const struct vkd_obj *)w)->host >> 4) % VKD_NB]; *p; p = &(*p)->next)
        if (*p == w) { struct vkd_obj *o = *p; *p = o->next; free(o); break; }
    pthread_mutex_unlock(&vkd_obj_lk);
}
static u64 vkd_object(VkObjectType t, u64 h)   /* a (type, uint64 handle) pair: only dispatchable types are wrapped */
{
    return t == VK_OBJECT_TYPE_INSTANCE || t == VK_OBJECT_TYPE_PHYSICAL_DEVICE || t == VK_OBJECT_TYPE_DEVICE || t == VK_OBJECT_TYPE_QUEUE ||
           t == VK_OBJECT_TYPE_COMMAND_BUFFER ? vkd_h((const void *)(uintptr_t)h) : h;
}
struct vkd_disp;
static struct vkd_disp *vkd_globalp;
#define vkd_global (*vkd_globalp)
#include "vkd_gen.h"
static PFN_vkGetInstanceProcAddr vkd_gipa_host; static PFN_vkGetDeviceProcAddr vkd_gdpa_host;
static void vkd_fill_table(struct vkd_disp *d, VkInstance i, VkDevice dev)   /* dev: only the device-level entries, from the device */
{
    for (size_t k = 0; k < sizeof vkd_fill / sizeof *vkd_fill; k++) {
        if (dev && !vkd_fill[k].dev) continue;
        PFN_vkVoidFunction f = NULL;
        for (const char *n = vkd_fill[k].names; *n && !f; n += strlen(n) + 1) f = dev ? vkd_gdpa_host(dev, n) : vkd_gipa_host(i, n);
        *(PFN_vkVoidFunction *)((u8 *)d + vkd_fill[k].off) = f;
    }
}

/* ---- zero-copy present (gpu/vk_dmabuf.inc, shared with ntgpu): the same threads and viewer protocol, in this process ---- */
#include <sys/un.h>
#include <linux/futex.h>
#include <limits.h>
static u32 vkd_dmaw[VKB_DMA_MAX][VKB_DMA_STRIDE / 4] __attribute__((aligned(64)));   /* the slots' control words */
static volatile u32 *dma_word(u32 slot, int w) { return (volatile u32 *)vkd_dmaw[(slot & 0xff) % VKB_DMA_MAX] + w; }
/* the viewer is a child of the session's presenter (the first process, or whichever took over), not of every process */
static int dma_owner_pid(void) { int p = (kp_fd >= 0 && kp_h) ? kp_h->reg.presenter : 0; return p > 0 ? p : (int)getpid(); }
#define DMA_ALLOC(n) vkd_alloc(n)
#define DMA_TAG "[gpu]"
static int vkd_dma_tracing(void) { static int t = -1; if (t < 0) t = getenv("NT_GPU_TRACE") != NULL; return t; }
#define dma_trace vkd_dma_tracing()
/* the entry points the shared code names: the loader's exported trampolines, which work for any instance and device */
#define VKD_DMA_FNS(F) F(vkCreateImage) F(vkDestroyImage) F(vkGetImageMemoryRequirements) F(vkAllocateMemory) F(vkFreeMemory) F(vkBindImageMemory) \
    F(vkCreateFence) F(vkDestroyFence) F(vkWaitForFences) F(vkResetFences) F(vkQueueSubmit) F(vkGetImageSubresourceLayout) \
    F(vkGetPhysicalDeviceFormatProperties2) F(vkGetPhysicalDeviceImageFormatProperties2) F(vkGetDeviceProcAddr)
#define VKD_DMA_DECL(n) static PFN_##n vkd_dma_##n;
VKD_DMA_FNS(VKD_DMA_DECL)
static int vkd_dma_load(void *lib)
{
    int ok = 1;
#define VKD_DMA_SYM(n) if (!(vkd_dma_##n = (PFN_##n)dlsym(lib, #n))) ok = 0;
    VKD_DMA_FNS(VKD_DMA_SYM)
    return ok;
}
#define vkCreateImage vkd_dma_vkCreateImage
#define vkDestroyImage vkd_dma_vkDestroyImage
#define vkGetImageMemoryRequirements vkd_dma_vkGetImageMemoryRequirements
#define vkAllocateMemory vkd_dma_vkAllocateMemory
#define vkFreeMemory vkd_dma_vkFreeMemory
#define vkBindImageMemory vkd_dma_vkBindImageMemory
#define vkCreateFence vkd_dma_vkCreateFence
#define vkDestroyFence vkd_dma_vkDestroyFence
#define vkWaitForFences vkd_dma_vkWaitForFences
#define vkResetFences vkd_dma_vkResetFences
#define vkQueueSubmit vkd_dma_vkQueueSubmit
#define vkGetImageSubresourceLayout vkd_dma_vkGetImageSubresourceLayout
#define vkGetPhysicalDeviceFormatProperties2 vkd_dma_vkGetPhysicalDeviceFormatProperties2
#define vkGetPhysicalDeviceImageFormatProperties2 vkd_dma_vkGetPhysicalDeviceImageFormatProperties2
#define vkGetDeviceProcAddr vkd_dma_vkGetDeviceProcAddr
#include "vk_dmabuf.inc"
#undef vkCreateImage
#undef vkDestroyImage
#undef vkGetImageMemoryRequirements
#undef vkAllocateMemory
#undef vkFreeMemory
#undef vkBindImageMemory
#undef vkCreateFence
#undef vkDestroyFence
#undef vkWaitForFences
#undef vkResetFences
#undef vkQueueSubmit
#undef vkGetImageSubresourceLayout
#undef vkGetPhysicalDeviceFormatProperties2
#undef vkGetPhysicalDeviceImageFormatProperties2
#undef vkGetDeviceProcAddr
/* what dma_create_images needs to know about a device */
struct vkd_dev { struct vkd_dev *next; VkDevice d; VkPhysicalDevice pd; VkPhysicalDeviceMemoryProperties mp; int dma; };
static struct vkd_dev *vkd_devs; static pthread_mutex_t vkd_dev_lk = PTHREAD_MUTEX_INITIALIZER;
static struct vkd_dev *vkd_dev_of(VkDevice d)
{
    pthread_mutex_lock(&vkd_dev_lk); struct vkd_dev *x = vkd_devs; while (x && x->d != d) x = x->next; pthread_mutex_unlock(&vkd_dev_lk); return x;
}
static MS VkResult vkd_nkd_dmaCreate(struct vkd_obj *dv, struct vkd_dma_create *c)
{
    struct vkd_dev *x = vkd_dev_of((VkDevice)dv->host); u32 slot = 0, gms = 0; u64 images[VKB_DMA_IMAGES] = { 0 };
    VkResult r = dma_create_images((VkDevice)dv->host, x ? x->pd : VK_NULL_HANDLE, x ? &x->mp : NULL, x && x->dma, c->n, c->width, c->height, (VkFormat)c->format,
                                   c->usage, c->flags, c->nviewfmts <= 64 ? c->nviewfmts : 0, (const VkFormat *)c->viewfmts, c->nviewfmts > 64, &slot, &gms, images);
    c->slot = slot; c->gdi_ms = gms; for (int k = 0; k < VKB_DMA_IMAGES && k < 8; k++) c->images[k] = images[k];
    c->words = dma_word(slot, 0);
    vkd_scratch_reset();
    return r;
}
static MS void vkd_nkd_dmaDestroy(u32 slot) { dma_destroy(slot); }
static MS VkResult vkd_nkd_dmaPresent(struct vkd_obj *q, const struct vkd_dma_present *p)
{
    struct vkb_vm_present m = { VKB_VM_PRESENT, p->slot, p->image, p->hwnd }; m.x = p->x; m.y = p->y; m.w = p->w; m.h = p->h;
    VkSemaphore ws[64]; for (u32 i = 0; i < p->nwait && i < 64; i++) ws[i] = (VkSemaphore)(uintptr_t)p->waits[i];
    vkd_queue_enter(q);
    VkResult res = dma_present_image((VkQueue)q->host, p->slot, p->image, &m, p->nwait, ws);
    vkd_queue_leave(q);
    return res;
}
static MS void vkd_nkd_dmaWait(volatile u32 *a, u32 expect, u32 ms)
{
    if (((u64)a & 3) || (u64)a < (u64)vkd_dmaw || (u64)a >= (u64)vkd_dmaw + sizeof vkd_dmaw) return;
    if (ms > 1000) ms = 1000;
    struct timespec ts = { ms / 1000, (long)(ms % 1000) * 1000000 };
    syscall(SYS_futex, (u32 *)a, FUTEX_WAIT, expect, &ts, NULL, 0);
}

/* ---- create / destroy ---- */
/* allocation and debug callbacks never reach the driver (it must not call back into Windows code). Chain structs with a callback are taken out
   for the duration of the call: their sizes are unknown here, so the program's chain is relinked and then restored. */
struct vkd_cut { VkBaseOutStructure *prev, *node; };
static int vkd_cut_callbacks(const void *head, struct vkd_cut *cut, int max)
{
    int n = 0;
    for (VkBaseOutStructure *prev = (VkBaseOutStructure *)head; prev && prev->pNext && n < max; ) {
        VkBaseOutStructure *x = prev->pNext; int cb = 0;
        for (size_t k = 0; vkd_callback_stypes[k] != VK_STRUCTURE_TYPE_MAX_ENUM; k++) if (x->sType == vkd_callback_stypes[k]) cb = 1;
        if (cb) { cut[n].prev = prev; cut[n].node = x; n++; prev->pNext = x->pNext; } else prev = x;
    }
    return n;
}
static void vkd_uncut(struct vkd_cut *cut, int n) { while (n--) cut[n].prev->pNext = cut[n].node; }
static MS VkResult hd_vkCreateInstance(const VkInstanceCreateInfo *ci, const VkAllocationCallbacks *a, VkInstance *pi)
{
    (void)a;
    VkInstanceCreateInfo c = *ci; VkApplicationInfo ai = { VK_STRUCTURE_TYPE_APPLICATION_INFO };
    if (ci->pApplicationInfo) ai = *ci->pApplicationInfo;
    if (ai.apiVersion < VK_API_VERSION_1_1) ai.apiVersion = VK_API_VERSION_1_1;   /* as the bridge does (ntgpu.c hk_vkCreateInstance) */
    c.pApplicationInfo = &ai;
    struct vkd_cut cut[8]; int n = vkd_cut_callbacks(&c, cut, 8);
    VkInstance h = VK_NULL_HANDLE; VkResult r = vkd_global.vkCreateInstance(&c, NULL, &h);
    vkd_uncut(cut, n);
    hostsys_scan();   /* the driver's libraries are loaded now */
    if (r == VK_SUCCESS) { struct vkd_disp *d = calloc(1, sizeof *d); vkd_fill_table(d, h, VK_NULL_HANDLE); *pi = (VkInstance)vkd_wrap((u64)h, d); }
    return r;
}
/* the tables are kept: wrappers of this instance's physical devices may still point at them until their handle values are reused */
static MS void hd_vkDestroyInstance(VkInstance i, const VkAllocationCallbacks *a)
{
    (void)a; struct vkd_obj *o = (struct vkd_obj *)i; if (!o) return;
    o->disp->vkDestroyInstance((VkInstance)o->host, NULL); vkd_obj_free(o);
}
static MS VkResult hd_vkCreateDevice(VkPhysicalDevice pd, const VkDeviceCreateInfo *ci, const VkAllocationCallbacks *a, VkDevice *pdev)
{
    (void)a; struct vkd_obj *o = (struct vkd_obj *)pd;
    VkDeviceCreateInfo c = *ci;
    struct vkd_cut cut[8]; int n = vkd_cut_callbacks(&c, cut, 8);
    /* VkDeviceGroupDeviceCreateInfo holds physical devices: point it at unwrapped copies for the call */
    VkDeviceGroupDeviceCreateInfo *group = NULL; const VkPhysicalDevice *group_was = NULL;
    for (VkBaseOutStructure *p = (VkBaseOutStructure *)c.pNext; p; p = p->pNext)
        if (p->sType == VK_STRUCTURE_TYPE_DEVICE_GROUP_DEVICE_CREATE_INFO) group = (VkDeviceGroupDeviceCreateInfo *)p;
    if (group && group->pPhysicalDevices) {
        group_was = group->pPhysicalDevices; VkPhysicalDevice *u = vkd_alloc((size_t)group->physicalDeviceCount * sizeof *u);
        for (u32 k = 0; k < group->physicalDeviceCount; k++) u[k] = (VkPhysicalDevice)vkd_h(group_was[k]);
        group->pPhysicalDevices = u;
    }
    /* what the zero-copy swapchain needs, when the device has all of it (NT_DMABUF=0: not asked for), as the bridge does */
    int dma = !dma_off();
    if (dma) {
        u32 ne = 0; VkExtensionProperties *have = NULL;
        if (o->disp->vkEnumerateDeviceExtensionProperties((VkPhysicalDevice)o->host, NULL, &ne, NULL) == VK_SUCCESS && ne) {
            have = vkd_alloc((size_t)ne * sizeof *have);
            if (o->disp->vkEnumerateDeviceExtensionProperties((VkPhysicalDevice)o->host, NULL, &ne, have) != VK_SUCCESS) ne = 0;
        }
        for (size_t k = 0; k < NDMAX && dma; k++) { int f = 0; for (u32 i = 0; i < ne && have; i++) if (!strcmp(have[i].extensionName, dma_exts[k])) f = 1; if (!f) dma = 0; }
    }
    if (dma) {
        const char **en = vkd_alloc((size_t)(c.enabledExtensionCount + NDMAX) * sizeof *en);
        for (u32 i = 0; i < c.enabledExtensionCount; i++) en[i] = c.ppEnabledExtensionNames[i];
        for (size_t k = 0; k < NDMAX; k++) { int on = 0; for (u32 i = 0; i < c.enabledExtensionCount; i++) if (!strcmp(en[i], dma_exts[k])) on = 1; if (!on) en[c.enabledExtensionCount++] = dma_exts[k]; }
        c.ppEnabledExtensionNames = en;
    }
    VkDevice h = VK_NULL_HANDLE; VkResult r = o->disp->vkCreateDevice((VkPhysicalDevice)o->host, &c, NULL, &h);
    if (group_was) group->pPhysicalDevices = group_was;
    vkd_uncut(cut, n);
    hostsys_scan();
    if (r == VK_SUCCESS) {
        struct vkd_disp *d = malloc(sizeof *d); *d = *o->disp; vkd_fill_table(d, VK_NULL_HANDLE, h);
        *pdev = (VkDevice)vkd_wrap((u64)h, d);
        struct vkd_dev *x = calloc(1, sizeof *x); x->d = h; x->pd = (VkPhysicalDevice)o->host; x->dma = dma;
        o->disp->vkGetPhysicalDeviceMemoryProperties(x->pd, &x->mp);
        pthread_mutex_lock(&vkd_dev_lk); x->next = vkd_devs; vkd_devs = x; pthread_mutex_unlock(&vkd_dev_lk);
    }
    vkd_scratch_reset();
    return r;
}
static MS void hd_vkDestroyDevice(VkDevice dv, const VkAllocationCallbacks *a)
{
    (void)a; struct vkd_obj *o = (struct vkd_obj *)dv; if (!o) return;
    pthread_mutex_lock(&vkd_dev_lk);
    for (struct vkd_dev **pp = &vkd_devs; *pp; pp = &(*pp)->next) if ((*pp)->d == (VkDevice)o->host) { struct vkd_dev *x = *pp; *pp = x->next; free(x); break; }
    pthread_mutex_unlock(&vkd_dev_lk);
    o->disp->vkDestroyDevice((VkDevice)o->host, NULL); vkd_obj_free(o);   /* queue / command buffer wrappers: reused with their handle values */
}
static MS void hd_vkFreeCommandBuffers(VkDevice dv, VkCommandPool pool, uint32_t n, const VkCommandBuffer *cb)
{
    struct vkd_obj *o = (struct vkd_obj *)dv;
    VkCommandBuffer *u = vkd_alloc((size_t)(n ? n : 1) * sizeof *u); for (u32 k = 0; k < n; k++) u[k] = cb ? (VkCommandBuffer)vkd_h(cb[k]) : NULL;
    o->disp->vkFreeCommandBuffers((VkDevice)o->host, pool, n, u);
    for (u32 k = 0; k < n; k++) if (cb && cb[k]) vkd_obj_free(cb[k]);
    vkd_scratch_reset();
}

/* ---- the table the guest asks for addresses ---- */
enum { VKD_ID_nkd_dmaCreate = VKD_NID_VK, VKD_ID_nkd_dmaDestroy, VKD_ID_nkd_dmaPresent, VKD_ID_nkd_dmaWait, VKD_NID };
static u64 vkd_stub_addr(int id);
static int vkd_ncmp(const void *k, const void *e) { return strcmp((const char *)k, ((const struct vkd_name *)e)->name); }
static MS void *vkd_gipa(const char *name)
{
    if (!name) return NULL;
    if (name[0] == 'n' && name[1] == 'k') {
        static const struct vkd_name own[] = { { "nkd_dmaCreate", VKD_ID_nkd_dmaCreate }, { "nkd_dmaDestroy", VKD_ID_nkd_dmaDestroy },
                                               { "nkd_dmaPresent", VKD_ID_nkd_dmaPresent }, { "nkd_dmaWait", VKD_ID_nkd_dmaWait } };
        for (size_t i = 0; i < sizeof own / sizeof *own; i++) if (!strcmp(name, own[i].name)) return (void *)vkd_stub_addr((int)own[i].id);
        return NULL;
    }
    const struct vkd_name *e = bsearch(name, vkd_names, sizeof vkd_names / sizeof *vkd_names, sizeof *vkd_names, vkd_ncmp);
    return e ? (void *)vkd_stub_addr((int)e->id) : NULL;
}

/* ---- loading ---- */
static void vkd_gate_set(int id, void *fn, int nstack); extern u8 vkd_gate_light[]; extern void *vkd_gate_fn[];
/* 1: the driver is usable. 0: why not, in *reason (the program then runs through the bridge). Tried once. */
static int vkd_load(const char **reason)
{
    static int state; static char why[300];
    static pthread_mutex_t lk = PTHREAD_MUTEX_INITIALIZER;
    pthread_mutex_lock(&lk);
    if (!state) {
        state = -1;
        const char *f = getenv("NT_VKD_FAIL"); void *lib = NULL;
        if (f && !strcmp(f, "load")) snprintf(why, sizeof why, "NT_VKD_FAIL=load");
        else if (!(lib = dlopen("libvulkan.so.1", RTLD_NOW | RTLD_LOCAL))) snprintf(why, sizeof why, "libvulkan.so.1: %s", dlerror());
        else if (!(vkd_gipa_host = (PFN_vkGetInstanceProcAddr)dlsym(lib, "vkGetInstanceProcAddr")) || !(vkd_gdpa_host = (PFN_vkGetDeviceProcAddr)dlsym(lib, "vkGetDeviceProcAddr")))
            snprintf(why, sizeof why, "libvulkan.so.1 lacks vkGetInstanceProcAddr");
        else if (!vkd_dma_load(lib)) snprintf(why, sizeof why, "libvulkan.so.1 lacks a Vulkan 1.1 entry point");
        else {
            hostsys_scan();
            vkd_globalp = calloc(1, sizeof *vkd_globalp); vkd_fill_table(vkd_globalp, VK_NULL_HANDLE, VK_NULL_HANDLE);
            VkApplicationInfo ai = { VK_STRUCTURE_TYPE_APPLICATION_INFO }; ai.apiVersion = VK_API_VERSION_1_1;
            VkInstanceCreateInfo ci = { VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO }; ci.pApplicationInfo = &ai;
            VkInstance i = VK_NULL_HANDLE; VkResult r = vkd_global.vkCreateInstance ? vkd_global.vkCreateInstance(&ci, NULL, &i) : VK_ERROR_INITIALIZATION_FAILED;
            if (r != VK_SUCCESS) snprintf(why, sizeof why, "vkCreateInstance failed: %d", (int)r);
            else {
                PFN_vkEnumeratePhysicalDevices en = (PFN_vkEnumeratePhysicalDevices)vkd_gipa_host(i, "vkEnumeratePhysicalDevices");
                PFN_vkDestroyInstance de = (PFN_vkDestroyInstance)vkd_gipa_host(i, "vkDestroyInstance");
                u32 n = 0; r = en ? en(i, &n, NULL) : VK_ERROR_INITIALIZATION_FAILED;
                if (r != VK_SUCCESS || !n) snprintf(why, sizeof why, "no Vulkan device (%d, %u)", (int)r, n); else state = 1;
                if (de) de(i, NULL);
            }
            hostsys_scan();
        }
        if (state == 1) {
            vkd_gate_set(0, (void *)vkd_gipa, 0);
            for (int k = 1; k < VKD_NID_VK; k++) vkd_gate_set(k, vkd_fn_vk[k], vkd_nstack_vk[k]);
            vkd_gate_set(VKD_ID_nkd_dmaCreate, (void *)vkd_nkd_dmaCreate, 0); vkd_gate_set(VKD_ID_nkd_dmaDestroy, (void *)vkd_nkd_dmaDestroy, 0);
            vkd_gate_set(VKD_ID_nkd_dmaPresent, (void *)vkd_nkd_dmaPresent, 0); vkd_gate_set(VKD_ID_nkd_dmaWait, (void *)vkd_nkd_dmaWait, 0);
            /* recording calls take the gate's light path (vkd_gate.inc); NT_VKD_LIGHT=0 turns it off */
            const char *lt = getenv("NT_VKD_LIGHT");
            if (!lt || strcmp(lt, "0"))
                for (size_t k = 0; k < sizeof vkd_names / sizeof *vkd_names; k++)
                    if (vkd_names[k].id < VKD_NID_VK && vkd_gate_fn[vkd_names[k].id] && (!strncmp(vkd_names[k].name, "vkCmd", 5) || !strcmp(vkd_names[k].name, "vkUpdateDescriptorSets")))
                        vkd_gate_light[vkd_names[k].id] = 1;
        }
    }
    if (reason) *reason = why;
    int ok = state == 1;
    pthread_mutex_unlock(&lk);
    return ok;
}
