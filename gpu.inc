/* gpu.inc - GPU bridge transport (ours). Private service 0xFEE, used only by the guest Vulkan ICD gpu/nekovk.dll:
     op 0 (open):  rdx = u64 *out. Creates the shared memfd (control page, request area, reply area, heap that backs HOST_VISIBLE memory;
                   layout in gpu/vkb_wire.h), maps it, spawns the host replayer ./ntgpu <memfd> <sock> next to the ntlayer binary and returns
                   the mapping's address in *out. NT_GPU must be set (unset: STATUS_NOT_SUPPORTED, and nekovk lets the loader use the next ICD).
     op 1 (call):  the request is in place; one byte to ntgpu, then wait (baton released) for its one-byte reply.
     op 2 (wait):  rdx = { u64 addr; u32 expect, timeout_ms }: FUTEX_WAIT (shared, baton released) on a u32 of the dmabuf slot area
                   (VKB_DMA_OFF..VKB_REQ_OFF) while it equals expect; ntgpu FUTEX_WAKEs it when it frees a swapchain image (Session 8m).
   NT_GPU_HEAP=<MB> sizes the heap (default 512, WoW64 256; WoW64 maps the area below 2 GB). The ntgpu process exits when its socket closes (this process ends). */
#define VKB_LAYOUT_ONLY
#include "gpu/vkb_wire.h"
static u8 *gpu_shm; static int gpu_sock = -1;
static NTSTATUS ntgpu_open(u64 *out)
{
    if (!getenv("NT_GPU")) return (NTSTATUS)0xC00000BB;   /* STATUS_NOT_SUPPORTED */
    if (gpu_shm) { *out = (u64)gpu_shm; return 0; }
    u64 heap = (u64)(getenv("NT_GPU_HEAP") ? atoi(getenv("NT_GPU_HEAP")) : wow64 ? 256 : 512) << 20, total = VKB_HEAP_OFF + heap;
    char self[1024]; ssize_t n = readlink("/proc/self/exe", self, sizeof self - 1); if (n <= 0) return (NTSTATUS)0xC00000BB; self[n] = 0;
    char *sl = strrchr(self, '/'); if (sl) *sl = 0;
    char path[1100], a1[16], a2[16]; snprintf(path, sizeof path, "%s/ntgpu", self);
    if (access(path, X_OK)) { fprintf(stderr, "[gpu] %s missing\n", path); return (NTSTATUS)0xC00000BB; }
    int fd = memfd_create("ntgpu", 0); if (fd < 0 || ftruncate(fd, (off_t)total)) return (NTSTATUS)0xC00000BB;
    /* WoW64: the 32-bit ICD addresses the mapping directly (vkMapMemory pointers), so place it below 2 GB like other 32-bit-visible memory */
    u8 *m = wow64 ? low_mmap(total, 0x80000000ull, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0) : mmap(NULL, total, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    if (m == MAP_FAILED) { fprintf(stderr, "[gpu] cannot map %llu MB shared area\n", (unsigned long long)(total >> 20)); close(fd); return (NTSTATUS)0xC00000BB; }
    struct vkb_ctl *ctl = (struct vkb_ctl *)m; ctl->magic = VKB_MAGIC; ctl->heap_off = VKB_HEAP_OFF; ctl->heap_size = heap; ctl->total = total;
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
static NTSTATUS ntgpu_call(void)
{
    if (gpu_sock < 0) return (NTSTATUS)0xC0000008;   /* STATUS_INVALID_HANDLE */
    struct nthread *me = ntk_tls_me; int h = me && ntk_held; char b = 1; ssize_t r;
    if (h) ntk_baton_release(me);   /* a GPU call can block for long (vkQueueWaitIdle, fences): other guest threads keep running */
    r = write(gpu_sock, &b, 1);
    if (r == 1) do r = read(gpu_sock, &b, 1); while (r < 0 && errno == EINTR);
    if (h) ntk_baton_acquire(me);
    if (r != 1) { fprintf(stderr, "[gpu] ntgpu went away\n"); close(gpu_sock); gpu_sock = -1; return (NTSTATUS)0xC000014B; /* STATUS_PIPE_BROKEN */ }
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
static NTSTATUS ntgpu_syscall(struct sc *c)
{
    switch (c->a[0]) {
    case 0: return ntgpu_open((u64 *)c->a[1]);
    case 1: return ntgpu_call();
    case 2: return ntgpu_wait((const u8 *)c->a[1]);
    }
    return (NTSTATUS)0xC000000D;   /* STATUS_INVALID_PARAMETER */
}
