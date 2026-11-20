/* nekovk.dll - NekoNT guest Vulkan ICD (ours). Loaded by LiberNT's vulkan-1.dll like any Windows ICD (registry
   HKLM\SOFTWARE\Khronos\Vulkan\Drivers -> nekovk_icd.json); every Vulkan command is serialized by the generated thunks in
   vkb_gen.h into the shared memfd that ntlayer maps (private service 0xFEE, gpu.inc) and replayed by the host ntgpu process
   on the real Linux Vulkan driver. HOST_VISIBLE memory lives in the memfd heap, so vkMapMemory is a pointer into it.
   Build: x86_64-w64-mingw32-gcc -O2 -shared -I/usr/include -o nekovk.dll nekovk.c (see gpu/build.sh). */
#include <windows.h>
#include <stdlib.h>
#define VK_USE_PLATFORM_WIN32_KHR
#define VKB_GUEST
#include "vkb_wire.h"

/* ---- transport ---- */
#ifdef __i386__
/* WoW64 (ours): far call into a 64-bit stub (cs 0x33) that issues the same 64-bit syscall 0xFEE that ntlayer traps; the
   arguments come in ecx/edx, the stub zero-extends edx and esp, and a 32-bit far return goes back to cs 0x23. Same idea as
   wow64cpu's own gate. Stub bytes: mov r10d,ecx; mov edx,edx; mov esp,esp; mov eax,0xFEE; syscall; retf */
__asm__(".text\n.p2align 4\nnekovk_gate64:\n.byte 0x41,0x89,0xCA, 0x89,0xD2, 0x89,0xE4, 0xB8,0xEE,0x0F,0x00,0x00, 0x0F,0x05, 0xCB\n");
static long nt_gpu(long op, void *arg)
{
    long r;
    asm volatile("lcall $0x33, $nekovk_gate64" : "=a"(r), "+c"(op), "+d"(arg) : : "memory");
    return r;
}
#else
static long nt_gpu(long op, void *arg)
{
    long r; register long r10 asm("r10") = op;
    asm volatile("syscall" : "=a"(r) : "a"(0xFEEL), "r"(r10), "d"(arg) : "rcx", "r11", "memory");
    return r;
}
#endif
static uint8_t *shm;   /* the memfd mapping (same address in ntlayer, which is this process) */
static CRITICAL_SECTION cs;
static __thread R tr;  /* the reply reader stays valid after vkb_end (thunks test r->err after it) */
static W tw;

/* per-call scratch arena (decoded outputs whose destination pointer the app did not supply) */
static uint8_t arena[1 << 24]; static size_t arena_used;
void *vkb_alloc(size_t n)
{
    n = (n + 15) & ~(size_t)15;
    if (arena_used + n > sizeof arena) { void *p = calloc(1, n ? n : 1); return p; }   /* leaks; only for huge outputs */
    void *p = arena + arena_used; arena_used += n; memset(p, 0, n); return p;
}

/* ---- dispatchable handles: the loader stores its dispatch pointer at offset 0, so each host handle gets a guest wrapper ---- */
struct vkb_obj { void *loader_data; uint64_t host; struct vkb_obj *next; void *pd; uint32_t qfam; };   /* pd, qfam: devices only (WSI) */
#define NB 1024
static struct vkb_obj *hb[NB];
static uint64_t dh2u(const void *h) { return h ? ((const struct vkb_obj *)h)->host : 0; }
static void *u2dh(uint64_t u)
{
    if (!u) return NULL;
    struct vkb_obj **b = &hb[(u >> 4) % NB], *o;
    for (o = *b; o; o = o->next) if (o->host == u) return o;
    o = calloc(1, sizeof *o); o->loader_data = (void *)(uintptr_t)0x01CDC0DE; o->host = u; o->next = *b; *b = o;
    return o;
}
static void dh_free(const void *h)   /* the host object is gone: drop its wrapper (the host may reuse the handle value) */
{
    if (!h) return;
    EnterCriticalSection(&cs);
    for (struct vkb_obj **b = &hb[(((const struct vkb_obj *)h)->host >> 4) % NB]; *b; b = &(*b)->next)
        if (*b == h) { struct vkb_obj *o = *b; *b = o->next; free(o); break; }
    LeaveCriticalSection(&cs);
}
#define VKB_DH2U(h) dh2u((const void *)(h))
#define VKB_U2DH(u) u2dh(u)
#define VKB_SKIPPED(t) ((void)(t))   /* unknown pNext node: dropped from the chain (the host never sees it) */

static W *vkb_begin(uint32_t id)
{
    EnterCriticalSection(&cs);
    arena_used = 0;
    tw.p = shm + VKB_REQ_OFF; tw.end = shm + VKB_REQ_OFF + VKB_REQ_SIZE; tw.err = 0;
    w_u32(&tw, id);
    return &tw;
}
static R *vkb_call(W *w)
{
    struct vkb_ctl *ctl = (struct vkb_ctl *)shm;
    tr.err = 1; tr.p = tr.end = shm + VKB_REP_OFF;
    if (w->err) return &tr;   /* request did not fit */
    ctl->req_len = (uint32_t)(w->p - (shm + VKB_REQ_OFF)); ctl->rep_len = 0;
    if (nt_gpu(1, NULL) != 0 || !ctl->rep_len) return &tr;
    tr.err = 0; tr.end = shm + VKB_REP_OFF + ctl->rep_len;
    return &tr;
}
static void vkb_end(R *r) { (void)r; LeaveCriticalSection(&cs); }

#include "vkb_gen.h"

/* ---- guest-only commands ---- */
static int gcmp(const void *k, const void *e) { return strcmp((const char *)k, ((const struct vkb_gent *)e)->name); }
static PFN_vkVoidFunction lookup(const char *n)
{
    if (!n) return NULL;
    const struct vkb_gent *e = bsearch(n, vkb_gtab, sizeof vkb_gtab / sizeof *vkb_gtab, sizeof *vkb_gtab, gcmp);
    return e ? e->fn : NULL;
}
VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL G_vkGetInstanceProcAddr(VkInstance instance, const char *pName) { (void)instance; return lookup(pName); }
VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL G_vkGetDeviceProcAddr(VkDevice device, const char *pName) { (void)device; return lookup(pName); }
VKAPI_ATTR VkResult VKAPI_CALL G_vkEnumerateInstanceLayerProperties(uint32_t *pPropertyCount, VkLayerProperties *pProperties) { (void)pProperties; *pPropertyCount = 0; return VK_SUCCESS; }
VKAPI_ATTR VkResult VKAPI_CALL G_vkEnumerateDeviceLayerProperties(VkPhysicalDevice pd, uint32_t *pPropertyCount, VkLayerProperties *pProperties) { (void)pd; (void)pProperties; *pPropertyCount = 0; return VK_SUCCESS; }

static uint64_t mapinfo(VkDeviceMemory m)
{
    W *w = vkb_begin(VKB_CMD_MAPINFO); w_u64(w, (uint64_t)m);   /* non-dispatchable: uint64_t on i686, a pointer on x86_64 */
    R *r = vkb_call(w); uint64_t off = r_u64(r); if (r->err) off = ~0ull;
    vkb_end(r); return off;
}
VKAPI_ATTR VkResult VKAPI_CALL G_vkMapMemory(VkDevice device, VkDeviceMemory memory, VkDeviceSize offset, VkDeviceSize size, VkMemoryMapFlags flags, void **ppData)
{
    (void)device; (void)size; (void)flags;
    uint64_t off = mapinfo(memory);
    if (off == ~0ull) { *ppData = NULL; return VK_ERROR_MEMORY_MAP_FAILED; }
    *ppData = shm + VKB_HEAP_OFF + off + offset; return VK_SUCCESS;
}
VKAPI_ATTR void VKAPI_CALL G_vkUnmapMemory(VkDevice device, VkDeviceMemory memory) { (void)device; (void)memory; }
VKAPI_ATTR VkResult VKAPI_CALL G_vkMapMemory2(VkDevice device, const VkMemoryMapInfo *i, void **ppData) { return G_vkMapMemory(device, i->memory, i->offset, i->size, i->flags, ppData); }
VKAPI_ATTR VkResult VKAPI_CALL G_vkUnmapMemory2(VkDevice device, const VkMemoryUnmapInfo *i) { (void)device; (void)i; return VK_SUCCESS; }

/* extension lists: only extensions the bridge can marshal (vkb_exts, generated) are reported */
static int is_ext(const char *n, const char *x) { return !strcmp(n, x); }
static int ecmp(const void *k, const void *e) { return strcmp((const char *)k, *(const char *const *)e); }
#define EXT_BODY(CALL) \
    uint32_t n = 0; VkResult res = CALL(&n, NULL); if (res != VK_SUCCESS) return res; \
    VkExtensionProperties *all = calloc(n + 1, sizeof *all); res = CALL(&n, all); \
    uint32_t k = 0, surf = 0; \
    if (res != VK_SUCCESS && res != VK_INCOMPLETE) { free(all); return res; } \
    for (uint32_t i = 0; i < n; i++) { /* WSI: the host's surface/swapchain names are passed through; win32_surface is the guest's own */ \
        int s_ = is_ext(all[i].extensionName, VK_KHR_SURFACE_EXTENSION_NAME); surf |= s_; \
        if (s_ || is_ext(all[i].extensionName, VK_KHR_SWAPCHAIN_EXTENSION_NAME) || \
            bsearch(all[i].extensionName, vkb_exts, sizeof vkb_exts / sizeof *vkb_exts - 1, sizeof *vkb_exts, ecmp)) all[k++] = all[i]; \
    } \
    if (surf) { VkExtensionProperties w_ = { VK_KHR_WIN32_SURFACE_EXTENSION_NAME, VK_KHR_WIN32_SURFACE_SPEC_VERSION }; all[k++] = w_; } \
    if (!pProperties) { *pPropertyCount = k; free(all); return VK_SUCCESS; } \
    uint32_t c = *pPropertyCount < k ? *pPropertyCount : k; memcpy(pProperties, all, c * sizeof *all); *pPropertyCount = c; free(all); \
    return c < k ? VK_INCOMPLETE : VK_SUCCESS;
#define I_CALL(pc, pp) G_vkEnumerateInstanceExtensionProperties(pLayerName, pc, pp)
#define D_CALL(pc, pp) G_vkEnumerateDeviceExtensionProperties(physicalDevice, pLayerName, pc, pp)
VKAPI_ATTR VkResult VKAPI_CALL W_vkEnumerateInstanceExtensionProperties(const char *pLayerName, uint32_t *pPropertyCount, VkExtensionProperties *pProperties) { EXT_BODY(I_CALL) }
VKAPI_ATTR VkResult VKAPI_CALL W_vkEnumerateDeviceExtensionProperties(VkPhysicalDevice physicalDevice, const char *pLayerName, uint32_t *pPropertyCount, VkExtensionProperties *pProperties) { EXT_BODY(D_CALL) }

/* wrapper lifetime (queues and command buffers freed with their pool or device keep their wrapper until the handle value is reused) */
VKAPI_ATTR void VKAPI_CALL W_vkDestroyInstance(VkInstance i, const VkAllocationCallbacks *a) { G_vkDestroyInstance(i, a); dh_free(i); }
VKAPI_ATTR void VKAPI_CALL W_vkDestroyDevice(VkDevice d, const VkAllocationCallbacks *a) { G_vkDestroyDevice(d, a); dh_free(d); }
VKAPI_ATTR void VKAPI_CALL W_vkFreeCommandBuffers(VkDevice d, VkCommandPool p, uint32_t n, const VkCommandBuffer *cb)
{
    G_vkFreeCommandBuffers(d, p, n, cb);
    for (uint32_t i = 0; i < n; i++) dh_free(cb[i]);
}

/* ---- WSI (ours; design after Mesa's software win32 WSI, src/vulkan/wsi/wsi_common_win32.cpp). The host instance/device enable
   VK_KHR_surface/VK_KHR_swapchain (so PRESENT_SRC_KHR is a legal layout there) but never create a host surface: swapchain images are plain
   bridge VkImages; vkQueuePresentKHR copies the image into a HOST_VISIBLE buffer (the shared heap) and blits it with GDI into the window's
   DC, so win32k clips and composites it like any other window content. ---- */
VKAPI_ATTR VkResult VKAPI_CALL W_vkCreateInstance(const VkInstanceCreateInfo *ci, const VkAllocationCallbacks *a, VkInstance *pi)
{
    VkInstanceCreateInfo c = *ci; const char **en = calloc(ci->enabledExtensionCount + 1, sizeof *en); c.enabledExtensionCount = 0;
    for (uint32_t i = 0; i < ci->enabledExtensionCount; i++)   /* the host has no win32 surface: guest-only */
        if (!is_ext(ci->ppEnabledExtensionNames[i], VK_KHR_WIN32_SURFACE_EXTENSION_NAME)) en[c.enabledExtensionCount++] = ci->ppEnabledExtensionNames[i];
    c.ppEnabledExtensionNames = en;
    VkResult r = G_vkCreateInstance(&c, a, pi); free(en); return r;
}
VKAPI_ATTR VkResult VKAPI_CALL W_vkCreateDevice(VkPhysicalDevice pd, const VkDeviceCreateInfo *ci, const VkAllocationCallbacks *a, VkDevice *pDevice)
{
    VkResult r = G_vkCreateDevice(pd, ci, a, pDevice);
    if (r == VK_SUCCESS) { struct vkb_obj *o = (struct vkb_obj *)*pDevice; o->pd = pd; o->qfam = ci->queueCreateInfoCount ? ci->pQueueCreateInfos[0].queueFamilyIndex : 0; }
    return r;
}
struct wsurf { HINSTANCE inst; HWND hwnd; };
VKAPI_ATTR VkResult VKAPI_CALL G_vkCreateWin32SurfaceKHR(VkInstance i, const VkWin32SurfaceCreateInfoKHR *ci, const VkAllocationCallbacks *a, VkSurfaceKHR *ps)
{
    (void)i; (void)a; struct wsurf *s = calloc(1, sizeof *s); if (!s) return VK_ERROR_OUT_OF_HOST_MEMORY;
    s->inst = ci->hinstance; s->hwnd = ci->hwnd; *ps = (VkSurfaceKHR)s; return VK_SUCCESS;
}
VKAPI_ATTR void VKAPI_CALL G_vkDestroySurfaceKHR(VkInstance i, VkSurfaceKHR s, const VkAllocationCallbacks *a) { (void)i; (void)a; free((void *)s); }
VKAPI_ATTR VkBool32 VKAPI_CALL G_vkGetPhysicalDeviceWin32PresentationSupportKHR(VkPhysicalDevice pd, uint32_t q) { (void)pd; (void)q; return VK_TRUE; }
VKAPI_ATTR VkResult VKAPI_CALL G_vkGetPhysicalDeviceSurfaceSupportKHR(VkPhysicalDevice pd, uint32_t q, VkSurfaceKHR s, VkBool32 *ok) { (void)pd; (void)q; (void)s; *ok = VK_TRUE; return VK_SUCCESS; }
VKAPI_ATTR VkResult VKAPI_CALL G_vkGetPhysicalDeviceSurfaceCapabilitiesKHR(VkPhysicalDevice pd, VkSurfaceKHR s, VkSurfaceCapabilitiesKHR *c)
{
    (void)pd; RECT r; if (!GetClientRect(((struct wsurf *)s)->hwnd, &r)) return VK_ERROR_SURFACE_LOST_KHR;
    memset(c, 0, sizeof *c);
    c->minImageCount = 2; c->maxImageCount = 8;
    c->currentExtent.width = r.right - r.left; c->currentExtent.height = r.bottom - r.top;
    c->minImageExtent.width = c->minImageExtent.height = 1; c->maxImageExtent.width = c->maxImageExtent.height = 16384;
    c->maxImageArrayLayers = 1;
    c->supportedTransforms = c->currentTransform = VK_SURFACE_TRANSFORM_IDENTITY_BIT_KHR;
    c->supportedCompositeAlpha = VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR;
    c->supportedUsageFlags = VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_SAMPLED_BIT |
                             VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_INPUT_ATTACHMENT_BIT;
    return VK_SUCCESS;
}
#define WSI_LIST(T, src, cnt, out) do { uint32_t k_ = sizeof src / sizeof *src; if (!out) { *cnt = k_; return VK_SUCCESS; } \
    uint32_t c_ = *cnt < k_ ? *cnt : k_; memcpy(out, src, c_ * sizeof(T)); *cnt = c_; return c_ < k_ ? VK_INCOMPLETE : VK_SUCCESS; } while (0)
VKAPI_ATTR VkResult VKAPI_CALL G_vkGetPhysicalDeviceSurfaceFormatsKHR(VkPhysicalDevice pd, VkSurfaceKHR s, uint32_t *n, VkSurfaceFormatKHR *f)
{   /* BGRA: the byte order of a 32 bpp BI_RGB DIB, so present needs no swizzle */
    (void)pd; (void)s; static const VkSurfaceFormatKHR fm[] = { { VK_FORMAT_B8G8R8A8_UNORM, VK_COLOR_SPACE_SRGB_NONLINEAR_KHR }, { VK_FORMAT_B8G8R8A8_SRGB, VK_COLOR_SPACE_SRGB_NONLINEAR_KHR } };
    WSI_LIST(VkSurfaceFormatKHR, fm, n, f);
}
VKAPI_ATTR VkResult VKAPI_CALL G_vkGetPhysicalDeviceSurfacePresentModesKHR(VkPhysicalDevice pd, VkSurfaceKHR s, uint32_t *n, VkPresentModeKHR *m)
{
    (void)pd; (void)s; static const VkPresentModeKHR pm[] = { VK_PRESENT_MODE_FIFO_KHR, VK_PRESENT_MODE_IMMEDIATE_KHR };
    WSI_LIST(VkPresentModeKHR, pm, n, m);
}
VKAPI_ATTR VkResult VKAPI_CALL G_vkGetPhysicalDevicePresentRectanglesKHR(VkPhysicalDevice pd, VkSurfaceKHR s, uint32_t *n, VkRect2D *rc)
{
    VkSurfaceCapabilitiesKHR c; VkResult r = G_vkGetPhysicalDeviceSurfaceCapabilitiesKHR(pd, s, &c); if (r) return r;
    VkRect2D one[1] = { { { 0, 0 }, c.currentExtent } }; WSI_LIST(VkRect2D, one, n, rc);
}
VKAPI_ATTR VkResult VKAPI_CALL G_vkGetDeviceGroupPresentCapabilitiesKHR(VkDevice d, VkDeviceGroupPresentCapabilitiesKHR *c)
{
    (void)d; memset(c->presentMask, 0, sizeof c->presentMask); c->presentMask[0] = 1; c->modes = VK_DEVICE_GROUP_PRESENT_MODE_LOCAL_BIT_KHR; return VK_SUCCESS;
}
VKAPI_ATTR VkResult VKAPI_CALL G_vkGetDeviceGroupSurfacePresentModesKHR(VkDevice d, VkSurfaceKHR s, VkDeviceGroupPresentModeFlagsKHR *m) { (void)d; (void)s; *m = VK_DEVICE_GROUP_PRESENT_MODE_LOCAL_BIT_KHR; return VK_SUCCESS; }

#define SC_MAX 8
struct wswap {
    VkDevice dev; HWND hwnd; uint32_t n, w, h, next; VkQueue q;
    VkImage img[SC_MAX]; VkDeviceMemory imem[SC_MAX];
    VkBuffer rb; VkDeviceMemory rbmem; void *map;   /* readback buffer in the shared heap: present is synchronous, so one serves all images */
    VkCommandPool pool; VkCommandBuffer cb[SC_MAX]; VkFence fence;
};
static int memtype(VkPhysicalDevice pd, uint32_t bits, VkMemoryPropertyFlags want)
{
    VkPhysicalDeviceMemoryProperties mp; G_vkGetPhysicalDeviceMemoryProperties(pd, &mp);
    for (uint32_t i = 0; i < mp.memoryTypeCount; i++) if ((bits & (1u << i)) && (mp.memoryTypes[i].propertyFlags & want) == want) return (int)i;
    return -1;
}
static void sc_free(struct wswap *s)
{
    VkDevice d = s->dev;
    if (s->fence) G_vkDestroyFence(d, s->fence, NULL);
    if (s->pool) { W_vkFreeCommandBuffers(d, s->pool, s->n, s->cb); G_vkDestroyCommandPool(d, s->pool, NULL); }
    if (s->rb) G_vkDestroyBuffer(d, s->rb, NULL);
    if (s->rbmem) G_vkFreeMemory(d, s->rbmem, NULL);
    for (uint32_t i = 0; i < s->n; i++) { if (s->img[i]) G_vkDestroyImage(d, s->img[i], NULL); if (s->imem[i]) G_vkFreeMemory(d, s->imem[i], NULL); }
    free(s);
}
#define SCK(x) do { VkResult r_ = (x); if (r_ != VK_SUCCESS) { sc_free(s); return r_; } } while (0)
VKAPI_ATTR VkResult VKAPI_CALL G_vkCreateSwapchainKHR(VkDevice d, const VkSwapchainCreateInfoKHR *ci, const VkAllocationCallbacks *a, VkSwapchainKHR *psc)
{
    (void)a; struct vkb_obj *dv = (struct vkb_obj *)d; VkPhysicalDevice pd = dv->pd;
    struct wswap *s = calloc(1, sizeof *s); if (!s) return VK_ERROR_OUT_OF_HOST_MEMORY;
    s->dev = d; s->hwnd = ((struct wsurf *)ci->surface)->hwnd; s->w = ci->imageExtent.width; s->h = ci->imageExtent.height;
    s->n = ci->minImageCount < 2 ? 2 : ci->minImageCount > SC_MAX ? SC_MAX : ci->minImageCount;
    G_vkGetDeviceQueue(d, dv->qfam, 0, &s->q);
    /* the images: plain host images (the app renders into them directly) */
    const void *fl = NULL;   /* keep only VkImageFormatListCreateInfo from the swapchain's chain */
    for (const VkBaseInStructure *p = ci->pNext; p; p = p->pNext) if (p->sType == VK_STRUCTURE_TYPE_IMAGE_FORMAT_LIST_CREATE_INFO) fl = p;
    VkImageFormatListCreateInfo fli; if (fl) { fli = *(const VkImageFormatListCreateInfo *)fl; fli.pNext = NULL; fl = &fli; }
    VkImageCreateInfo ic = { VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO, fl, 0, VK_IMAGE_TYPE_2D, ci->imageFormat, { s->w, s->h, 1 }, 1, ci->imageArrayLayers,
                             VK_SAMPLE_COUNT_1_BIT, VK_IMAGE_TILING_OPTIMAL, ci->imageUsage | VK_IMAGE_USAGE_TRANSFER_SRC_BIT, ci->imageSharingMode,
                             ci->queueFamilyIndexCount, ci->pQueueFamilyIndices, VK_IMAGE_LAYOUT_UNDEFINED };
    if (ci->flags & VK_SWAPCHAIN_CREATE_MUTABLE_FORMAT_BIT_KHR) ic.flags |= VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT | VK_IMAGE_CREATE_EXTENDED_USAGE_BIT;
    for (uint32_t i = 0; i < s->n; i++) {
        SCK(G_vkCreateImage(d, &ic, NULL, &s->img[i]));
        VkMemoryRequirements mr; G_vkGetImageMemoryRequirements(d, s->img[i], &mr);
        int t = memtype(pd, mr.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT); if (t < 0) t = memtype(pd, mr.memoryTypeBits, 0);
        VkMemoryAllocateInfo ma = { VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, NULL, mr.size, (uint32_t)t };
        SCK(G_vkAllocateMemory(d, &ma, NULL, &s->imem[i])); SCK(G_vkBindImageMemory(d, s->img[i], s->imem[i], 0));
    }
    /* readback buffer (HOST_VISIBLE: allocated from the shared heap, so mapped here without a copy) */
    VkBufferCreateInfo bc = { VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, NULL, 0, (VkDeviceSize)s->w * s->h * 4, VK_BUFFER_USAGE_TRANSFER_DST_BIT, VK_SHARING_MODE_EXCLUSIVE };
    SCK(G_vkCreateBuffer(d, &bc, NULL, &s->rb));
    VkMemoryRequirements mr; G_vkGetBufferMemoryRequirements(d, s->rb, &mr);
    int t = memtype(pd, mr.memoryTypeBits, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT | VK_MEMORY_PROPERTY_HOST_CACHED_BIT);
    if (t < 0) t = memtype(pd, mr.memoryTypeBits, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
    if (t < 0) { sc_free(s); return VK_ERROR_OUT_OF_HOST_MEMORY; }
    VkMemoryAllocateInfo ma = { VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, NULL, mr.size, (uint32_t)t };
    SCK(G_vkAllocateMemory(d, &ma, NULL, &s->rbmem)); SCK(G_vkBindBufferMemory(d, s->rb, s->rbmem, 0));
    SCK(G_vkMapMemory(d, s->rbmem, 0, VK_WHOLE_SIZE, 0, &s->map));
    /* one pre-recorded copy per image: PRESENT_SRC -> TRANSFER_SRC, copy to the buffer, back to PRESENT_SRC */
    VkCommandPoolCreateInfo pc = { VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO, NULL, 0, dv->qfam };
    SCK(G_vkCreateCommandPool(d, &pc, NULL, &s->pool));
    VkCommandBufferAllocateInfo ca = { VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO, NULL, s->pool, VK_COMMAND_BUFFER_LEVEL_PRIMARY, s->n };
    SCK(G_vkAllocateCommandBuffers(d, &ca, s->cb));
    for (uint32_t i = 0; i < s->n; i++) {
        VkCommandBuffer cb = s->cb[i]; VkCommandBufferBeginInfo bi = { VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO };
        SCK(G_vkBeginCommandBuffer(cb, &bi));
        VkImageMemoryBarrier ib = { VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER, NULL, VK_ACCESS_MEMORY_WRITE_BIT, VK_ACCESS_TRANSFER_READ_BIT,
                                    VK_IMAGE_LAYOUT_PRESENT_SRC_KHR, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_QUEUE_FAMILY_IGNORED, VK_QUEUE_FAMILY_IGNORED,
                                    s->img[i], { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 } };
        G_vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, NULL, 0, NULL, 1, &ib);
        VkBufferImageCopy rg = { 0, 0, 0, { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 }, { 0, 0, 0 }, { s->w, s->h, 1 } };
        G_vkCmdCopyImageToBuffer(cb, s->img[i], VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, s->rb, 1, &rg);
        ib.srcAccessMask = VK_ACCESS_TRANSFER_READ_BIT; ib.dstAccessMask = 0; ib.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL; ib.newLayout = VK_IMAGE_LAYOUT_PRESENT_SRC_KHR;
        VkBufferMemoryBarrier bb = { VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER, NULL, VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_HOST_READ_BIT,
                                     VK_QUEUE_FAMILY_IGNORED, VK_QUEUE_FAMILY_IGNORED, s->rb, 0, VK_WHOLE_SIZE };
        G_vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_HOST_BIT | VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, 0, 0, NULL, 1, &bb, 1, &ib);
        SCK(G_vkEndCommandBuffer(cb));
    }
    VkFenceCreateInfo fc = { VK_STRUCTURE_TYPE_FENCE_CREATE_INFO };
    SCK(G_vkCreateFence(d, &fc, NULL, &s->fence));
    *psc = (VkSwapchainKHR)s; return VK_SUCCESS;
}
VKAPI_ATTR void VKAPI_CALL G_vkDestroySwapchainKHR(VkDevice d, VkSwapchainKHR sc, const VkAllocationCallbacks *a) { (void)d; (void)a; if (sc) sc_free((struct wswap *)sc); }
VKAPI_ATTR VkResult VKAPI_CALL G_vkGetSwapchainImagesKHR(VkDevice d, VkSwapchainKHR sc, uint32_t *n, VkImage *im)
{
    (void)d; struct wswap *s = (struct wswap *)sc;
    if (!im) { *n = s->n; return VK_SUCCESS; }
    uint32_t c = *n < s->n ? *n : s->n; memcpy(im, s->img, c * sizeof *im); *n = c; return c < s->n ? VK_INCOMPLETE : VK_SUCCESS;
}
VKAPI_ATTR VkResult VKAPI_CALL G_vkAcquireNextImageKHR(VkDevice d, VkSwapchainKHR sc, uint64_t timeout, VkSemaphore sem, VkFence f, uint32_t *idx)
{   /* present finishes the copy before it returns, so every image is idle here: round robin, and signal sem/fence with an empty submit */
    (void)d; (void)timeout; struct wswap *s = (struct wswap *)sc;
    *idx = s->next; s->next = (s->next + 1) % s->n;
    if (!sem && !f) return VK_SUCCESS;
    VkSubmitInfo si = { VK_STRUCTURE_TYPE_SUBMIT_INFO, NULL, 0, NULL, NULL, 0, NULL, sem ? 1 : 0, &sem };
    return G_vkQueueSubmit(s->q, 1, &si, f);
}
VKAPI_ATTR VkResult VKAPI_CALL G_vkAcquireNextImage2KHR(VkDevice d, const VkAcquireNextImageInfoKHR *i, uint32_t *idx)
{
    return G_vkAcquireNextImageKHR(d, i->swapchain, i->timeout, i->semaphore, i->fence, idx);
}
static VkResult present1(VkQueue q, struct wswap *s, uint32_t i, const VkPresentInfoKHR *pi)
{
    VkPipelineStageFlags *st = calloc(pi->waitSemaphoreCount + 1, sizeof *st);
    for (uint32_t k = 0; k < pi->waitSemaphoreCount; k++) st[k] = VK_PIPELINE_STAGE_TRANSFER_BIT;
    VkSubmitInfo si = { VK_STRUCTURE_TYPE_SUBMIT_INFO, NULL, pi->waitSemaphoreCount, pi->pWaitSemaphores, st, 1, &s->cb[i], 0, NULL };
    VkResult r = G_vkQueueSubmit(q, 1, &si, s->fence); free(st);
    if (r == VK_SUCCESS) r = G_vkWaitForFences(s->dev, 1, &s->fence, VK_TRUE, UINT64_MAX);
    G_vkResetFences(s->dev, 1, &s->fence);
    if (r != VK_SUCCESS) return r;
    BITMAPINFO bi = { { sizeof(BITMAPINFOHEADER), (LONG)s->w, -(LONG)s->h, 1, 32, BI_RGB } };
    HDC dc = GetDC(s->hwnd); if (!dc) return VK_ERROR_SURFACE_LOST_KHR;
    SetDIBitsToDevice(dc, 0, 0, s->w, s->h, 0, 0, 0, s->h, s->map, &bi, DIB_RGB_COLORS);
    ReleaseDC(s->hwnd, dc);
    RECT rc; if (GetClientRect(s->hwnd, &rc) && ((uint32_t)(rc.right - rc.left) != s->w || (uint32_t)(rc.bottom - rc.top) != s->h)) return VK_SUBOPTIMAL_KHR;
    return VK_SUCCESS;
}
VKAPI_ATTR VkResult VKAPI_CALL G_vkQueuePresentKHR(VkQueue q, const VkPresentInfoKHR *pi)
{
    VkResult all = VK_SUCCESS;
    for (uint32_t k = 0; k < pi->swapchainCount; k++) {
        VkPresentInfoKHR one = *pi; if (k) one.waitSemaphoreCount = 0;   /* the semaphores are waited on once, by the first copy */
        VkResult r = present1(q, (struct wswap *)pi->pSwapchains[k], pi->pImageIndices[k], &one);
        if (pi->pResults) pi->pResults[k] = r;
        if (r < 0 ? all >= 0 : all == VK_SUCCESS) all = r;
    }
    return all;
}

/* ---- ICD interface (Khronos loader-ICD contract, as LiberNT's vulkan-1 loader implements it) ---- */
__declspec(dllexport) VKAPI_ATTR VkResult VKAPI_CALL vk_icdNegotiateLoaderICDInterfaceVersion(uint32_t *pVersion)
{
    if (!shm) { uint64_t m = 0; if (nt_gpu(0, &m) != 0 || !m) return VK_ERROR_INCOMPATIBLE_DRIVER; shm = (uint8_t *)(uintptr_t)m; }
    if (*pVersion > 5) *pVersion = 5;
    return VK_SUCCESS;
}
__declspec(dllexport) VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL vk_icdGetInstanceProcAddr(VkInstance instance, const char *pName) { return G_vkGetInstanceProcAddr(instance, pName); }

BOOL WINAPI DllMain(HINSTANCE h, DWORD why, LPVOID r)
{
    (void)h; (void)r;
    if (why == DLL_PROCESS_ATTACH) InitializeCriticalSection(&cs);
    return TRUE;
}
