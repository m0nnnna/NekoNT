/* vk_dmabuf.inc - zero-copy present, shared by ntgpu (the bridge) and ntlayer-direct (direct driver calls).
   The includer provides, before this file:
     the Vulkan functions used here (ntgpu links libvulkan; ntlayer-direct defines them as pointers),
     static volatile uint32_t *dma_word(uint32_t slot, int w)   the slot's control words (layout: vkb_wire.h VKB_DMA_OFF),
     static int dma_owner_pid(void)                             the ntlayer process whose viewer to connect to,
     DMA_ALLOC(n)  per-request scratch memory,   DMA_TAG  the log prefix,   dma_trace  nonzero: log the viewer connection. */
/* what the dmabuf swapchain (dma_create) needs; enabled on every device that has all of them (NT_DMABUF=0: not asked for) */
static const char *const dma_exts[] = { VK_KHR_EXTERNAL_MEMORY_FD_EXTENSION_NAME, VK_EXT_EXTERNAL_MEMORY_DMA_BUF_EXTENSION_NAME,
                                        VK_EXT_IMAGE_DRM_FORMAT_MODIFIER_EXTENSION_NAME, VK_KHR_IMAGE_FORMAT_LIST_EXTENSION_NAME };
#define NDMAX (sizeof dma_exts / sizeof *dma_exts)
/* NT_VKPACE=n (Session 8n, default 2): the guest's acquire waits while n of its presents are not retired by the compositor yet (frame
   callback of the commit that showed them, or dropped); 0 = never (Session 8m's latest-wins mailbox, which starves the compositor of GPU
   time when the game saturates it). Like Mesa's Wayland WSI FIFO wait for the previous frame callback, but for every present mode. */
static uint32_t dma_pace(void) { const char *e = getenv("NT_VKPACE"); return e && *e ? (uint32_t)atoi(e) : 2; }
static int dma_off(void) { const char *e = getenv("NT_DMABUF"); return e && *e == '0'; }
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
        if (dma_trace) fprintf(stderr, DMA_TAG " dmabuf viewer gone\n");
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
        if (r != VK_SUCCESS) fprintf(stderr, DMA_TAG " dmabuf present: fence wait failed (%d)\n", (int)r);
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
    struct sockaddr_un a = { AF_UNIX }; int l = snprintf(a.sun_path + 1, sizeof a.sun_path - 1, "ntview-dmabuf-%d", (int)dma_owner_pid());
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
    if (fd < 0) { if (dma_trace) fprintf(stderr, DMA_TAG " no dmabuf viewer\n"); return 0; }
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
    if (dma_trace) fprintf(stderr, DMA_TAG " dmabuf viewer connected, %u format modifiers\n", nvmods);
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
/* create: exportable images with a format modifier both the driver and the compositor take. pd, mp: the device's physical device and its memory
   types; usable: the device has dma_exts. *slot_out, *gdi_ms and images[n] are the results. vf[nvf] (nvf <= 64): the view formats */
static VkResult dma_create_images(VkDevice d, VkPhysicalDevice pd_, const VkPhysicalDeviceMemoryProperties *mp_, int usable, uint32_t n, uint32_t width, uint32_t height,
                                  VkFormat fmt, VkImageUsageFlags usage, VkImageCreateFlags flags, uint32_t nvf, const VkFormat *vf, int bad,
                                  uint32_t *slot_out, uint32_t *gdi_ms, uint64_t *images)
{
    uint32_t fourcc = dma_fourcc(fmt), si = 0; VkResult res = VK_ERROR_INITIALIZATION_FAILED;
    const char *why = NULL;
    if (bad || !n || n > VKB_DMA_IMAGES) why = "bad request";
    else if (!usable) why = "device lacks the dmabuf extensions";
    else if (!fourcc) why = "format has no DRM fourcc";
    else if (!dma_connect()) why = "no viewer";
    if (!why) { for (si = 0; si < VKB_DMA_MAX && dsl[si].used; si++) {} if (si == VKB_DMA_MAX) why = "all slots used"; }
    PFN_vkGetMemoryFdKHR getfd = why ? NULL : (PFN_vkGetMemoryFdKHR)vkGetDeviceProcAddr(d, "vkGetMemoryFdKHR");
    PFN_vkGetImageDrmFormatModifierPropertiesEXT getmod = why ? NULL : (PFN_vkGetImageDrmFormatModifierPropertiesEXT)vkGetDeviceProcAddr(d, "vkGetImageDrmFormatModifierPropertiesEXT");
    if (!why && (!getfd || !getmod)) why = "no vkGetMemoryFdKHR";
    /* candidate modifiers: the driver's single-plane ones for this format that the compositor imports and that fit the usage, exportable */
    uint64_t *mods = NULL; uint32_t nm = 0;
    VkImageFormatListCreateInfo fl = { VK_STRUCTURE_TYPE_IMAGE_FORMAT_LIST_CREATE_INFO, NULL, nvf, (VkFormat *)vf };
    if (!why) {
        VkPhysicalDevice pd = pd_;
        VkDrmFormatModifierPropertiesListEXT ml = { VK_STRUCTURE_TYPE_DRM_FORMAT_MODIFIER_PROPERTIES_LIST_EXT };
        VkFormatProperties2 fp = { VK_STRUCTURE_TYPE_FORMAT_PROPERTIES_2, &ml };
        vkGetPhysicalDeviceFormatProperties2(pd, fmt, &fp);
        ml.pDrmFormatModifierProperties = DMA_ALLOC((size_t)(ml.drmFormatModifierCount + 1) * sizeof *ml.pDrmFormatModifierProperties);
        vkGetPhysicalDeviceFormatProperties2(pd, fmt, &fp);
        mods = DMA_ALLOC((size_t)(ml.drmFormatModifierCount + 1) * 8);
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
            int t = -1; for (uint32_t i = 0; i < mp_->memoryTypeCount && t < 0; i++)
                if ((mr.memoryTypeBits & (1u << i)) && (mp_->memoryTypes[i].propertyFlags & VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT)) t = (int)i;
            for (uint32_t i = 0; i < mp_->memoryTypeCount && t < 0; i++) if (mr.memoryTypeBits & (1u << i)) t = (int)i;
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
        else if (dma_trace) fprintf(stderr, DMA_TAG " dmabuf swapchain %u: %u x %ux%u fourcc %#x modifier %#llx stride %u\n", si, n, width, height, fourcc, (unsigned long long)m.mod, m.stride);
    }
    if (why) fprintf(stderr, DMA_TAG " dmabuf swapchain unavailable (%s): GDI present\n", why);
    const char *g = getenv("NT_DMABUF_GDI_MS");
    *slot_out = s && res == VK_SUCCESS ? si | s->gen << 8 : 0; *gdi_ms = g ? (uint32_t)atoi(g) : 250;
    for (uint32_t k = 0; k < n && k < VKB_DMA_IMAGES; k++) images[k] = res == VK_SUCCESS ? (uint64_t)(uintptr_t)s->img[k] : 0;
    return res;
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
/* present image k of slot sl: the app's wait semaphores ws[nw] (nw <= 64) and the image's fence on its queue (no commands), then the waiter
   passes it on. m: what the viewer is told */
static VkResult dma_present_image(VkQueue q, uint32_t sl, uint32_t k, const struct vkb_vm_present *m, uint32_t nw, const VkSemaphore *ws)
{
    struct dslot *s = dma_slot(sl);
    if (nw > 64 || !s || k >= s->n) return VK_ERROR_SURFACE_LOST_KHR;
    VkPipelineStageFlags st[64]; for (uint32_t i = 0; i < nw; i++) st[i] = VK_PIPELINE_STAGE_ALL_COMMANDS_BIT;
    VkSubmitInfo si = { VK_STRUCTURE_TYPE_SUBMIT_INFO, NULL, nw, ws, st, 0, NULL, 0, NULL };
    VkResult res = vkQueueSubmit(q, 1, &si, s->fence[k]);
    if (res == VK_SUCCESS) {
        pthread_mutex_lock(&dmx);
        djq[djt++ % DJOBS] = (struct djob){ sl, k, *m }; s->inflight++;
        pthread_cond_broadcast(&dcv);
        pthread_mutex_unlock(&dmx);
    }
    return res;
}
