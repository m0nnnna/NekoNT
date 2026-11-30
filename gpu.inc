/* gpu.inc - GPU bridge transport (ours). Private service 0xFEE, used only by the guest Vulkan ICD gpu/nekovk.dll:
     op 0 (open):  rdx = u64 *out. Creates the shared memfd (control page, request area, reply area, heap that backs HOST_VISIBLE memory;
                   layout in gpu/vkb_wire.h), maps it, spawns the host replayer ./ntgpu <memfd> <sock> next to the ntlayer binary and returns
                   the mapping's address in *out. NT_GPU must be set (unset: STATUS_NOT_SUPPORTED, and nekovk lets the loader use the next ICD).
     op 1 (call):  the request is in place; one byte to ntgpu, then wait (baton released) for its one-byte reply.
     op 2 (wait):  rdx = { u64 addr; u32 expect, timeout_ms }: FUTEX_WAIT (shared, baton released) on a u32 of the dmabuf slot area
                   (VKB_DMA_OFF..VKB_REQ_OFF) while it equals expect; ntgpu FUTEX_WAKEs it when it frees a swapchain image (Session 8m).
     op 3 (GPU wait): rdx = a wait slot (VKB_WAIT_OFF..): state = 1, FUTEX_WAKE ntgpu's wait thread, FUTEX_WAIT (baton released) until it
                   is done; the vkWaitForFences / vkWaitSemaphores then does not hold ntgpu's replay loop (gpu/vkb_wire.h).
     op 4 (async batch): the batch is in the ring (gpu/vkb_wire.h VKB_ASYNC_OFF); the byte 2 to ntgpu, no reply: the guest goes on recording
                   while ntgpu replays it, and waits for its done counter with op 2 when it must (Session 8r).
   NT_GPU_HEAP=<MB> sizes the heap (default 4096, WoW64 256; WoW64 maps the area below 2 GB). The ntgpu process exits when its socket closes (this process ends). */
#define VKB_LAYOUT_ONLY
#include "gpu/vkb_wire.h"
static u8 *gpu_shm; static int gpu_sock = -1;
static NTSTATUS ntgpu_open(u64 *out)
{
    if (!getenv("NT_GPU")) return (NTSTATUS)0xC00000BB;   /* STATUS_NOT_SUPPORTED */
    if (gpu_shm) { *out = (u64)gpu_shm; return 0; }
    /* 64-bit default 4 GB (was 512 MB: Wow's DXVK d3d11 ran it out at exit, got VK_ERROR_OUT_OF_DEVICE_MEMORY and crashed in d3d11.dll).
       The memfd is sparse and ntgpu punches freed ranges back out, so only live allocations cost RAM. */
    u64 heap = (u64)(getenv("NT_GPU_HEAP") ? atoi(getenv("NT_GPU_HEAP")) : wow64 ? 256 : 4096) << 20, total = VKB_HEAP_OFF + heap;
    char self[1024]; ssize_t n = readlink("/proc/self/exe", self, sizeof self - 1); if (n <= 0) return (NTSTATUS)0xC00000BB; self[n] = 0;
    char *sl = strrchr(self, '/'); if (sl) *sl = 0;
    char path[1100], a1[16], a2[16]; snprintf(path, sizeof path, "%s/ntgpu", self);
    if (access(path, X_OK)) { fprintf(stderr, "[gpu] %s missing\n", path); return (NTSTATUS)0xC00000BB; }
    int fd = memfd_create("ntgpu", 0); if (fd < 0 || ftruncate(fd, (off_t)total)) return (NTSTATUS)0xC00000BB;
    /* WoW64: the 32-bit ICD addresses the mapping directly (vkMapMemory pointers), so place it below 2 GB like other 32-bit-visible memory */
    u8 *m = wow64 ? low_mmap(total, 0x80000000ull, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0) : mmap(NULL, total, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    if (m == MAP_FAILED) { fprintf(stderr, "[gpu] cannot map %llu MB shared area\n", (unsigned long long)(total >> 20)); close(fd); return (NTSTATUS)0xC00000BB; }
    struct vkb_ctl *ctl = (struct vkb_ctl *)m; ctl->magic = VKB_MAGIC; ctl->heap_off = VKB_HEAP_OFF; ctl->heap_size = heap; ctl->total = total;
    /* ReBAR maps (vkb_wire.h VKB_BAR_MAP): 64-bit only (they land anywhere; a 32-bit ICD could not address them); NT_GPU_BAR=0: off */
    if (!wow64 && !(getenv("NT_GPU_BAR") && *getenv("NT_GPU_BAR") == '0')) ctl->pad |= VKB_CTLF_LBAR;
    int sp[2]; if (socketpair(AF_UNIX, SOCK_STREAM, 0, sp)) { munmap(m, total); close(fd); return (NTSTATUS)0xC00000BB; }
    fcntl(sp[0], F_SETFD, FD_CLOEXEC);
    snprintf(a1, sizeof a1, "%d", fd); snprintf(a2, sizeof a2, "%d", sp[1]);
    pid_t p = fork();
    if (p == 0) { for (int s = 1; s < 32; s++) signal(s, SIG_DFL); execl(path, "ntgpu", a1, a2, (char *)NULL); _exit(127); }
    close(sp[1]); close(fd);
    if (p < 0) { close(sp[0]); munmap(m, total); return (NTSTATUS)0xC00000BB; }
    resv_add((u64)m, total); gpu_shm = m; gpu_sock = sp[0]; *out = (u64)m;
    return 0;
}
/* one byte from ntgpu, with the fd it may carry (SCM_RIGHTS; VKB_BAR_MAP) */
static ssize_t gpu_recv1(char *b, int *fd)
{
    char cb[CMSG_SPACE(sizeof(int))]; struct iovec io = { b, 1 }; struct msghdr m; ssize_t r;
    *fd = -1;
    do { memset(&m, 0, sizeof m); m.msg_iov = &io; m.msg_iovlen = 1; m.msg_control = cb; m.msg_controllen = sizeof cb;
         r = recvmsg(gpu_sock, &m, MSG_CMSG_CLOEXEC); } while (r < 0 && errno == EINTR);
    if (r == 1) for (struct cmsghdr *c = CMSG_FIRSTHDR(&m); c; c = CMSG_NXTHDR(&m, c))
        if (c->cmsg_level == SOL_SOCKET && c->cmsg_type == SCM_RIGHTS) { if (*fd >= 0) close(*fd); memcpy(fd, CMSG_DATA(c), sizeof *fd); }
    return r;
}
/* the ReBAR mappings ntgpu asked for (vkb_wire.h VKB_BAR_MAP), so an unmap can only drop one of them */
struct gpu_bar { u64 a, len; }; static struct gpu_bar *gbars; static int ngbars, capgbars;
/* a VKB_BAR_MAP / VKB_BAR_UNMAP message whose op byte (and fd) gpu_recv1 already read; h/me: the caller released the baton (resvs needs it) */
static int gpu_barmsg(char op, int fd, struct nthread *me, int h)
{
    struct vkb_barmsg bm; u8 *p = (u8 *)&bm + 1; size_t n = sizeof bm - 1;
    while (n) { ssize_t r = read(gpu_sock, p, n); if (r < 0 && errno == EINTR) continue; if (r <= 0) { if (fd >= 0) close(fd); return -1; } p += r; n -= (size_t)r; }
    if (op == VKB_BAR_MAP) {
        u64 a = 0;
        if (fd >= 0 && bm.len && bm.len < (1ull << 40)) {
            void *m = mmap(NULL, bm.len, (int)bm.prot & (PROT_READ | PROT_WRITE), MAP_SHARED, fd, (off_t)bm.off);
            if (m != MAP_FAILED) {
                a = (u64)m;
                if (ngbars == capgbars) { capgbars = capgbars ? capgbars * 2 : 256; gbars = realloc(gbars, capgbars * sizeof *gbars); }
                gbars[ngbars].a = a; gbars[ngbars].len = bm.len; ngbars++;
                if (h) ntk_baton_acquire(me);
                resv_add(a, bm.len);
                if (h) ntk_baton_release(me);
            } else fprintf(stderr, "[gpu] BAR map of %llu KB failed: %s\n", (unsigned long long)(bm.len >> 10), strerror(errno));
        }
        if (fd >= 0) close(fd);
        return write(gpu_sock, &a, 8) == 8 ? 0 : -1;
    }
    if (fd >= 0) close(fd);
    for (int i = 0; i < ngbars; i++) if (gbars[i].a == bm.addr && gbars[i].len == bm.len) {
        munmap((void *)bm.addr, bm.len); gbars[i] = gbars[--ngbars];
        if (h) ntk_baton_acquire(me);
        resv_del(bm.addr);
        if (h) ntk_baton_release(me);
        break;
    }
    return 0;
}
static NTSTATUS ntgpu_call(void)
{
    if (gpu_sock < 0) return (NTSTATUS)0xC0000008;   /* STATUS_INVALID_HANDLE */
    struct nthread *me = ntk_tls_me; int h = me && ntk_held; char b = 1; ssize_t r; int fd;
    if (h) ntk_baton_release(me);   /* a GPU call can block for long (vkQueueWaitIdle, fences): other guest threads keep running */
    r = write(gpu_sock, &b, 1);
    /* before its reply byte, ntgpu may ask for ReBAR maps / unmaps (only while a synchronous call is replayed: nekovk serializes them) */
    if (r == 1) while ((r = gpu_recv1(&b, &fd)) == 1 && (b == VKB_BAR_MAP || b == VKB_BAR_UNMAP)) if (gpu_barmsg(b, fd, me, h)) { r = -1; break; }
    if (r == 1 && fd >= 0) close(fd);
    if (h) ntk_baton_acquire(me);
    if (r != 1) { fprintf(stderr, "[gpu] ntgpu went away\n"); close(gpu_sock); gpu_sock = -1; return (NTSTATUS)0xC000014B; /* STATUS_PIPE_BROKEN */ }
    return 0;
}
static NTSTATUS ntgpu_kick(void)
{
    if (gpu_sock < 0) return (NTSTATUS)0xC0000008;
    char b = 2; ssize_t r;
    do r = write(gpu_sock, &b, 1); while (r < 0 && errno == EINTR);   /* a 1-byte write to a socketpair: only blocks if 200 KB of bytes queue up */
    if (r != 1) { fprintf(stderr, "[gpu] ntgpu went away\n"); close(gpu_sock); gpu_sock = -1; return (NTSTATUS)0xC000014B; }
    return 0;
}
static NTSTATUS ntgpu_wait(const u8 *a)
{
    u64 addr; u32 expect, ms; memcpy(&addr, a, 8); memcpy(&expect, a + 8, 4); memcpy(&ms, a + 12, 4);
    if (!gpu_shm || (addr & 3) || addr < (u64)gpu_shm + VKB_DMA_OFF || addr >= (u64)gpu_shm + VKB_REQ_OFF) return (NTSTATUS)0xC000000D;
    if (ms > 1000) ms = 1000;
    struct timespec ts = { ms / 1000, (long)(ms % 1000) * 1000000 };
    struct nthread *me = ntk_tls_me; int h = me && ntk_held;
    if (h) ntk_baton_release(me);
    syscall(SYS_futex, (u32 *)addr, FUTEX_WAIT, expect, &ts, NULL, 0);   /* not _PRIVATE: the waker is ntgpu */
    if (h) ntk_baton_acquire(me);
    return 0;
}
/* op 3: run the GPU wait in slot rdx (gpu/vkb_wire.h VKB_WAIT_OFF) on ntgpu's wait thread, off its replay loop */
static NTSTATUS ntgpu_gwait(u64 addr)
{
    if (!gpu_shm || gpu_sock < 0 || addr < (u64)gpu_shm + VKB_WAIT_OFF || addr >= (u64)gpu_shm + VKB_WAIT_OFF + VKB_WAIT_N * VKB_WAIT_STRIDE ||
        (addr - (u64)gpu_shm - VKB_WAIT_OFF) % VKB_WAIT_STRIDE) return (NTSTATUS)0xC000000D;
    volatile u32 *st = (volatile u32 *)addr;
    struct nthread *me = ntk_tls_me; int h = me && ntk_held;
    if (h) ntk_baton_release(me);
    __atomic_store_n(st, 1, __ATOMIC_SEQ_CST);
    syscall(SYS_futex, (u32 *)st, FUTEX_WAKE, 1, NULL, NULL, 0);
    NTSTATUS r = 0;
    while (__atomic_load_n(st, __ATOMIC_ACQUIRE) == 1) {
        struct timespec ts = { 1, 0 };
        syscall(SYS_futex, (u32 *)st, FUTEX_WAIT, 1, &ts, NULL, 0);
        if (__atomic_load_n(st, __ATOMIC_ACQUIRE) != 1) break;
        struct pollfd pf = { gpu_sock, 0, 0 };   /* still waiting: is ntgpu still there? */
        if (poll(&pf, 1, 0) > 0 && (pf.revents & (POLLHUP | POLLERR))) { r = (NTSTATUS)0xC000014B; break; }
    }
    if (h) ntk_baton_acquire(me);
    return r;
}
static NTSTATUS ntgpu_syscall(struct sc *c)
{
    switch (c->a[0]) {
    case 0: return ntgpu_open((u64 *)c->a[1]);
    case 1: return ntgpu_call();
    case 2: return ntgpu_wait((const u8 *)c->a[1]);
    case 3: return ntgpu_gwait(c->a[1]);
    case 4: return ntgpu_kick();
#ifdef NT_VKD
    case VKD_OP_OPEN: return vkd_open((struct vkd_open *)c->a[1]);
#else
    case 5: if (vkd_why[0] && getenv("NT_GPU") && !wow64) { static int said; if (!__atomic_exchange_n(&said, 1, __ATOMIC_RELAXED)) vkd_route(vkd_why); } break;   /* VKD_OP_OPEN */
#endif
    }
    return (NTSTATUS)0xC000000D;   /* STATUS_INVALID_PARAMETER */
}
