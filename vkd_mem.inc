/* vkd_mem.inc - ntlayer-direct only (NT_VKD): the mappings the host libraries make. With direct driver calls, mapped GPU memory is the
   driver's own mapping in this process; the program only borrows the pointer. Windows memory operations must never release or replace such a
   mapping (nekoNT's decommit / release / commit paths would, for any address they are handed).
   ntlayer-direct exports mmap / munmap / mremap, so every library's calls come through here (-rdynamic); calls from our own text are ours and
   are not recorded. The C library's internal mappings (malloc arenas, thread stacks) do not come this way, and no Windows pointer leads there. */
struct vkd_map { u64 lo, hi; };
static int vkd_nmaps; static volatile int vkd_map_lk;
#define VKD_MAPS_MAX 65536
static struct vkd_map vkd_map_store[VKD_MAPS_MAX];
static void vkd_maps_lock(void) { while (__atomic_exchange_n(&vkd_map_lk, 1, __ATOMIC_ACQUIRE)) __builtin_ia32_pause(); }
static void vkd_maps_unlock(void) { __atomic_store_n(&vkd_map_lk, 0, __ATOMIC_RELEASE); }
static void vkd_map_add_locked(u64 lo, u64 hi)
{
    if (vkd_nmaps < VKD_MAPS_MAX) vkd_map_store[vkd_nmaps++] = (struct vkd_map){ lo, hi };
    else { static int said; if (!said++) { static const char m[] = "[gpu] direct: driver mapping table full\n"; if (write(2, m, sizeof m - 1)) {} } }
}
static void vkd_map_remove_locked(u64 lo, u64 hi)   /* forget [lo, hi): whole entries, ends, or a hole in the middle */
{
    for (int i = 0; i < vkd_nmaps; ) {
        struct vkd_map *m = &vkd_map_store[i];
        if (m->hi <= lo || m->lo >= hi) { i++; continue; }
        u64 a = m->lo, b = m->hi;
        if (a < lo && b > hi) { m->hi = lo; vkd_map_add_locked(hi, b); i++; }
        else if (a < lo) { m->hi = lo; i++; }
        else if (b > hi) { m->lo = hi; i++; }
        else *m = vkd_map_store[--vkd_nmaps];
    }
}
static int vkd_mem_overlaps(u64 lo, u64 hi)
{
    int r = 0; vkd_maps_lock();
    for (int i = 0; i < vkd_nmaps && !r; i++) r = vkd_map_store[i].lo < hi && vkd_map_store[i].hi > lo;
    vkd_maps_unlock(); return r;
}
static int vkd_own_text(const void *ra) { return (const char *)ra >= &__executable_start && (const char *)ra < &etext; }
static long vkd_sys6(long nr, long a, long b, long c, long d, long e, long f)   /* from our own text: never trapped */
{
    register long r10 __asm__("r10") = d, r8 __asm__("r8") = e, r9 __asm__("r9") = f; long ret;
    __asm__ volatile("syscall" : "=a"(ret) : "a"(nr), "D"(a), "S"(b), "d"(c), "r"(r10), "r"(r8), "r"(r9) : "rcx", "r11", "memory");
    return ret;
}
static long vkd_ret(long r) { if (r < 0 && r > -4096) { errno = (int)-r; return -1; } return r; }
#define VKD_PAGES(n) (((u64)(n) + 0xfff) & ~0xfffull)
static inline __attribute__((always_inline)) void *vkd_mmap(const void *ra, void *a, size_t len, int prot, int flags, int fd, off_t off)
{
    long r = vkd_ret(vkd_sys6(SYS_mmap, (long)a, (long)len, prot, flags, fd, off));
    if (r != -1) {
        vkd_maps_lock();
        vkd_map_remove_locked((u64)r, (u64)r + VKD_PAGES(len));   /* whatever was recorded there has been replaced */
        if (!vkd_own_text(ra)) vkd_map_add_locked((u64)r, (u64)r + VKD_PAGES(len));
        vkd_maps_unlock();
        if (!vkd_own_text(ra)) sst_mapping(ra, len, 1);
    }
    return (void *)r;
}
void *mmap(void *a, size_t len, int prot, int flags, int fd, off_t off) { return vkd_mmap(__builtin_return_address(0), a, len, prot, flags, fd, off); }
void *mmap64(void *a, size_t len, int prot, int flags, int fd, off64_t off) { return vkd_mmap(__builtin_return_address(0), a, len, prot, flags, fd, (off_t)off); }
int munmap(void *a, size_t len)
{
    int r = (int)vkd_ret(vkd_sys6(SYS_munmap, (long)a, (long)len, 0, 0, 0, 0));
    if (!r) { vkd_maps_lock(); vkd_map_remove_locked((u64)a, (u64)a + VKD_PAGES(len)); vkd_maps_unlock(); if (!vkd_own_text(__builtin_return_address(0))) sst_mapping(__builtin_return_address(0), len, 0); }
    return r;
}
void *mremap(void *old, size_t oldlen, size_t newlen, int flags, ...)
{
    va_list ap; va_start(ap, flags); void *want = (flags & MREMAP_FIXED) ? va_arg(ap, void *) : NULL; va_end(ap);
    int host = !vkd_own_text(__builtin_return_address(0));
    long r = vkd_ret(vkd_sys6(SYS_mremap, (long)old, (long)oldlen, (long)newlen, flags, (long)want, 0));
    if (r != -1) {
        vkd_maps_lock();
        vkd_map_remove_locked((u64)old, (u64)old + VKD_PAGES(oldlen)); vkd_map_remove_locked((u64)r, (u64)r + VKD_PAGES(newlen));
        if (host) vkd_map_add_locked((u64)r, (u64)r + VKD_PAGES(newlen));
        vkd_maps_unlock();
    }
    return (void *)r;
}
