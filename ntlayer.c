#define _GNU_SOURCE
#include <cpuid.h>
#include <sys/time.h>
#include <sys/personality.h>
#include <stdio.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <signal.h>
#include <setjmp.h>
/* signal handlers re-enter from 32-bit code during WoW64 callbacks (rsp off the altstack): without autodisarm the kernel would put that frame at the altstack top, over the live outer handler */
#ifndef SS_AUTODISARM
#define SS_AUTODISARM (1U << 31)
#endif
static __thread unsigned long nt_cb_limit;
static __thread struct { unsigned api, depth, ret; unsigned long sp; } nt_cbring[16]; static __thread unsigned nt_cbring_n;   /* diag: this thread's last user callbacks */   /* diag: lowest live kernel frame while a user callback is outstanding */
static __thread unsigned long alt_lo, alt_hi;   /* this thread's sigaltstack (SS_AUTODISARM hides it from sigaltstack(NULL) inside handlers) */
#include <unistd.h>
#include <fcntl.h>
#include <errno.h>
#include <execinfo.h>
#include <dirent.h>
#include <fnmatch.h>
#include <poll.h>
#include <sys/wait.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <stddef.h>
#include <netinet/in.h>
#include <arpa/inet.h>
#include <sys/uio.h>
#include <sys/statvfs.h>
#include <sys/file.h>
#include <strings.h>
#include <time.h>
#include <ucontext.h>
#include <sys/mman.h>
#include <sys/prctl.h>
#include <sys/ioctl.h>
#include <drm/drm.h>   /* ntk_host_hz: the host monitor's refresh rate */
#include <sys/syscall.h>
#include <sys/stat.h>
#include <sys/random.h>
#include <asm/prctl.h>
#include <ctype.h>
#include <pthread.h>
#ifdef NT_VKD   /* ntlayer-direct: direct Vulkan driver calls (vkd_*.inc, gpu/vkd_host.inc) */
#define VK_NO_PROTOTYPES
#include <vulkan/vulkan.h>
#endif

/* getpid() is a real syscall (glibc no longer caches it), and in ntlayer-direct libc's syscalls are outside SUD's exempt range, so each one is a
   SIGSYS round trip (~1 us). win32k asks PsGetCurrentProcessId and the shared-lock owner checks ask for the pid ~25 times per empty PeekMessage.
   The pid is cached; every fork here goes through glibc fork(), whose atfork child handler clears it (a vfork child only _exits or execs). */
static int nt_pid_cache;
static void nt_pid_atfork_child(void) { nt_pid_cache = 0; }
__attribute__((constructor)) static void nt_pid_init(void) { pthread_atfork(NULL, NULL, nt_pid_atfork_child); }
static inline pid_t nt_getpid(void) { int p = __atomic_load_n(&nt_pid_cache, __ATOMIC_RELAXED); if (!p) { p = (int)syscall(SYS_getpid); __atomic_store_n(&nt_pid_cache, p, __ATOMIC_RELAXED); } return p; }
#define getpid() nt_getpid()

#define PR_SET_SYSCALL_USER_DISPATCH 59
#define PR_SYS_DISPATCH_ON 1
#define MS __attribute__((ms_abi))
typedef uint64_t u64; typedef uint32_t u32; typedef uint16_t u16; typedef uint8_t u8;
typedef int32_t NTSTATUS; typedef int64_t *i64p; typedef int32_t *i32p;
static int alt_floor_hit(u64 rsp, u64 fr, const char *what);
#define ST_OK 0
#define ST_NOTIMPL ((NTSTATUS)0xC0000002)
#define ST_INVALID_HANDLE ((NTSTATUS)0xC0000008)
#define ST_INVALID_PARAM ((NTSTATUS)0xC000000D)
#define ST_NOT_FOUND ((NTSTATUS)0xC0000034)
#define ST_PATH_NOT_FOUND ((NTSTATUS)0xC000003A)
/* NT process/thread ids are multiples of 4 (the low bit of a GDI handle-table owner is a flag), so Linux ids are scaled */
#define NTID(x) ((u64)(x) * 4)
#define ST_NO_MEMORY ((NTSTATUS)0xC0000017)
#define ST_INFO_LEN ((NTSTATUS)0xC0000004)
#define ST_BUF_TOO_SMALL ((NTSTATUS)0xC0000023)
#define ST_END_OF_FILE ((NTSTATUS)0xC0000011)
#define ST_ACCESS_DENIED ((NTSTATUS)0xC0000022)

static NTSTATUS ntk_cb_return(u64 res, u64 len, NTSTATUS st);
static void ntk_fb_dump(void); static void ntk_w32_process_exit(void);
static u8 **w32k_img_p;
static const char *sysroot;
static int trace = 1;
static __thread volatile char sud_selector;   /* per thread: each thread arms SUD on its own copy (guest code runs in parallel; see ntk_baton) */
#define ALLOW 0
#define BLOCK 1

#ifdef NT_VKD
#include <stdarg.h>
extern char __executable_start, etext;
static void sst_mapping(const void *ra, size_t len, int map);   /* sysstat.inc */
#include "vkd_mem.inc"
#endif
/* ---------------- syscall names ---------------- */
static void excall_dump(void);
static const char *sysnames[8192];
#include "sysstat.inc"
#include "qpc.inc"      /* the user-mode performance counter: qpc_now() and the KUSER_SHARED_DATA block */
#ifndef NT_VKD
static const char *sst_lib_of(u64 rip) { (void)rip; return NULL; }
#endif
/* Syscall names are matched by pointer: `name` in the dispatchers is always the sysnames[] entry for the call (or a string that matches
   nothing). SCIS(name, "NtX") resolves "NtX" to that entry once per call site, so a dispatch chain costs pointer compares, not strcmps. */
static const char *sc_key(const char *n) { for (int i = 0; i < 8192; i++) if (sysnames[i] && !strcmp(sysnames[i], n)) return sysnames[i]; return n; }
#define SCIS(v, lit) ((v) == ({ static const char *k_; const char *p_ = __atomic_load_n(&k_, __ATOMIC_RELAXED); \
    if (__builtin_expect(!p_, 0)) { p_ = sc_key("" lit); __atomic_store_n(&k_, p_, __ATOMIC_RELAXED); } p_; }))
/* getenv scans the whole environment; call sites on hot paths read their setting once */
#define ENVC(lit) ({ static const char *v_; static int i_; if (__builtin_expect(!__atomic_load_n(&i_, __ATOMIC_ACQUIRE), 0)) { v_ = getenv("" lit); __atomic_store_n(&i_, 1, __ATOMIC_RELEASE); } v_; })
static u32 sysnum_max;

#define RESV_MAX 32768
struct resv { u64 base, size; int view; u32 owner; int ph; };   /* view: created by NtMapViewOfSection (data/pagefile section), so NtUnmapViewOfSection really unmaps it.
   owner: the id of the NT thread ntlayer made this TEB or stack for, freed when that thread exits (threads.inc); 0 for everything else.
   ph: a placeholder (VirtualAlloc2 MEM_RESERVE_PLACEHOLDER): reserved address space that only MEM_REPLACE_PLACEHOLDER may fill, see vm_op_inner */
static struct resv resvs[RESV_MAX]; static int nresv;
static void resv_add(u64 b, u64 sz) { for (int i = 0; i < nresv; i++) if (resvs[i].base == b) { resvs[i].size = sz; return; } if (nresv < RESV_MAX) { int j = nresv++; resvs[j].base = b; resvs[j].size = sz; resvs[j].view = 0; resvs[j].owner = 0; resvs[j].ph = 0; } }
static void resv_add_view(u64 b, u64 sz) { resv_add(b, sz); for (int i = nresv - 1; i >= 0; i--) if (resvs[i].base == b) { resvs[i].view = 1; break; } }
static int resv_contains(u64 lo, u64 hi) { for (int i = 0; i < nresv; i++) if (lo >= resvs[i].base && hi <= resvs[i].base + resvs[i].size) return 1; return 0; }
static void resv_own(u64 b, u32 tid) { for (int i = 0; i < nresv; i++) if (resvs[i].base == b) { resvs[i].owner = tid; return; } }
static void resv_del(u64 b) { for (int i = 0; i < nresv; i++) if (resvs[i].base == b) { resvs[i] = resvs[--nresv]; return; } }
static void resv_set_ph(u64 b, int ph) { for (int i = 0; i < nresv; i++) if (resvs[i].base == b) { resvs[i].ph = ph; return; } }

/* ---------------- low (below-4GB) placement for WoW64 ----------------
   The ADDR_COMPAT_LAYOUT re-exec makes mmap(NULL) hand out addresses near TASK_SIZE/3 (far above 4GB), so any allocation that must be
   reachable from 32-bit code (ZeroBits, MEM_EXTENDED_PARAMETER AddressRequirements, PE32 images, TEB32/PEB32/32-bit stacks) is placed
   by an explicit bottom-up gap search over /proc/self/maps, 64K aligned, then claimed with MAP_FIXED_NOREPLACE (retry on a race). */
static __thread u64 vm_limit;   /* exclusive upper bound for the next 'A' allocation without an address (0 = anywhere) */
/* mmap(NULL, ...) at a 64 KB boundary: NT places every reservation and view on its allocation granularity, and programs build on it (Chromium
   rounds view pointers down to 64 KB to unmap them, PartitionAlloc and V8 check their reservations). mmap alone gives 4 KB alignment: Teams'
   WebView2 renderer got a quarter of its allocations and half of its views off the boundary and unmapped addresses that held no view. */
static void *mmap64k(size_t size, int prot, int flags, int fd, off_t off)
{
    size_t sz = (size + 0xfff) & ~(size_t)0xfff;
    u8 *r = mmap(NULL, sz + 0x10000, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0); if (r == MAP_FAILED) return MAP_FAILED;
    u8 *a = (u8 *)(((u64)r + 0xffff) & ~0xffffull);
    void *m = mmap(a, sz, prot, flags | MAP_FIXED, fd, off); if (m == MAP_FAILED) { munmap(r, sz + 0x10000); return MAP_FAILED; }
    if (a > r) munmap(r, a - r);
    if (r + sz + 0x10000 > a + sz) munmap(a + sz, (r + sz + 0x10000) - (a + sz));
    return a;
}
static void *low_mmap_scan(u64 size, u64 limit, int prot, int flags, int fd, off_t off)
{
    for (int tries = 0; tries < 16; tries++) {
        int mf = open("/proc/self/maps", O_RDONLY | O_CLOEXEC); if (mf < 0) return MAP_FAILED;
        static __thread char mb[1 << 16]; u64 cand = 0x10000; int found = 0; size_t have = 0; ssize_t n; int done = 0;
        while (!done && (n = read(mf, mb + have, sizeof mb - 1 - have)) > 0) {
            have += n; mb[have] = 0; char *p = mb, *nl;
            while ((nl = strchr(p, '\n'))) {
                u64 st = strtoull(p, NULL, 16), en = strtoull(strchr(p, '-') + 1, NULL, 16);
                if (st >= cand + size) { found = 1; done = 1; break; }
                if (en > cand) cand = (en + 0xffff) & ~0xffffull;
                if (cand + size > limit) { done = 1; break; }
                p = nl + 1;
            }
            have = strlen(p); memmove(mb, p, have);
        }
        close(mf);
        if (!found && cand + size <= limit && !done) found = 1;   /* gap after the last low mapping */
        if (!found || cand + size > limit) return MAP_FAILED;
        void *m = mmap((void *)cand, size, prot, flags | MAP_FIXED_NOREPLACE, fd, off);
        if (m == (void *)cand) return m;
        if (m != MAP_FAILED) munmap(m, size);
    }
    return MAP_FAILED;
}
/* Session 8p: the text scan above made the kernel format the whole maps file (thousands of lines in WoW) for every low allocation and was
   ~15% of WoW's main thread during area loads. The gap search now walks VMAs with PROCMAP_QUERY, starting at a per-size-class hint:
   low_hint[k] is a lower bound below which no free 64K-aligned slot of 2^k bytes exists. Allocating never invalidates a lower bound;
   every low munmap calls low_freed() to pull the hints down. A failed hinted walk rescans from the bottom, so a stale hint only costs time. */
static void ut_terminate_others(u32 status);
static void vmstk_check(u64 base, u64 size, u32 type, u64 rsp);
static int pmq_find(u64 a, int next, u64 *st, u64 *en, u64 *fl);
static u64 low_hint[34];
static int lclass(u64 sz) { int k = 63 - __builtin_clzll(sz); return k < 12 ? 12 : k > 33 ? 33 : k; }
static void low_freed(u64 b)   /* call after munmap of a range starting at b below 4GB */
{
    b &= ~0xffffull; if (b < 0x10000) b = 0x10000;
    u64 st, en, fl; int r = pmq_find(b, 1, &st, &en, &fl); u64 q = r == 1 ? st : 0x100000000ull;
    /* only the classes the new gap [b, q) can hold are lowered (lowering all of them made every large allocation re-walk the fragmented
       small-block area after each free). A gap that also merged with free space below b may be undercounted; that only places a later
       allocation higher, and an exhausted hinted walk rescans from the bottom. */
    for (int j = 12; j < 34 && (r < 0 || b + (1ull << j) <= q); j++) { u64 h = __atomic_load_n(&low_hint[j], __ATOMIC_RELAXED); while (h > b && !__atomic_compare_exchange_n(&low_hint[j], &h, b, 0, __ATOMIC_RELAXED, __ATOMIC_RELAXED)) ; }
}
/* returns the slot address, 0 if no slot below limit, 1 if PROCMAP_QUERY is unavailable */
static u64 low_walk(u64 size, u64 limit, u64 start)
{
    u64 first[34] = { 0 }, cand = (start + 0xffff) & ~0xffffull, st, en, fl, res = 0; int r;
    if (cand < 0x10000) cand = 0x10000;
    for (;;) {
        if (cand + size > limit) break;
        r = pmq_find(cand, 1, &st, &en, &fl); if (r < 0) return 1;
        u64 gap_end = r == 0 || st > limit ? limit : st;
        if (gap_end > cand) { u64 g = gap_end - cand; for (int j = 12; j < 34 && (1ull << j) <= g; j++) if (!first[j]) first[j] = cand; }
        if (gap_end >= cand + size) { res = cand; break; }
        if (r == 0) break;
        cand = (en + 0xffff) & ~0xffffull;
    }
    u64 scanned = res ? res : cand;
    for (int j = 12; j < 34; j++) { u64 h = __atomic_load_n(&low_hint[j], __ATOMIC_RELAXED); if (h < start) continue;
        u64 nh = first[j] ? first[j] : scanned; if (nh > h) __atomic_compare_exchange_n(&low_hint[j], &h, nh, 0, __ATOMIC_RELAXED, __ATOMIC_RELAXED); }
    return res;
}
static void *low_mmap(u64 size, u64 limit, int prot, int flags, int fd, off_t off)
{
    size = (size + 0xfff) & ~0xfffull; if (!limit || limit > 0x100000000ull) limit = 0x100000000ull;
    static int scan_only = -1; if (scan_only < 0) scan_only = getenv("NT_LOWSCAN") != NULL;
    if (scan_only) return low_mmap_scan(size, limit, prot, flags, fd, off);
    int k = lclass(size);
    for (int tries = 0; tries < 16; tries++) {
        u64 start = __atomic_load_n(&low_hint[k], __ATOMIC_RELAXED);
        u64 a = low_walk(size, limit, start);
        if (a == 1) return low_mmap_scan(size, limit, prot, flags, fd, off);
        if (!a && start > 0x10000) { for (int j = 0; j < 34; j++) __atomic_store_n(&low_hint[j], 0, __ATOMIC_RELAXED); a = low_walk(size, limit, 0); }   /* stale hint: full rescan */
        if (!a || a == 1) return a == 1 ? low_mmap_scan(size, limit, prot, flags, fd, off) : MAP_FAILED;
        void *m = mmap((void *)a, size, prot, flags | MAP_FIXED_NOREPLACE, fd, off);
        if (m == (void *)a) return m;
        if (m != MAP_FAILED) munmap(m, size);
    }
    return MAP_FAILED;
}
/* NT ZeroBits: 0 = no constraint, 1..31 = number of high address bits that must be zero (in a 32-bit sense), otherwise a mask of allowed bits */
static u64 zero_bits_limit(u64 zb)
{
    if (!zb) return 0;
    if (zb < 32) return 1ull << (32 - zb);
    int hb = 63 - __builtin_clzll(zb); return hb >= 47 ? 0 : 1ull << (hb + 1);
}

/* ---------------- PE mapping ---------------- */
struct pe { u8 *base; u64 pref; u32 size; u32 entry; u16 subsys; u16 machine; u16 chars; u32 filesize; u16 dllchars; u64 stack_res, stack_com; u16 submaj, submin; };

static u64 map_image_lim;   /* NtMapViewOfSection ZeroBits limit for the image being mapped (0 = none) */
static void ntk_bp_install(const char *modname, u8 *base, u64 size);
/* Apply base relocations to an image mapped at m (headers already copied) and set OptionalHeader.ImageBase to m, as the NT memory manager does
   for a relocated SEC_IMAGE view. Returns 0 if the image has no relocation directory (cannot move). */
static int img_reloc(void *m, u64 pref)
{
    u8 *nt = (u8 *)m + *(u32 *)((u8 *)m + 0x3c), *opt = nt + 24; int pe32 = *(u16 *)opt == 0x10b; u32 dd = pe32 ? 96 : 112;
    u32 rrva = *(u32 *)(opt + dd + 5 * 8), rsz = *(u32 *)(opt + dd + 5 * 8 + 4);
    if (!rrva || !rsz || (*(u16 *)(nt + 22) & 1)) return 0;   /* IMAGE_FILE_RELOCS_STRIPPED */
    u64 delta = (u64)m - pref;
    u8 *p = (u8 *)m + rrva, *end = p + rsz;
    while (p + 8 <= end) {
        u32 page = *(u32 *)p, blk = *(u32 *)(p + 4);
        if (blk < 8) break;
        for (u16 *e = (u16 *)(p + 8); (u8 *)(e + 1) <= p + blk; e++)
            if ((*e >> 12) == 10) *(u64 *)((u8 *)m + page + (*e & 0xfff)) += delta;
            else if ((*e >> 12) == 3) *(u32 *)((u8 *)m + page + (*e & 0xfff)) += (u32)delta;
        p += blk;
    }
    if (pe32) *(u32 *)(opt + 28) = (u32)(u64)m; else *(u64 *)(opt + 24) = (u64)m;
    return 1;
}

static u8 *map_image(int fd, struct pe *out, u64 force_base)
{
    struct stat st; fstat(fd, &st);
    u8 *file = mmap(0, st.st_size, PROT_READ, MAP_PRIVATE, fd, 0);
    if (file == MAP_FAILED || *(u16 *)file != 0x5a4d) return NULL;
    u8 *nt = file + *(u32 *)(file + 0x3c);
    if (memcmp(nt, "PE\0\0", 4)) return NULL;
    u16 nsec = *(u16 *)(nt + 6), optsz = *(u16 *)(nt + 20);
    u8 *opt = nt + 24;
    int pe32 = *(u16 *)opt == 0x10b; if (!pe32 && *(u16 *)opt != 0x20b) { munmap(file, st.st_size); return NULL; }
    u32 dd = pe32 ? 96 : 112;   /* data directories */
    u64 pref = pe32 ? *(u32 *)(opt + 28) : *(u64 *)(opt + 24);
    u32 imgsz = *(u32 *)(opt + 56), hdrsz = *(u32 *)(opt + 60);
    /* a WoW64 caller (the wow64 thunk passes ZeroBits 0x7fffffff) cannot hold a view above 2GB: a PE32+ mapped as an image from a 32-bit
       process (Battle.net reading BlizzardError.exe's resources) went to its 0x140000000 preference and the thunk truncated the base to
       0x40000000 -> AV in ntdll32 on the first header read */
    int lim = !force_base && map_image_lim && pref + imgsz > map_image_lim;
    void *m = lim ? MAP_FAILED : mmap((void *)(force_base ? force_base : pref), imgsz, PROT_READ | PROT_WRITE | PROT_EXEC,
                   MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED_NOREPLACE, -1, 0);
    if (m != (void *)(force_base ? force_base : pref)) {
        if (m != MAP_FAILED) munmap(m, imgsz);
        m = pe32 || lim ? low_mmap(imgsz, lim ? map_image_lim : 0x80000000ull, PROT_READ | PROT_WRITE | PROT_EXEC, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0)   /* 32-bit images live below 2GB */
                 : mmap(0, imgsz + 0x10000, PROT_READ | PROT_WRITE | PROT_EXEC, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
        if (m == MAP_FAILED) { munmap(file, st.st_size); return NULL; }
        /* relocated 64-bit images start on a 64K boundary like on Windows (mmap(0) gave 4K-aligned bases): Wow_loader.dll remaps itself as
           64K-aligned pagefile views at base+RVA, and a view base is rounded down to 64K, so a 4K-aligned image base put every view of its
           own code 0x6000 too low (SEGV at a garbage rip right after the remap) */
        if (!(pe32 || lim)) { u64 a = (u64)m, al = (a + 0xffff) & ~0xffffull, isz = ((u64)imgsz + 0xfff) & ~0xfffull;
            if (al > a) munmap(m, al - a); if (a + isz + 0x10000 > al + isz) munmap((void *)(al + isz), a + isz + 0x10000 - (al + isz)); m = (void *)al; }
    }
    memcpy(m, file, hdrsz);
    u8 *sec = opt + optsz;
    for (int i = 0; i < nsec; i++, sec += 40) {
        u32 vsz = *(u32 *)(sec + 8), va = *(u32 *)(sec + 12), rsz = *(u32 *)(sec + 16), ro = *(u32 *)(sec + 20);
        /* raw data is clipped to the PAGE-ROUNDED VirtualSize like Windows/Wine, not to VirtualSize itself: the file bytes between VirtualSize and the
           end of the last page are visible. Wow.exe's .text ends at 0x3c70e5c with raw data to 0x3c71000; its encrypted last page carries keystream
           there that Wow_loader's lazy decrypt turns into zeros, and the page hash then matches. Zero-filled instead, the decrypt left keystream in the
           tail, the hash of exe page 0x3c71000 mismatched (WL+0x70007c) and the protection raised c00000e5 INTERNAL_ERROR 0x302 30 s later */
        u32 vr = (vsz + 0xfff) & ~0xfffu, n = rsz < vr || !vsz ? rsz : vr;
        if (ro < st.st_size && n > st.st_size - ro) n = st.st_size - ro;
        /* never copy past the view: a section reaching beyond SizeOfImage (widl winmds computed SizeOfImage from the file size) wrote past
           the mapping and SEGV'd the CLR process mapping the winmd; clip to the image like the view bounds (valid images are unaffected) */
        { u64 isz = ((u64)imgsz + 0xfff) & ~0xfffull; if (va >= isz) n = 0; else if ((u64)va + n > isz) n = (u32)(isz - va); }
        if (ro && rsz && ro < st.st_size) memcpy((u8 *)m + va, file + ro, n);
    }
    if (force_base) img_reloc(m, pref);
    resv_add((u64)m, (imgsz + 0xfff) & ~0xfffull);
    out->base = m; out->pref = pref; out->size = imgsz;
    out->entry = *(u32 *)(opt + 16);
    out->subsys = *(u16 *)(opt + 68); out->dllchars = *(u16 *)(opt + 70);
    out->machine = *(u16 *)(nt + 4); out->chars = *(u16 *)(nt + 22);
    if (pe32) { out->stack_res = *(u32 *)(opt + 72); out->stack_com = *(u32 *)(opt + 76); }
    else { out->stack_res = *(u64 *)(opt + 72); out->stack_com = *(u64 *)(opt + 80); }
    out->submaj = *(u16 *)(opt + 48); out->submin = *(u16 *)(opt + 50);
    out->filesize = st.st_size;
    munmap(file, st.st_size);
    if (getenv("NT_MODMAP")) {   /* images are anonymous memory, so a profiler needs this to name guest code */
        char ln[64], img[600]; snprintf(ln, sizeof ln, "/proc/self/fd/%d", fd); ssize_t k = readlink(ln, img, sizeof img - 1); img[k < 0 ? 0 : k] = 0;
        char o[720]; int n = snprintf(o, sizeof o, "[modmap] %d %llx %x %s\n", (int)getpid(), (unsigned long long)(uintptr_t)m, imgsz, img); write(2, o, n); }
    return m;
}

/* Fake SCM: no services.exe/RPC here, so patch sechost.dll's service API (advapi32 forwards to it) to answer "every service exists and is RUNNING".
   Battle.net's installer refuses to run unless Secondary Logon (seclogon) is up. The patch is applied to the mapped image before ntdll relocates it. */
static void patch_sechost(u8 *m, int is64)
{
#define B(...) (const u8[]){ __VA_ARGS__ }
    struct stub { const char *name; const u8 *c64; int n64; const u8 *c32; int n32; };
    static const u8 h1_64[] = { 0xB8,1,0,0,0x5C, 0xC3 }, h2_64[] = { 0xB8,2,0,0,0x5C, 0xC3 }, one_64[] = { 0xB8,1,0,0,0, 0xC3 };
    static const u8 h1_32[] = { 0xB8,1,0,0,0x5C, 0xC2,0x0C,0 }, h2_32[] = { 0xB8,2,0,0,0x5C, 0xC2,0x0C,0 }, close_32[] = { 0xB8,1,0,0,0, 0xC2,4,0 }, start_32[] = { 0xB8,1,0,0,0, 0xC2,0x0C,0 };
    static const u8 qss_64[] = { 0x31,0xC0, 0x48,0x89,0x42,0x08, 0x48,0x89,0x42,0x10, 0x89,0x42,0x18, 0xC7,0x02,0x20,0,0,0, 0xC7,0x42,0x04,4,0,0,0, 0xC7,0x42,0x08,1,0,0,0, 0xB8,1,0,0,0, 0xC3 };
    static const u8 qsx_64[] = { 0x31,0xC0, 0x49,0x89,0x40,0x08, 0x49,0x89,0x40,0x10, 0x49,0x89,0x40,0x18, 0x41,0x89,0x40,0x20, 0x41,0xC7,0x00,0x20,0,0,0, 0x41,0xC7,0x40,0x04,4,0,0,0, 0x41,0xC7,0x40,0x08,1,0,0,0,
                                  0x48,0x8B,0x4C,0x24,0x28, 0x48,0x85,0xC9, 0x74,0x06, 0xC7,0x01,0x24,0,0,0, 0xB8,1,0,0,0, 0xC3 };
    /* QUERY_SERVICE_CONFIG: type WIN32_SHARE, start DEMAND, every string (BinaryPathName, LoadOrderGroup, Dependencies, ServiceStartName,
       DisplayName) -> an empty string right after the struct, like the real SCM (never NULL: Battle.net Agent.exe builds std::wstrings from
       lpBinaryPathName/lpServiceStartName/lpDisplayName and crashed on NULL at exe+0xd5f7). Needs 0x48 (x64) / 0x28 (x86) bytes; smaller ->
       ERROR_INSUFFICIENT_BUFFER (gs:[0x68] / fs:[0x34]) with *pcbBytesNeeded set */
    static const u8 qsc_64[] = { 0x4D,0x85,0xC9,0x74,0x07,0x41,0xC7,0x01,0x48,0x00,0x00,0x00,0x41,0x83,0xF8,0x48,0x72,0x38,0x31,0xC0,0x48,0x89,0x42,0x08,0x48,0x8D,0x4A,0x40,0x48,0x89,0x01,
                                  0x48,0x89,0x4A,0x10,0x48,0x89,0x4A,0x18,0x48,0x89,0x42,0x20,0x48,0x89,0x4A,0x28,0x48,0x89,0x4A,0x30,0x48,0x89,0x4A,0x38,0xC7,0x02,0x20,0x00,0x00,0x00,
                                  0xC7,0x42,0x04,0x03,0x00,0x00,0x00,0xB8,0x01,0x00,0x00,0x00,0xC3,0x65,0xC7,0x04,0x25,0x68,0x00,0x00,0x00,0x7A,0x00,0x00,0x00,0x31,0xC0,0xC3 };
    static const u8 qsc_32[] = { 0x8B,0x4C,0x24,0x10,0x85,0xC9,0x74,0x06,0xC7,0x01,0x28,0x00,0x00,0x00,0x83,0x7C,0x24,0x0C,0x28,0x72,0x35,0x8B,0x54,0x24,0x08,0x31,0xC0,0x89,0x42,0x08,
                                  0x8D,0x4A,0x24,0x89,0x01,0x89,0x4A,0x0C,0x89,0x4A,0x10,0x89,0x42,0x14,0x89,0x4A,0x18,0x89,0x4A,0x1C,0x89,0x4A,0x20,0xC7,0x02,0x20,0x00,0x00,0x00,
                                  0xC7,0x42,0x04,0x03,0x00,0x00,0x00,0xB8,0x01,0x00,0x00,0x00,0xC2,0x10,0x00,0x64,0xC7,0x05,0x34,0x00,0x00,0x00,0x7A,0x00,0x00,0x00,0x31,0xC0,0xC2,0x10,0x00 };
    /* x86 QueryServiceConfigW/A: like qsc_32 but BinaryPathName = C:\\Windows\\System32\\svchost.exe (a file that exists). The .NET 4.5 setup
       evaluates "service exists" by checking that the config's binary exists ("Binary '.exe' does not exist" for an empty path). Other strings are "". */
    static const u8 qscw_32[] = { 0x8B, 0x4C, 0x24, 0x10, 0x85, 0xC9, 0x74, 0x06, 0xC7, 0x01, 0x70, 0x00, 0x00, 0x00, 0x83, 0x7C, 0x24, 0x0C, 0x70, 0x72, 0x51, 0x8B, 0x54, 0x24, 0x08, 0x31, 0xC0, 0x89, 0x42, 0x08, 0x89, 0x42, 0x14, 0x8D, 0x4A, 0x24, 0x89, 0x4A, 0x0C, 0x8D, 0x4A, 0x62, 0x89, 0x4A, 0x10, 0x89, 0x4A, 0x18, 0x89, 0x4A, 0x1C, 0x89, 0x4A, 0x20, 0xC7, 0x02, 0x20, 0x00, 0x00, 0x00, 0xC7, 0x42, 0x04, 0x03, 0x00, 0x00, 0x00, 0x56, 0x57, 0x8D, 0x7A, 0x24, 0xE8, 0x00, 0x00, 0x00, 0x00, 0x5E, 0x81, 0xC6, 0x29, 0x00, 0x00, 0x00, 0xB9, 0x20, 0x00, 0x00, 0x00, 0x66, 0xF3, 0xA5, 0x5F, 0x5E, 0xB8, 0x01, 0x00, 0x00, 0x00, 0xC2, 0x10, 0x00, 0x64, 0xC7, 0x05, 0x34, 0x00, 0x00, 0x00, 0x7A, 0x00, 0x00, 0x00, 0x31, 0xC0, 0xC2, 0x10, 0x00, 0x43, 0x00, 0x3A, 0x00, 0x5C, 0x00, 0x57, 0x00, 0x69, 0x00, 0x6E, 0x00, 0x64, 0x00, 0x6F, 0x00, 0x77, 0x00, 0x73, 0x00, 0x5C, 0x00, 0x53, 0x00, 0x79, 0x00, 0x73, 0x00, 0x74, 0x00, 0x65, 0x00, 0x6D, 0x00, 0x33, 0x00, 0x32, 0x00, 0x5C, 0x00, 0x73, 0x00, 0x76, 0x00, 0x63, 0x00, 0x68, 0x00, 0x6F, 0x00, 0x73, 0x00, 0x74, 0x00, 0x2E, 0x00, 0x65, 0x00, 0x78, 0x00, 0x65, 0x00, 0x00, 0x00 };
    static const u8 qsca_32[] = { 0x8B, 0x4C, 0x24, 0x10, 0x85, 0xC9, 0x74, 0x06, 0xC7, 0x01, 0x50, 0x00, 0x00, 0x00, 0x83, 0x7C, 0x24, 0x0C, 0x50, 0x72, 0x50, 0x8B, 0x54, 0x24, 0x08, 0x31, 0xC0, 0x89, 0x42, 0x08, 0x89, 0x42, 0x14, 0x8D, 0x4A, 0x24, 0x89, 0x4A, 0x0C, 0x8D, 0x4A, 0x43, 0x89, 0x4A, 0x10, 0x89, 0x4A, 0x18, 0x89, 0x4A, 0x1C, 0x89, 0x4A, 0x20, 0xC7, 0x02, 0x20, 0x00, 0x00, 0x00, 0xC7, 0x42, 0x04, 0x03, 0x00, 0x00, 0x00, 0x56, 0x57, 0x8D, 0x7A, 0x24, 0xE8, 0x00, 0x00, 0x00, 0x00, 0x5E, 0x81, 0xC6, 0x28, 0x00, 0x00, 0x00, 0xB9, 0x20, 0x00, 0x00, 0x00, 0xF3, 0xA4, 0x5F, 0x5E, 0xB8, 0x01, 0x00, 0x00, 0x00, 0xC2, 0x10, 0x00, 0x64, 0xC7, 0x05, 0x34, 0x00, 0x00, 0x00, 0x7A, 0x00, 0x00, 0x00, 0x31, 0xC0, 0xC2, 0x10, 0x00, 0x43, 0x3A, 0x5C, 0x57, 0x69, 0x6E, 0x64, 0x6F, 0x77, 0x73, 0x5C, 0x53, 0x79, 0x73, 0x74, 0x65, 0x6D, 0x33, 0x32, 0x5C, 0x73, 0x76, 0x63, 0x68, 0x6F, 0x73, 0x74, 0x2E, 0x65, 0x78, 0x65, 0x00 };
    static const u8 qss_32[] = { 0x8B,0x54,0x24,0x08, 0x31,0xC0, 0x89,0x42,0x08, 0x89,0x42,0x0C, 0x89,0x42,0x10, 0x89,0x42,0x14, 0x89,0x42,0x18, 0xC7,0x02,0x20,0,0,0, 0xC7,0x42,0x04,4,0,0,0, 0xC7,0x42,0x08,1,0,0,0, 0xB8,1,0,0,0, 0xC2,8,0 };
    static const u8 qsx_32[] = { 0x8B,0x54,0x24,0x0C, 0x31,0xC0, 0x89,0x42,0x08, 0x89,0x42,0x0C, 0x89,0x42,0x10, 0x89,0x42,0x14, 0x89,0x42,0x18, 0x89,0x42,0x1C, 0x89,0x42,0x20, 0xC7,0x02,0x20,0,0,0, 0xC7,0x42,0x04,4,0,0,0, 0xC7,0x42,0x08,1,0,0,0,
                                  0x8B,0x4C,0x24,0x14, 0x85,0xC9, 0x74,0x06, 0xC7,0x01,0x24,0,0,0, 0xB8,1,0,0,0, 0xC2,0x14,0 };
    /* OpenServiceW("RpcSs") -> NULL, ERROR_SERVICE_DOES_NOT_EXIST; every other name -> handle 0x5C000002. Nothing serves combase's
       ncalrpc "irpcss" endpoint, and its RPCSS_CALL loop (combase/rpc.c) retries forever while start_rpcss() sees RpcSs RUNNING: Battle.net's
       CoCreateInstance of an unregistered CLSID spun 32k times on \pipe\lrpc\irpcss until the 32-bit stack overflowed (SEGV, exit). */
    static const u8 osw_64[] = { 0x48,0x85,0xD2, 0x74,0x29, 0x81,0x3A,0x52,0,0x70,0, 0x75,0x21, 0x81,0x7A,4,0x63,0,0x53,0, 0x75,0x18, 0x81,0x7A,8,0x73,0,0,0, 0x75,0x0F,
                                  0x65,0xC7,4,0x25,0x68,0,0,0,0x24,4,0,0, 0x31,0xC0, 0xC3, 0xB8,2,0,0,0x5C, 0xC3 };
    static const u8 osw_32[] = { 0x8B,0x4C,0x24,8, 0x85,0xC9, 0x74,0x2A, 0x81,0x39,0x52,0,0x70,0, 0x75,0x22, 0x81,0x79,4,0x63,0,0x53,0, 0x75,0x19, 0x81,0x79,8,0x73,0,0,0, 0x75,0x10,
                                  0x64,0xC7,5,0x34,0,0,0,0x24,4,0,0, 0x31,0xC0, 0xC2,0x0C,0, 0xB8,2,0,0,0x5C, 0xC2,0x0C,0 };
    /* GetUserNameA/W -> "Default" (matches USERNAME/USERPROFILE). advapi32's real one goes TokenUser -> LookupAccountSid -> \pipe\lsarpc,
       which has no server here (RPC_S_SERVER_UNAVAILABLE). rsaenh's CPAcquireContext calls GetUserNameA even for CRYPT_VERIFYCONTEXT, so every
       CryptAcquireContext -> crypt32 CryptMsg decode -> CryptQueryObject(PKCS7_SIGNED_EMBED) failed (CRYPT_E_NO_MATCH): Battle.net setup's
       signer-name check on Agent.exe ("Code sign verification failed for Agent, err=5"). Too small -> *pcch=8, ERROR_INSUFFICIENT_BUFFER. */
    static const u8 gua_64[] = { 0x83,0x3A,8, 0xC7,2,8,0,0,0, 0x72,0x13, 0x48,0xB8,'D','e','f','a','u','l','t',0, 0x48,0x89,1, 0xB8,1,0,0,0, 0xC3, 0x65,0xC7,4,0x25,0x68,0,0,0,0x7A,0,0,0, 0x31,0xC0, 0xC3 };
    static const u8 guw_64[] = { 0x83,0x3A,8, 0xC7,2,8,0,0,0, 0x72,0x21, 0x48,0xB8,'D',0,'e',0,'f',0,'a',0, 0x48,0x89,1, 0x48,0xB8,'u',0,'l',0,'t',0,0,0, 0x48,0x89,0x41,8, 0xB8,1,0,0,0, 0xC3,
                                  0x65,0xC7,4,0x25,0x68,0,0,0,0x7A,0,0,0, 0x31,0xC0, 0xC3 };
    static const u8 gua_32[] = { 0x8B,0x4C,0x24,4, 0x8B,0x54,0x24,8, 0x83,0x3A,8, 0xC7,2,8,0,0,0, 0x72,0x15, 0xC7,1,'D','e','f','a', 0xC7,0x41,4,'u','l','t',0, 0xB8,1,0,0,0, 0xC2,8,0,
                                  0x64,0xC7,5,0x34,0,0,0,0x7A,0,0,0, 0x31,0xC0, 0xC2,8,0 };
    static const u8 guw_32[] = { 0x8B,0x4C,0x24,4, 0x8B,0x54,0x24,8, 0x83,0x3A,8, 0xC7,2,8,0,0,0, 0x72,0x23, 0xC7,1,'D',0,'e',0, 0xC7,0x41,4,'f',0,'a',0, 0xC7,0x41,8,'u',0,'l',0, 0xC7,0x41,0xC,'t',0,0,0,
                                  0xB8,1,0,0,0, 0xC2,8,0, 0x64,0xC7,5,0x34,0,0,0,0x7A,0,0,0, 0x31,0xC0, 0xC2,8,0 };
    /* LookupAccountNameW(any name) -> S-1-5-32-544 (the TokenUser SID NtQueryInformationToken reports), domain "BUILTIN", SidTypeUser. The real
       one asks LSA over \pipe\lsarpc, which nothing serves, so Wine msi's set_user_sid_prop failed, UserSID stayed unset, and every deferred
       action name was cut short: "[data<=>%s<=>prod]%s" is sized with lstrlenW(NULL)=0 but prints "(null)", truncating the action
       name. Script 0 then halted on the first deferred CA ("unhandled msi action", 1626) before InstallFiles, so .NET 4.x "succeeded" with no
       files. Too small (cbSid < 16, cchDomain < 8, or Sid/Domain NULL) -> sizes set, ERROR_INSUFFICIENT_BUFFER. */
    static const u8 lan_64[] = { 0x4C,0x8B,0x54,0x24,0x30,0x41,0x8B,0x01,0x41,0x8B,0x0A,0x41,0xC7,0x01,0x10,0x00,0x00,0x00,0x41,0xC7,0x02,0x08,0x00,0x00,0x00,0x83,0xF8,0x10,0x72,0x68,0x83,0xF9,0x08,0x72,0x63,0x4D,0x85,0xC0,0x74,0x5E,0x48,0xB8,0x01,0x02,0x00,0x00,0x00,0x00,0x00,0x05,0x49,0x89,0x00,0x48,0xB8,0x20,0x00,0x00,0x00,0x20,0x02,0x00,0x00,0x49,0x89,0x40,0x08,0x4C,0x8B,0x5C,0x24,0x28,0x4D,0x85,0xDB,0x74,0x39,0x48,0xB8,0x42,0x00,0x55,0x00,0x49,0x00,0x4C,0x00,0x49,0x89,0x03,0x48,0xB8,0x54,0x00,0x49,0x00,0x4E,0x00,0x00,0x00,0x49,0x89,0x43,0x08,0x41,0xC7,0x02,0x07,0x00,0x00,0x00,0x4C,0x8B,0x5C,0x24,0x38,0x4D,0x85,0xDB,0x74,0x07,0x41,0xC7,0x03,0x01,0x00,0x00,0x00,0xB8,0x01,0x00,0x00,0x00,0xC3,0x65,0xC7,0x04,0x25,0x68,0x00,0x00,0x00,0x7A,0x00,0x00,0x00,0x31,0xC0,0xC3 };
    static const u8 lan_32[] = { 0x53,0x8B,0x5C,0x24,0x14,0x8B,0x54,0x24,0x1C,0x8B,0x03,0x8B,0x0A,0xC7,0x03,0x10,0x00,0x00,0x00,0xC7,0x02,0x08,0x00,0x00,0x00,0x83,0xF8,0x10,0x72,0x68,0x83,0xF9,0x08,0x72,0x63,0x8B,0x5C,0x24,0x10,0x85,0xDB,0x74,0x5B,0xC7,0x03,0x01,0x02,0x00,0x00,0xC7,0x43,0x04,0x00,0x00,0x00,0x05,0xC7,0x43,0x08,0x20,0x00,0x00,0x00,0xC7,0x43,0x0C,0x20,0x02,0x00,0x00,0x8B,0x5C,0x24,0x18,0x85,0xDB,0x74,0x38,0xC7,0x03,0x42,0x00,0x55,0x00,0xC7,0x43,0x04,0x49,0x00,0x4C,0x00,0xC7,0x43,0x08,0x54,0x00,0x49,0x00,0xC7,0x43,0x0C,0x4E,0x00,0x00,0x00,0xC7,0x02,0x07,0x00,0x00,0x00,0x8B,0x5C,0x24,0x20,0x85,0xDB,0x74,0x06,0xC7,0x03,0x01,0x00,0x00,0x00,0xB8,0x01,0x00,0x00,0x00,0x5B,0xC2,0x1C,0x00,0x64,0xC7,0x05,0x34,0x00,0x00,0x00,0x7A,0x00,0x00,0x00,0x31,0xC0,0x5B,0xC2,0x1C,0x00 };
    /* QueryServiceConfig2W/A(h, level, buf, cb, pcbNeeded): any level -> 0x40 zeroed bytes (no description, no failure actions, not delayed);
       cb < 0x40 -> *pcbNeeded=0x40, ERROR_INSUFFICIENT_BUFFER. ChangeServiceConfigW/A (11 args) and ChangeServiceConfig2W/A (3 args) -> TRUE.
       Without these the call reached advapi32's real RPC with the fake handle 0x5C000002 (rpcrt4 "invalid handle 5C000002"): the .NET 4.8
       CLR's NGen service client (mscorsvc.dll) failed, EEStartup returned E_FAIL and Squirrel's Update.exe exited -1 at CLR startup. */
    static const u8 qsc2_64[] = { 0x48,0x8B,0x44,0x24,0x28, 0x48,0x85,0xC0, 0x74,0x06, 0xC7,0x00,0x40,0,0,0, 0x41,0x83,0xF9,0x40, 0x72,0x14,
                                  0x57, 0x4C,0x89,0xC7, 0x31,0xC0, 0xB9,0x10,0,0,0, 0xF3,0xAB, 0x5F, 0xB8,1,0,0,0, 0xC3,
                                  0x65,0xC7,0x04,0x25,0x68,0,0,0,0x7A,0,0,0, 0x31,0xC0, 0xC3 };
    static const u8 qsc2_32[] = { 0x8B,0x4C,0x24,0x14, 0x85,0xC9, 0x74,0x06, 0xC7,0x01,0x40,0,0,0, 0x83,0x7C,0x24,0x10,0x40, 0x72,0x17,
                                  0x57, 0x8B,0x7C,0x24,0x10, 0x31,0xC0, 0xB9,0x10,0,0,0, 0xF3,0xAB, 0x5F, 0xB8,1,0,0,0, 0xC2,0x14,0,
                                  0x64,0xC7,0x05,0x34,0,0,0,0x7A,0,0,0, 0x31,0xC0, 0xC2,0x14,0 };
    static const u8 csc_32[] = { 0xB8,1,0,0,0, 0xC2,0x2C,0 };
#define S(a) a, sizeof a
    static const struct stub st[] = {
        { "GetUserNameA", S(gua_64), S(gua_32) }, { "GetUserNameW", S(guw_64), S(guw_32) },
        { "LookupAccountNameW", S(lan_64), S(lan_32) },
        { "OpenSCManagerW", S(h1_64), S(h1_32) }, { "OpenSCManagerA", S(h1_64), S(h1_32) },
        { "OpenServiceW", S(osw_64), S(osw_32) }, { "OpenServiceA", S(h2_64), S(h2_32) },
        { "CloseServiceHandle", S(one_64), S(close_32) },
        { "StartServiceW", S(one_64), S(start_32) }, { "StartServiceA", S(one_64), S(start_32) },
        { "QueryServiceConfigW", S(qsc_64), S(qscw_32) }, { "QueryServiceConfigA", S(qsc_64), S(qsca_32) },
        { "QueryServiceStatus", S(qss_64), S(qss_32) }, { "QueryServiceStatusEx", S(qsx_64), S(qsx_32) },
        { "QueryServiceConfig2W", S(qsc2_64), S(qsc2_32) }, { "QueryServiceConfig2A", S(qsc2_64), S(qsc2_32) },
        { "ChangeServiceConfigW", S(one_64), S(csc_32) }, { "ChangeServiceConfigA", S(one_64), S(csc_32) },
        { "ChangeServiceConfig2W", S(one_64), S(start_32) }, { "ChangeServiceConfig2A", S(one_64), S(start_32) },
    };
#undef S
#undef B
    u8 *nt = m + *(u32 *)(m + 0x3c), *opt = nt + 24; u32 dd = is64 ? 112 : 96;
    u32 erva = *(u32 *)(opt + dd), esz = *(u32 *)(opt + dd + 4), rrva = *(u32 *)(opt + dd + 40), rsz = *(u32 *)(opt + dd + 44); if (!erva) return;
    u8 *ex = m + erva; u32 nf = *(u32 *)(ex + 20), nn = *(u32 *)(ex + 24); u32 *fn = (u32 *)(m + *(u32 *)(ex + 28)), *nm = (u32 *)(m + *(u32 *)(ex + 32)); u16 *od = (u16 *)(m + *(u32 *)(ex + 36));
    for (u32 i = 0; i < nn; i++) {
        const char *en = (const char *)m + nm[i];
        for (size_t k = 0; k < sizeof st / sizeof st[0]; k++) if (!strcmp(en, st[k].name)) {
            u32 rva = fn[od[i]]; if (rva >= erva && rva < erva + esz) continue;   /* forwarder */
            u32 next = ~0u; for (u32 j = 0; j < nf; j++) if (fn[j] > rva && fn[j] < next) next = fn[j];
            const u8 *c = is64 ? st[k].c64 : st[k].c32; int n = is64 ? st[k].n64 : st[k].n32;
            if ((u64)next - rva < (u64)n) { fprintf(stderr, "[scm] %s too small to patch\n", en); continue; }
            memcpy(m + rva, c, n);
            for (u8 *p = m + rrva, *end = p + rsz; p + 8 <= end && *(u32 *)(p + 4); p += *(u32 *)(p + 4))   /* drop relocs inside the stub */
                for (u16 *e = (u16 *)(p + 8); (u8 *)e < p + *(u32 *)(p + 4); e++) { u32 r = *(u32 *)p + (*e & 0xfff); if (r + 8 > rva && r < rva + n) *e = 0; }
        }
    }
}

/* .NET 4.x chainer (IronMan SetupEngine.dll, x86): after WinVerifyTrust it re-checks the signer itself. GetDateFromCryptMsg only knows the
   legacy PKCS#9 counterSignature (1.2.840.113549.1.9.6); the payloads Microsoft now serves (netfx_Full_x64.msi, signed 2020 with a cert valid
   to 2021-12-02, "Code Signing PCA 2011" to 2026-07-08) carry only an RFC 3161 timestamp (1.3.6.1.4.1.311.3.3.1), so it logs "Failed to find
   countersignature OID" and builds the chain at the current time; CertVerifyCertificateChainPolicy(CERT_CHAIN_POLICY_BASE, dwFlags 0) then
   fails with CERT_E_EXPIRED (real Windows does the same today). Rewrite the block that fills CERT_CHAIN_POLICY_PARA so dwFlags =
   CERT_CHAIN_POLICY_IGNORE_ALL_NOT_TIME_VALID_FLAGS (7): signature, chaining and root checks still apply, only time validity is waived (as
   WinVerifyTrust, which this re-check follows, accepts via the timestamp). Exact-match on the 33 bytes plus the policy call that follows.
   It then pins the chain root: SHA-1 of the root's SubjectPublicKeyInfo (CryptHashPublicKeyInfo) must be one of three keys, Microsoft
   Root Authority (1997), Microsoft Root Certificate Authority (2001) and 22cd37f1.. (no root in crypt32's store has that key; most likely an
   internal test root). The 2012 build predates "Microsoft Root Certificate Authority 2011", which every current payload chains to, so it fails
   with "Root certificate public key did not match any expected keys" (0x80090327). Replace the third, unreachable pin with Root 2011's key
   (6a47a267..). The table is plain data in .text, not relocated. */
static void patch_ironman(u8 *m)
{
    static const u8 pat[] = { 0x33,0xC0, 0x8D,0x7D,0xDC, 0xAB,0xAB,                 /* xor eax,eax; lea edi,[ebp-24h]; stosd x2: para.dwFlags/pvExtra = 0 */
                              0x33,0xC0, 0x8D,0x7D,0xB8, 0xAB,0xAB,0xAB,0xAB,       /* status.dwError.. = 0 */
                              0x33,0xFF, 0x57, 0xC7,0x45,0xD8,0x0C,0,0,0, 0xC7,0x45,0xB4,0x14,0,0,0 };   /* xor edi,edi; push edi; para.cbSize=12; status.cbSize=20 */
    static const u8 tail[] = { 0x8B,0x46,0x0C, 0x8D,0x4D,0xB4, 0x51, 0x8D,0x4D,0xD8, 0x51, 0xFF,0x75,0x08, 0x8D,0x4E,0x0C, 0x6A,0x01, 0xFF,0x50,0x08 };  /* ...(1 = BASE, chain, &para, &status) */
    static const u8 rep[] = { 0x31,0xC0, 0x8D,0x7D,0xB8, 0xAB,0xAB,0xAB,0xAB,      /* xor eax,eax; lea edi,[ebp-48h]; stosd x4 */
                              0x89,0x45,0xE0, 0xC7,0x45,0xDC,7,0,0,0,               /* para.pvExtra = 0; para.dwFlags = 7 */
                              0x6A,0x0C, 0x8F,0x45,0xD8, 0xB0,0x14, 0x89,0x45,0xB4, /* para.cbSize = 12; status.cbSize = 20 */
                              0x33,0xFF, 0x57, 0x90 };                              /* xor edi,edi; push edi (SetLastError(0)) */
    static const u8 pins[60] = { 0x4a,0x5c,0x75,0x22,0xaa,0x46,0xbf,0xa4,0x08,0x9d,0x39,0x97,0x4e,0xbd,0xb4,0xa3,0x60,0xf7,0xa0,0x1d,   /* Root Authority */
                                 0x0e,0xac,0x82,0x60,0x40,0x56,0x27,0x97,0xe5,0x25,0x13,0xfc,0x2a,0xe1,0x0a,0x53,0x95,0x59,0xe4,0xa4,   /* Root CA (2001) */
                                 0x22,0xcd,0x37,0xf1,0xb1,0x47,0x50,0xae,0x53,0x7c,0x8c,0x6a,0x03,0x67,0x47,0xe2,0xb7,0x1e,0x17,0xb7 }; /* unknown */
    static const u8 root2011[20] = { 0x6a,0x47,0xa2,0x67,0xc9,0x2e,0x2f,0x19,0x68,0x8b,0x9b,0x86,0x61,0x66,0x95,0xed,0xc1,0x2c,0x13,0x00 };
    _Static_assert(sizeof pat == sizeof rep, "ironman patch size");
    u8 *nt = m + *(u32 *)(m + 0x3c), *sec = nt + 24 + *(u16 *)(nt + 20); u16 nsec = *(u16 *)(nt + 6);
    if (*(u16 *)(nt + 4) != 0x14c) return;
    for (int i = 0; i < nsec; i++, sec += 40) {
        if (!(*(u32 *)(sec + 36) & 0x20000000)) continue;
        u8 *p = m + *(u32 *)(sec + 12); u32 sz = *(u32 *)(sec + 8);
        for (u32 o = 0; o + sizeof pat + 6 + sizeof tail <= sz; o++)
            if (p[o] == 0x33 && !memcmp(p + o, pat, sizeof pat) && p[o + sizeof pat] == 0xFF && p[o + sizeof pat + 1] == 0x15 && !memcmp(p + o + sizeof pat + 6, tail, sizeof tail)) {
                memcpy(p + o, rep, sizeof rep);
                if (trace) fprintf(stderr, "[ironman] signer chain policy: ignore NOT_TIME_VALID at rva %#x\n", (u32)(p + o - m));
                break;
            }
        for (u32 o = 0; o + sizeof pins <= sz; o++)
            if (p[o] == 0x4A && !memcmp(p + o, pins, sizeof pins)) {
                memcpy(p + o + 40, root2011, sizeof root2011);
                if (trace) fprintf(stderr, "[ironman] root key pins: + Microsoft Root Certificate Authority 2011 at rva %#x\n", (u32)(p + o + 40 - m));
                break;
            }
    }
}

/* Apply per-section page protections like the NT memory manager does for SEC_IMAGE views. map_image leaves everything RWX;
   mozglue's patched BaseThreadInitThunk replaces any thread start routine whose page isn't exactly PAGE_EXECUTE_READ with a
   no-op, which silently killed every ntdll thread-pool worker (RtlpWorkerThreadProc) and hung msafd's nonblocking connect. */
static void img_secprot_w(u8 *m, int wonly);
static void img_secprot(u8 *m) { img_secprot_w(m, 0); }
/* wonly: a relocated image -- ntdll's LdrpSetProtection makes the non-writable sections RW for the fixups and restores them afterwards, but never touches
   writable ones, which stayed RWX. V8's OS::SetDataReadOnly (VirtualProtect(PAGE_READONLY) of its page-aligned flag block in .data) CHECKs the old
   protection is PAGE_READWRITE: every relocated libcef.dll process (CEF renderer/GPU/utility) died in a ud2. */
static void img_secprot_w(u8 *m, int wonly)
{
    u8 *nt = m + *(u32 *)(m + 0x3c), *opt = nt + 24, *sec = opt + *(u16 *)(nt + 20);
    u16 nsec = *(u16 *)(nt + 6); u32 hdrsz = *(u32 *)(opt + 60);
    if (!wonly) mprotect(m, (hdrsz + 0xfff) & ~0xfffu, PROT_READ);
    for (int i = 0; i < nsec; i++, sec += 40) {
        u32 vsz = *(u32 *)(sec + 8), va = *(u32 *)(sec + 12), rsz = *(u32 *)(sec + 16), ch = *(u32 *)(sec + 36);
        u32 sz = vsz ? vsz : rsz; if (!sz || (va & 0xfff)) continue;
        if (wonly && !(ch & 0x80000000)) continue;
        int p = ((ch & 0x40000000) ? PROT_READ : 0) | ((ch & 0x80000000) ? PROT_READ | PROT_WRITE : 0) | ((ch & 0x20000000) ? PROT_READ | PROT_EXEC : 0);
        mprotect(m + va, (sz + 0xfff) & ~0xfffu, p ? p : PROT_READ);
    }
}

static void *find_export(u8 *img, const char *name)
{
    u8 *opt = img + *(u32 *)(img + 0x3c) + 24;
    u32 erva = *(u32 *)(opt + (*(u16 *)opt == 0x10b ? 96 : 112));
    if (!erva) return NULL;
    u8 *ed = img + erva;
    u32 n = *(u32 *)(ed + 24);
    u32 *fn = (u32 *)(img + *(u32 *)(ed + 28)), *nm = (u32 *)(img + *(u32 *)(ed + 32));
    u16 *ord = (u16 *)(img + *(u32 *)(ed + 36));
    for (u32 i = 0; i < n; i++) if (!strcmp((char *)img + nm[i], name)) return img + fn[ord[i]];
    return NULL;
}

static void build_sysnames(u8 *img)
{
    u8 *opt = img + *(u32 *)(img + 0x3c) + 24;
    if (*(u16 *)opt == 0x10b) return;   /* 32-bit images: their syscall numbers belong to wow64's tables, not ours */
    if (!*(u32 *)(opt + 112)) return;
    u8 *ed = img + *(u32 *)(opt + 112);
    u32 n = *(u32 *)(ed + 24);
    u32 *fn = (u32 *)(img + *(u32 *)(ed + 28)), *nm = (u32 *)(img + *(u32 *)(ed + 32));
    u16 *ord = (u16 *)(img + *(u32 *)(ed + 36));
    for (u32 i = 0; i < n; i++) {
        const char *s = (char *)img + nm[i];
        if (s[0] != 'N' || s[1] != 't') continue;
        u8 *f = img + fn[ord[i]];
        if (f[0] == 0x4c && f[1] == 0x8b && f[2] == 0xd1 && f[3] == 0xb8 && f[8] == 0x0f && f[9] == 5) {
            u32 id = *(u32 *)(f + 4);
            if (id < 8192) { if (!sysnames[id]) sysnames[id] = s; if (id > sysnum_max) sysnum_max = id; }
        }
    }
}

/* ---------------- handles ---------------- */
enum { H_NONE, H_FILE, H_DIR, H_SECTION, H_EVENT, H_KEY, H_PROCESS, H_THREAD, H_TOKEN, H_OTHER, H_SEMA, H_MUTANT };
/* Mutant state, shared by every handle to the mutant (named aliases, local duplicates). owner = Linux pid << 32 | NT tid (0 = free), so it is
   unique across processes. It lives in calloc'd memory until the mutant is duplicated into another process (mut_share); then it moves to a
   memfd page that both processes map (the handle's fd) and owner changes use atomic CAS. An owner whose thread has exited (same process) or
   whose process is gone is treated as abandoned: the next wait takes ownership and returns STATUS_ABANDONED_WAIT_0 + index. */
struct mstate { u64 owner; int count; int pad; };
/* semaphore count and limit; every handle to one semaphore points at the same state (calloc'd, or a shared page once named or duplicated into another process) */
struct sstate { int count, max; };
static int sem_take(struct sstate *s)
{
    int c = __atomic_load_n(&s->count, __ATOMIC_ACQUIRE);
    while (c > 0) if (__atomic_compare_exchange_n(&s->count, &c, c - 1, 0, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) return 1;
    return 0;
}
static u64 mut_me(void) { u64 t; __asm__ volatile("movq %%gs:0x48, %0" : "=r"(t)); return (u64)getpid() << 32 | (u32)t; }
struct handle { int type; int fd; u8 psrv; /* named pipe: server end */ char path[512]; u32 attrs; u8 *base; struct pe pe; int signaled; char **dnames; int dn, dpos; char dpat[260]; int dstarted; int pid, ctl, exited; u32 exit_status; u64 child_peb, child_peb32; int inherit; int delete_on_close; u64 secsize; int secanon; int *sigp; int async; u64 iocp, iocp_key; int imptoken; int fdsock; struct mstate *ms; void *rk_hive; u32 rk_cell, rk_gen; u32 gacc; int gaccv, nodacl; int skipcp; int xpl, pnowait, given; u8 *mrem; u32 mremn, mremo; /* message pipe: unread rest of a message bigger than the last read */  u64 nsid; int nsfd; struct sstate *ss;};
#define MAXH 32768
#define INJ_BASE 24576  /* handle indices >= INJ_BASE are chosen by a parent that duplicates an object into this process (see inject_handle) */
#define H_RESV 15       /* injected slot reserved by the parent (written into this process's htab with process_vm_writev) until its inj_msg is drained */
static int fdsock_in = -1;  /* child side of the parent's fd-passing socket */
static void drain_injected(void);
static void stackon_dump(const u8 *buf, u32 len);
static struct handle htab[MAXH];
/* ---- cached reads without the baton (rd_fast) ----
   One word per slot, so every ordering question is settled by atomic read-modify-writes on it. H_IO_ARMED is set only by a successful
   baton-held read of a plain synchronous disk file, and cleared by h_unarm before anybody closes that slot: an armed slot is fully built
   and its fd stays open while a reader pins it. A pinned reader never blocks (RWF_NOWAIT) and never takes the baton, so the baton holder
   may spin until pins are gone. A read at the file position needs the slot to itself (H_IO_EXCL), because a partial one is rewound.
   H_IO_SLOW counts baton-path transfers and seeks, which may move the position: no fast reader starts meanwhile. */
#define H_IO_ARMED 0x80000000u
#define H_IO_EXCL  0x40000000u
#define H_IO_SLOW  0x00010000u
#define H_IO_SLOWS 0x3fff0000u
#define H_IO_PINS  0x0000ffffu
static u32 h_io[MAXH];
static u8 h_posshared[MAXH];   /* sticky until the slot is reused: another handle or process shares the Linux file position; never armed */
static inline int h_ioslot(const struct handle *h) { return h && h >= htab && h < &htab[MAXH-2] ? (int)(h - htab) : -1; }
static void h_io_wait(int i, u32 mask) { for (int n = 0; __atomic_load_n(&h_io[i], __ATOMIC_ACQUIRE) & mask; n++) if (n < 100) __builtin_ia32_pause(); else syscall(SYS_sched_yield); }
/* before a slot's fd is closed or the slot is freed */
static void h_unarm(struct handle *h) { int i = h_ioslot(h); if (i < 0) return; __atomic_fetch_and(&h_io[i], ~H_IO_ARMED, __ATOMIC_ACQ_REL); h_io_wait(i, H_IO_PINS | H_IO_EXCL); }
/* before a handle's fd (its file position) is given to another handle or process */
static void h_share(struct handle *h) { int i = h_ioslot(h); if (i < 0) return; h_posshared[i] = 1; h_unarm(h); }
/* around anything on the baton path that reads or moves the position */
static void h_slow_begin(int i) { __atomic_fetch_add(&h_io[i], H_IO_SLOW, __ATOMIC_ACQ_REL); h_io_wait(i, H_IO_PINS | H_IO_EXCL); }
static void h_slow_end(int i) { __atomic_fetch_sub(&h_io[i], H_IO_SLOW, __ATOMIC_ACQ_REL); }
static off_t h_lseek(struct handle *h, off_t o, int wh) { int i = h_ioslot(h); if (i >= 0) h_slow_begin(i); off_t r = lseek(h->fd, o, wh); int e = errno; if (i >= 0) h_slow_end(i); errno = e; return r; }
static u32 h_gen[MAXH];   /* bumped each time a slot gets a new object: file_rw() uses it to see a close + reuse while it ran unlocked */
/* htab is ~32 MB of BSS; only the used part is ever touched. h_top = 1 + highest local index handed out, inj_top = same for the injected range;
   scans go through H_EACH, which visits [from, h_top) and [INJ_BASE, inj_top) only. */
static int h_top = 1, inj_top = INJ_BASE, h_cur = 1;
static __thread int h_allocfail;
static inline int h_nx(int k) { k++; if (k >= h_top && k < INJ_BASE) k = INJ_BASE; if (k >= inj_top) k = MAXH - 2; return k; }
#define H_EACH(k, from) for (int k = h_nx((from) - 1); k < MAXH - 2; k = h_nx(k))
static int mem_readable(const void *p, size_t n) /* /dev/null writes never read the buffer, so they cannot probe memory */
{ static __thread u8 tmp[4096]; while (n) { size_t k = n < sizeof tmp ? n : sizeof tmp; struct iovec l = { tmp, k }, r = { (void *)p, k }; if (process_vm_readv(getpid(), &l, 1, &r, 1, 0) != (ssize_t)k) return 0; p = (const u8 *)p + k; n -= k; } return 1; }
/* NT_HSTAT=1: tag every handle with the creating syscall and its first caller outside ntdll/kernel32/kernelbase; dump live counts every 10 s */
static __thread const char *h_cursys; static __thread const u64 *h_cursp; static const char *h_tag[MAXH]; static u64 h_caller[MAXH];
static char h_proto[MAXH][40];
static struct { int tid; char how; } h_closed[MAXH];   /* last closer of each slot, for the failed-close log ('N' NtClose, 'O' win32k ObCloseHandle) */
static long hc_closebad, hc_dupcs, hc_dupcs_ign, hc_dupx_fall;
static long h_mono(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return t.tv_sec; }
static const char *mod_for(u64 a, u64 *off);
static void h_stat(int force)
{
    static long last; long now = h_mono(); if (!force && now - last < 10) return; last = now;
    int c[16] = { 0 }; H_EACH(i, 1) c[htab[i].type & 15]++;
    int ninj = 0, nunt = 0; H_EACH(i, 1) if (htab[i].type != H_NONE) { if (i >= INJ_BASE) ninj++; else if (!h_tag[i]) nunt++; }
    fprintf(stderr, "[hstat] pid=%d t=%ld:", (int)getpid(), (long)now); for (int t = 0; t < 12; t++) fprintf(stderr, " %d=%d", t, c[t]); fprintf(stderr, " inj=%d untagged=%d top=%d/%d closebad=%ld dupcs=%ld dupcs_ign=%ld dupx_fall=%ld\n", ninj, nunt, h_top, inj_top, hc_closebad, hc_dupcs, hc_dupcs_ign, hc_dupx_fall);
    static struct { const char *s; u64 a; int n, t; } top[1024]; int nt = 0;
    H_EACH(i, 1) if (htab[i].type != H_NONE && h_tag[i]) { int k = 0; for (; k < nt; k++) if (top[k].s == h_tag[i] && top[k].a == h_caller[i] && top[k].t == htab[i].type) break;
        if (k == nt) { if (nt == 1024) continue; top[nt].s = h_tag[i]; top[nt].a = h_caller[i]; top[nt].t = htab[i].type; top[nt].n = 0; nt++; } top[k].n++; }
    { static struct { char n[40]; int c; } pr[128]; int np = 0; for (int i = 1; i < h_top; i++) if (htab[i].type == H_EVENT && h_proto[i][0]) { int k = 0; for (; k < np; k++) if (!strcmp(pr[k].n, h_proto[i])) break; if (k == np) { if (np == 128) continue; strcpy(pr[np].n, h_proto[i]); pr[np].c = 0; np++; } pr[k].c++; }
      for (int k = 0; k < np; k++) if (pr[k].c >= 3) fprintf(stderr, "[hstat]   proto %s: %d live\n", pr[k].n, pr[k].c); }
    for (int r = 0; r < 10 && nt; r++) { int b = 0; for (int k = 1; k < nt; k++) if (top[k].n > top[b].n) b = k; if (top[b].n < 10) break; u64 off; const char *m = mod_for(top[b].a, &off);
        fprintf(stderr, "[hstat]   %5d t=%d %s from %s+%#lx\n", top[b].n, top[b].t, top[b].s, m, (unsigned long)off); top[b] = top[--nt]; }
}
static void h_proto_probe(int i) /* diag: MessageChannel ctor (CreateEventW manual-reset) -> name the owning IPDL protocol (ctor arg stored at this+0x90) */
{
    u64 off; const char *m = mod_for(h_caller[i], &off); if (strcasecmp(m, "xul.dll") || off != 0x53eacf) return;
    u64 sp[160]; struct iovec l = { sp, sizeof sp }, r = { (void *)h_cursp, sizeof sp }; ssize_t got = process_vm_readv(getpid(), &l, 1, &r, 1, 0); int ns = got > 0 ? (int)(got / 8) : 0;
    for (int k = 0; k < ns; k++) { u64 q = 0; struct iovec l2 = { &q, 8 }, r2 = { (void *)(sp[k] + 0x90), 8 }; if (process_vm_readv(getpid(), &l2, 1, &r2, 1, 0) != 8) continue;
        u64 o2; const char *m2 = mod_for(q, &o2); if (strcasecmp(m2, "xul.dll")) continue; char nm[40] = { 0 }; struct iovec l3 = { nm, 39 }, r3 = { (void *)q, 39 };
        if (process_vm_readv(getpid(), &l3, 1, &r3, 1, 0) == 39 && nm[0] == 'P' && nm[1] >= 'A' && nm[1] <= 'Z') { memcpy(h_proto[i], nm, 40); return; } }
    strcpy(h_proto[i], "?");
}
static int h_alloc(int type)
{
    static int hs = -1; if (hs < 0) hs = getenv("NT_HSTAT") != NULL;
    for (int n = 0, top = h_top, i = h_cur; n <= top; n++, i = i + 1 < top ? i + 1 : 1) {
        if (n == top) { i = __atomic_fetch_add(&h_top, 1, __ATOMIC_ACQ_REL); if (i >= INJ_BASE) { __atomic_store_n(&h_top, INJ_BASE, __ATOMIC_RELEASE); break; } }
        else if (i >= top || htab[i].type != H_NONE) continue;
        int z = H_NONE; if (!__atomic_compare_exchange_n(&htab[i].type, &z, type, 0, __ATOMIC_ACQ_REL, __ATOMIC_RELAXED)) continue;
        memset((char *)&htab[i] + sizeof(int), 0, sizeof htab[i] - sizeof(int)); htab[i].fd = -1; h_unarm(&htab[i]); h_posshared[i] = 0; h_cur = i + 1; __atomic_add_fetch(&h_gen[i], 1, __ATOMIC_RELEASE);
        if (hs) { h_tag[i] = h_cursys; h_caller[i] = 0; h_proto[i][0] = 0; u64 sp[160]; int ns = 0;
            if (h_cursp) { struct iovec l = { sp, sizeof sp }, r = { (void *)h_cursp, sizeof sp }; ssize_t got = process_vm_readv(getpid(), &l, 1, &r, 1, 0); ns = got > 0 ? (int)(got / 8) : 0; }
            for (int k = 0; k < ns; k++) { u64 off; const char *m = mod_for(sp[k], &off); if (*m != '?' && strncasecmp(m, "ntdll", 5) && strncasecmp(m, "kernel", 6)) { u8 cb[6]; struct iovec l2 = { cb, 6 }, r2 = { (void *)(sp[k] - 6), 6 };
                if (process_vm_readv(getpid(), &l2, 1, &r2, 1, 0) == 6 && cb[0] == 0xff && cb[1] == 0x15) { u64 slot = sp[k] + (u64)(long)*(int *)(cb + 2), tgt = 0; struct iovec l3 = { &tgt, 8 }, r3 = { (void *)slot, 8 };
                    u64 o2; const char *m2 = process_vm_readv(getpid(), &l3, 1, &r3, 1, 0) == 8 ? mod_for(tgt, &o2) : "?";
                    if (!strncasecmp(m2, "kernel", 6) || !strncasecmp(m2, "ntdll", 5) || !strncasecmp(m2, "api-ms", 6)) { h_caller[i] = sp[k]; break; } } } }
            h_stat(0); }
        return i; }
    h_allocfail = 1;
    { static int warned; if (!warned++) { int c[16] = {0}; for (int i = 1; i < INJ_BASE; i++) c[htab[i].type & 15]++;
        fprintf(stderr, "[h] handle table full (type %d):", type); for (int t = 0; t < 12; t++) fprintf(stderr, " %d=%d", t, c[t]); fputc('\n', stderr);
        if (getenv("NT_HDUMP")) for (int i = 1; i < INJ_BASE; i++) fprintf(stderr, "[h] %d t=%d %s\n", i, htab[i].type, htab[i].path); } }
    return 0;
}
#define H2I(h) ((int)((h) >> 2))
#define I2H(i) ((u64)(i) << 2)
/* A real handle to this process (NtOpenProcess on our own pid, NtDuplicateObject of NtCurrentProcess()) is an H_PROCESS entry whose pid is
   our own; h_get maps it to the pseudo-handle slot so every "is it us?" check (htab[MAXH-1]) treats it as self, as Windows does. NtClose
   frees the entry by index. */
static pid_t h_mypid_v;
static inline pid_t h_mypid(void) { if (!h_mypid_v) h_mypid_v = getpid(); return h_mypid_v; }
static inline int h_is_selfproc(int i) { return i > 0 && i < MAXH - 2 && htab[i].type == H_PROCESS && htab[i].pid > 0 && htab[i].pid == h_mypid(); }
static struct handle *h_get(u64 h)
{
    if (h == (u64)-1) { return &htab[MAXH - 1]; }
    if (h == (u64)-2) { return &htab[MAXH - 2]; }
    int i = H2I(h); if (i >= INJ_BASE && i < MAXH - 2 && fdsock_in >= 0) { int t = __atomic_load_n(&htab[i].type, __ATOMIC_ACQUIRE);
        if (t == H_NONE || t == H_RESV) drain_injected();
        /* H_RESV: the parent has sent (or is sending) this one and inj_drainer may be mid-install: wait for it (bounded: a dead parent) */
        for (int w = 0; w < 2000 && __atomic_load_n(&htab[i].type, __ATOMIC_ACQUIRE) == H_RESV; w++) { struct timespec ts = { 0, 100000 }; nanosleep(&ts, NULL); drain_injected(); } }
    if (i <= 0 || i >= MAXH - 2 || htab[i].type == H_NONE || htab[i].type == H_RESV) return NULL; if (h_is_selfproc(i)) return &htab[MAXH - 1]; return &htab[i];
}

/* ---------------- NT struct helpers ---------------- */
struct ustr { u16 len, max; u32 pad; u16 *buf; };
struct objattr { u32 len; u32 pad; u64 root; struct ustr *name; u32 attrs; u32 pad2; u64 sd, sqos; };

static void u16_to_ascii(const u16 *w, int n, char *out, int outsz)
{
    int i; for (i = 0; i < n && i < outsz - 1; i++) out[i] = w[i] < 128 ? (char)w[i] : '?'; out[i] = 0;
}
static const char *basename_of(const char *p) { const char *s = strrchr(p, '\\'); return s ? s + 1 : p; }

static int resolve_ci(const char *root, const char *ntpath, char *out, size_t outsz)
{
    char cur[1024]; snprintf(cur, sizeof cur, "%s", root);
    char tmp[1024]; snprintf(tmp, sizeof tmp, "%s", ntpath);
    for (char *tok = strtok(tmp, "\\/"); tok; tok = strtok(NULL, "\\/")) {
        if (!*tok || !strcmp(tok, ".")) continue;
        const char *sep = cur[0] && cur[strlen(cur) - 1] == '/' ? "" : "/";   /* a drive rooted at host '/' (Z:) */
        char probe[1400]; snprintf(probe, sizeof probe, "%s%s%s", cur, sep, tok);
        struct stat st;
        if (stat(probe, &st) == 0) { snprintf(cur, sizeof cur, "%s", probe); continue; }
        DIR *d = opendir(cur); int found = 0;
        if (d) { struct dirent *e; while ((e = readdir(d))) if (!strcasecmp(e->d_name, tok)) { char t2[1024]; snprintf(t2, sizeof t2, "%s%s%s", cur, sep, e->d_name); snprintf(cur, sizeof cur, "%s", t2); found = 1; break; } closedir(d); }
        if (!found) { snprintf(out, outsz, "%s%s%s", cur, sep, tok); return -1; }
    }
    snprintf(out, outsz, "%s", cur);
    return 0;
}

/* NT_DXVK=1 (opt-in, ours): C:\Windows\system32\<x>.dll and SysWOW64\<x>.dll resolve to <sysroot>/dxvk/{x64,i386}/<x>.dll when that file exists
   (mksysroot.py links Proton-GE's DXVK d3d9/dxgi/d3d11/d3d10core/d3d8 and vkd3d-proton's d3d12/d3d12core there). Unset: the wined3d DLLs
   in the image stay the default. */
static int dxvk_on = -1;   /* cached NT_DXVK; reset by the child auto-DXVK decision in main */
static int dxvk_redirect(const char *rel, char *out, size_t outsz)
{
    if (dxvk_on < 0) { const char *e = getenv("NT_DXVK"); dxvk_on = e && *e && strcmp(e, "0"); }
    if (!dxvk_on) return 0;
    while (*rel == '\\' || *rel == '/') rel++;
    const char *arch = !strncasecmp(rel, "windows\\system32\\", 17) ? "x64" : !strncasecmp(rel, "windows\\syswow64\\", 17) ? "i386" : NULL;
    if (!arch || strpbrk(rel + 17, "\\/") || strlen(rel + 17) > 64) return 0;
    char f[80]; int i; for (i = 0; rel[17 + i]; i++) f[i] = tolower((unsigned char)rel[17 + i]); f[i] = 0;
    snprintf(out, outsz, "%s/dxvk/%s/%s", sysroot, arch, f);
    return access(out, F_OK) == 0;
}
/* Drive letters, Wine-style. C: is always <sysroot>/c. Any other letter maps onto a host directory through NT_DRIVE_<L>=/host/dir (env wins,
   e.g. the manager's portable-app D:) or the symlink <sysroot>/dosdevices/<l>: -> /host/dir. A letter exists only while its target is a
   directory, and an unmapped letter resolves to nothing (it used to fall through to C:). drv_seed() runs once per process: a new dosdevices/
   gets z: -> / (the host root), and every block-device mount under /media, /run/media or /mnt, every CIFS/NFS/sshfs mount and every GVFS network
   share gets the next free letter from E: (D: is left to NT_DRIVE_D) the first time it is seen (dosdevices/.seen, so a link the user deletes stays deleted; dosdevices/.noauto turns this off).
   NT_HOSTDRIVES=0 ignores dosdevices entirely (only C: and NT_DRIVE_* letters exist). */
static char drv_root[26][512]; static u32 drv_mask; static dev_t drv_dev[26]; static time_t drv_loaded;
static int hostdrv_off(void) { const char *e = getenv("NT_HOSTDRIVES"); return e && *e == '0'; }
static void drv_load(void)
{
    u32 m = 0;
    for (int i = 0; i < 26; i++) {
        char r[512] = ""; const char *e;
        if (i == 2) snprintf(r, sizeof r, "%s/c", sysroot);
        else { char ev[16]; snprintf(ev, sizeof ev, "NT_DRIVE_%c", 'A' + i); e = getenv(ev);
            if (e && *e) snprintf(r, sizeof r, "%s", e);
            else if (!hostdrv_off()) { char ln[1100], t[500]; snprintf(ln, sizeof ln, "%s/dosdevices/%c:", sysroot, 'a' + i); ssize_t k = readlink(ln, t, sizeof t - 1);
                if (k > 0) { t[k] = 0; if (t[0] == '/') snprintf(r, sizeof r, "%s", t); else snprintf(r, sizeof r, "%s/dosdevices/%s", sysroot, t); } } }
        struct stat st; if (r[0] && stat(r, &st) == 0 && S_ISDIR(st.st_mode)) { m |= 1u << i; drv_dev[i] = st.st_dev; } else r[0] = 0;
        memcpy(drv_root[i], r, sizeof r);
    }
    drv_mask = m; drv_loaded = time(NULL);
}
static int drv_letter(const char *p) { int c = toupper((unsigned char)p[0]); return c >= 'A' && c <= 'Z' && p[1] == ':' ? c - 'A' : -1; }
/* the drive letter of an NT path (\??\X:..., X:...), -1 if none */
static int nt_drive_of(const char *nt) { if (!strncmp(nt, "\\??\\", 4)) nt += 4; else if (!strncasecmp(nt, "\\DosDevices\\", 12)) nt += 12; return drv_letter(nt); }
/* link a newly seen host directory to the next free letter from E: */
static void drv_seed_one(const char *dd, const char *host, char *seen, size_t seensz)
{
    char f[1200], key[1100]; snprintf(key, sizeof key, "\n%s\n", host); char ws[16400]; snprintf(ws, sizeof ws, "\n%s", seen); if (strstr(ws, key)) return;
    drv_load(); int have = 0, free_l = -1;
    for (int i = 0; i < 26; i++) { char ln[1200], t[600]; snprintf(ln, sizeof ln, "%s/%c:", dd, 'a' + i); ssize_t k = readlink(ln, t, sizeof t - 1);
        if (k > 0) { t[k] = 0; if (!strcmp(t, host)) have = 1; }
        else if (free_l < 0 && i >= 4 && i < 25 && !(drv_mask & 1u << i) && access(ln, F_OK) != 0) free_l = i; }
    if (!have && free_l >= 0) { char ln[1200]; snprintf(ln, sizeof ln, "%s/%c:", dd, 'a' + free_l); if (symlink(host, ln)) {} }
    else if (!have) return;                                     /* no free letter: try again another time */
    size_t sl = strlen(seen); if (sl + strlen(host) + 2 < seensz) { snprintf(seen + sl, seensz - sl, "%s\n", host); snprintf(f, sizeof f, "%s/.seen", dd); FILE *sf = fopen(f, "w"); if (sf) { fputs(seen, sf); fclose(sf); } }
}
/* network filesystems the kernel (or sshfs) mounted: wanted wherever the user put them */
static int drv_netfs(const char *fs) { return !strcmp(fs, "cifs") || !strcmp(fs, "smb3") || !strcmp(fs, "nfs") || !strcmp(fs, "nfs4") || !strcmp(fs, "fuse.sshfs"); }
static void drv_seed(void)
{
    char dd[1100], f[1200]; snprintf(dd, sizeof dd, "%s/dosdevices", sysroot);
    if (hostdrv_off()) return;
    if (mkdir(dd, 0755) == 0) { snprintf(f, sizeof f, "%s/z:", dd); if (symlink("/", f)) {} }
    snprintf(f, sizeof f, "%s/.noauto", dd); if (access(f, F_OK) == 0) return;
    FILE *mi = fopen("/proc/self/mountinfo", "r"); if (!mi) return;
    snprintf(f, sizeof f, "%s/.lock", dd); int lk = open(f, O_RDWR | O_CREAT | O_CLOEXEC, 0644); if (lk >= 0) flock(lk, LOCK_EX);
    char seen[16384] = ""; snprintf(f, sizeof f, "%s/.seen", dd); { FILE *sf = fopen(f, "r"); if (sf) { size_t k = fread(seen, 1, sizeof seen - 1, sf); seen[k] = 0; fclose(sf); } }
    char line[2048];
    while (fgets(line, sizeof line, mi)) {
        char mp[1024], fs[64], src[512]; char *dash = strstr(line, " - "); if (!dash) continue;
        if (sscanf(line, "%*s %*s %*s %*s %1023s", mp) != 1 || sscanf(dash + 3, "%63s %511s", fs, src) != 2) continue;
        int net = drv_netfs(fs);
        if (!net && (strncmp(src, "/dev/", 5) || !strcmp(fs, "squashfs") || !strncmp(src, "/dev/loop", 9))) continue;
        if (!net && strncmp(mp, "/media/", 7) && strncmp(mp, "/run/media/", 11) && strncmp(mp, "/mnt/", 5) && strcmp(mp, "/mnt")) continue;
        char host[1024]; int o = 0; for (char *s = mp; *s && o < (int)sizeof host - 1; s++) {   /* mountinfo octal escapes (\040 = space) */
            if (s[0] == '\\' && s[1] >= '0' && s[1] <= '3' && s[2] >= '0' && s[2] <= '7' && s[3] >= '0' && s[3] <= '7') { host[o++] = (char)((s[1] - '0') * 64 + (s[2] - '0') * 8 + (s[3] - '0')); s += 3; }
            else host[o++] = *s; } host[o] = 0;
        drv_seed_one(dd, host, seen, sizeof seen);
    }
    { char gv[64]; snprintf(gv, sizeof gv, "/run/user/%u/gvfs", (unsigned)getuid()); struct dirent **de; int n = scandir(gv, &de, NULL, alphasort);
      for (int i = 0; i < n; i++) { const char *nm = de[i]->d_name;
          if (!strncmp(nm, "smb-share:", 10) || !strncmp(nm, "sftp:", 5) || !strncmp(nm, "nfs:", 4) || !strncmp(nm, "ftp:", 4) || !strncmp(nm, "dav", 3) || !strncmp(nm, "afp-volume:", 11)) {
              char host[400]; if ((size_t)snprintf(host, sizeof host, "%s/%s", gv, nm) < sizeof host) drv_seed_one(dd, host, seen, sizeof seen); }
          free(de[i]); }
      if (n >= 0) free(de); }
    fclose(mi); if (lk >= 0) close(lk);
}
static int nt_to_host(const char *nt, char *out, size_t outsz)
{
    char root[1024]; snprintf(root, sizeof root, "%s/c", sysroot);
    const char *p = nt;
    if (!strncmp(p, "\\??\\", 4)) p += 4;
    else if (!strncmp(p, "\\SystemRoot\\", 12)) { char t[1024]; snprintf(t, sizeof t, "windows\\%s", p + 12); if (dxvk_redirect(t, out, outsz)) return 0; return resolve_ci(root, t, out, outsz); }
    else if (!strncasecmp(p, "\\DosDevices\\", 12)) p += 12;
    int L = drv_letter(p);
    if (L >= 0) {
        if (!drv_loaded || (!(drv_mask & 1u << L) && time(NULL) - drv_loaded >= 2)) drv_load();   /* a disk mounted / a link made after start */
        if (!(drv_mask & 1u << L)) { if (outsz) out[0] = 0; return -1; }
        p += 2;
        if (L == 2) { if (dxvk_redirect(p, out, outsz)) return 0; }
        else snprintf(root, sizeof root, "%s", drv_root[L]);
    }
    return resolve_ci(root, p, out, outsz);
}
/* FileDispositionInformation(Ex) DeleteFile=TRUE only marks a file delete-pending: NT deletes it when the last handle to it closes, and a later
   DeleteFile=FALSE cancels it (Chromium base::File::DeleteOnClose(true/false)). Unlinking at once lost the WebView2 setup's extracted MSEDGE.7z,
   which lzma_util marks delete-on-close while unpacking and unmarks on success (setup error 50 "no viable archive", Edge Update 0x80040902).
   Kept per inode across this process's file handles (duplicates hold their own fd); whatever is still pending is deleted at process exit. */
static struct dpend { dev_t dev; ino_t ino; char hp[1100]; } dpend[64]; static int ndpend;
static int dpend_find(int fd, struct stat *st) { if (fd < 0 || fstat(fd, st) || !S_ISREG(st->st_mode)) return -1; for (int k = 0; k < ndpend; k++) if (dpend[k].dev == st->st_dev && dpend[k].ino == st->st_ino) return k; return -1; }
static void dpend_unlink(int k) { struct stat ps; if (!stat(dpend[k].hp, &ps) && ps.st_dev == dpend[k].dev && ps.st_ino == dpend[k].ino) unlink(dpend[k].hp); dpend[k] = dpend[--ndpend]; }
/* h is about to be closed: delete its file if it is delete-pending and no other file handle of this process still has it open */
static void dpend_on_close(struct handle *h) { struct stat st, os; int k; if (!ndpend || h->type != H_FILE || (k = dpend_find(h->fd, &st)) < 0) return;
    for (int j = 1; j < MAXH; j++) if (&htab[j] != h && htab[j].type == H_FILE && htab[j].fd >= 0 && !fstat(htab[j].fd, &os) && os.st_dev == st.st_dev && os.st_ino == st.st_ino) return;
    dpend_unlink(k); }
static void dpend_flush(void) { while (ndpend) dpend_unlink(ndpend - 1); }
/* volume device of a drive:\Device\HarddiskVolume<N>, C:=1 D:=2 .. Z:=24 (A:=25, B:=26) */
static int drv_volno(int L) { return L >= 2 ? L - 1 : 25 + L; }
static int drv_of_volno(int n) { return n >= 1 && n <= 24 ? n + 1 : n == 25 || n == 26 ? n - 25 : -1; }
/* "\Device\HarddiskVolume<N>" + the path after the drive letter of an NT/DOS path (no letter: C:) */
static void nt_device_path(const char *nt, char *out, size_t outsz)
{
    const char *p = nt; if (!strncmp(p, "\\??\\", 4)) p += 4; int L = drv_letter(p); if (L >= 0) p += 2; else L = 2;
    snprintf(out, outsz, "\\Device\\HarddiskVolume%d%s", drv_volno(L), p);
}

/* STATUS for a path that does not resolve: the leaf missing in an existing directory is OBJECT_NAME_NOT_FOUND, a missing directory on the way is OBJECT_PATH_NOT_FOUND */
static NTSTATUS nt_missing_status(const char *nt)
{
    { int L = nt_drive_of(nt); if (L >= 0) { char rt[8] = { '\\', '?', '?', '\\', (char)('A' + L), ':', 0 }, hr[1100]; if (nt_to_host(rt, hr, sizeof hr)) return ST_PATH_NOT_FOUND; } }   /* no such drive */
    char par[1100]; snprintf(par, sizeof par, "%s", nt); char *sl = strrchr(par, '\\'); if (!sl || sl <= par + 2) return ST_NOT_FOUND;
    if (sl > par + 3 && par[0] == '\\' && par[1] == '?' && sl == par + 6 && par[5] == ':') return ST_NOT_FOUND;   /* \??\C:\leaf */
    *sl = 0; char hp[1100]; if (nt_to_host(par, hp, sizeof hp) == 0) return ST_NOT_FOUND; return ST_PATH_NOT_FOUND;
}
static void get_objname(struct objattr *oa, char *out, int sz)
{
    out[0] = 0;
    if (!oa || !oa->name) return;
    u16_to_ascii(oa->name->buf, oa->name->len / 2, out, sz);
}


/* ---------------- mini registry ---------------- */
static const char *NLSKEY = "\\Registry\\Machine\\System\\CurrentControlSet\\Control\\Nls";
static const char *TCPKEY = "\\Registry\\Machine\\System\\CurrentControlSet\\Services\\Tcpip\\Parameters";
/* host network identity shown to Windows: TDI entity queries on \Device\Tcp (iphlpapi/nsi -> GetAdaptersAddresses) report a loopback (index 1)
   and one ethernet adapter (index 2, GUID NETIF_GUID, host's outbound IPv4); Tcpip\Parameters\Interfaces\{GUID}\NameServer = host resolver
   (first IPv4 nameserver in /etc/resolv.conf, NT_DNS overrides) so dnsapi's no-RPC fallback sends real UDP DNS through AFD. */
#define NETIF_GUID "{4E544C59-0000-4000-8000-4E544C590002}"
static u32 net_ip, net_mask, net_dns;   /* network byte order */
static void net_init(void)
{
    static int done; if (done) return; done = 1;
    net_ip = htonl(0x0A00020F); net_mask = htonl(0xFFFFFF00); net_dns = htonl(0x7F000035);
    int fd = socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC, 0);
    if (fd >= 0) { struct sockaddr_in a = { .sin_family = AF_INET, .sin_port = htons(53), .sin_addr.s_addr = htonl(0x01010101) };   /* no packet sent */
        if (!connect(fd, (struct sockaddr *)&a, sizeof a)) { socklen_t l = sizeof a; if (!getsockname(fd, (struct sockaddr *)&a, &l) && a.sin_addr.s_addr) net_ip = a.sin_addr.s_addr; } close(fd); }
    const char *e = getenv("NT_DNS"); struct in_addr ia;
    if (e && inet_pton(AF_INET, e, &ia) == 1) net_dns = ia.s_addr;
    else { FILE *f = fopen("/etc/resolv.conf", "r"); if (f) { char l[256], ip[64]; while (fgets(l, sizeof l, f)) if (sscanf(l, " nameserver %63s", ip) == 1 && inet_pton(AF_INET, ip, &ia) == 1) { net_dns = ia.s_addr; break; } fclose(f); } }
}
/* Peer NT processes: other ntlayer instances on the same sysroot (comm "ntlayer", argv[1] == sysroot). argv[2] is the image
   (root: Win32 path as typed, children: \??\C:\... from spawn_child). The Battle.net agent resolves each local HTTP client's
   pid to an image path (toolhelp snapshot / OpenProcess + ProcessImageFileNameWin32) and answers 401 when that fails. */
static int peer_proc_image(int pid, char *img, size_t isz, int *ppid)
{
    /* same executable as ours (comm is useless: every instance is exec'd as /proc/self/exe, so comm reads "exe") */
    char p[64], b[2048]; FILE *f; static char me[PATH_MAX]; static ssize_t ml = -1;
    if (ml < 0) { ml = readlink("/proc/self/exe", me, sizeof me - 1); if (ml < 0) ml = 0; me[ml] = 0; }
    { char ex[PATH_MAX]; snprintf(p, sizeof p, "/proc/%d/exe", pid); ssize_t l = readlink(p, ex, sizeof ex - 1); if (l <= 0 || !ml) return 0; ex[l] = 0;
      const char *d = " (deleted)"; size_t dl = strlen(d); if ((size_t)l > dl && !strcmp(ex + l - dl, d)) ex[l - dl] = 0;   /* binary replaced while running */
      char mm[PATH_MAX]; snprintf(mm, sizeof mm, "%s", me); size_t m2 = strlen(mm); if (m2 > dl && !strcmp(mm + m2 - dl, d)) mm[m2 - dl] = 0;
      if (strcmp(ex, mm)) {   /* the direct build (ntlayer-direct) runs beside the static one: same directory, both named ntlayer* */
          char *ds = strrchr(ex, '/'), *dm = strrchr(mm, '/');
          if (!ds || !dm || ds - ex != dm - mm || strncmp(ex, mm, (size_t)(ds - ex)) || strncmp(ds + 1, "ntlayer", 7) || strncmp(dm + 1, "ntlayer", 7)) return 0; } }
    snprintf(p, sizeof p, "/proc/%d/cmdline", pid); int fd = open(p, O_RDONLY | O_CLOEXEC); if (fd < 0) return 0;
    ssize_t n = read(fd, b, sizeof b - 1); close(fd); if (n <= 0) return 0; b[n] = 0;
    char *a1 = b + strlen(b) + 1; if (a1 >= b + n) return 0; char *a2 = a1 + strlen(a1) + 1; if (a2 >= b + n) return 0;
    char r1[PATH_MAX], r2[PATH_MAX]; if (!realpath(a1, r1) || !realpath(sysroot, r2) || strcmp(r1, r2)) return 0;
    if (!strncmp(a2, "\\??\\", 4)) a2 += 4;
    if (img) snprintf(img, isz, "%s", a2);
    if (ppid) { *ppid = 0; snprintf(p, sizeof p, "/proc/%d/stat", pid); f = fopen(p, "re"); if (f) { if (fgets(b, sizeof b, f)) { char *q = strrchr(b, ')'); if (q) sscanf(q + 2, "%*c %d", ppid); } fclose(f); } }
    return 1;
}
/* Fill pids[] with peer ntlayer processes other than self. */
static int peer_procs(int *pids, int max)
{
    int n = 0; DIR *d = opendir("/proc"); if (!d) return 0; struct dirent *de;
    while ((de = readdir(d)) && n < max) { int pid = atoi(de->d_name); if (pid <= 0 || pid == getpid()) continue; if (peer_proc_image(pid, NULL, 0, NULL)) pids[n++] = pid; }
    closedir(d); return n;
}
/* Host IPv4 TCP connection table (/proc/net/tcp) as TDI rows: MIB_TCPROW (20 bytes), + dwOwningPid (24, MIB_TCPROW_OWNER_PID) or
   + pid, create time, module info (160, MIB_TCPROW_OWNER_MODULE). The owner pid is NTID(tgid) of the Linux process holding the socket inode,
   found by scanning /proc/<pid>/fd; ntlayer processes report the same NT pid GetCurrentProcessId returns there (the Battle.net agent
   matches the "pid" header of each local HTTP client against GetExtendedTcpTable(TCP_TABLE_OWNER_PID_ALL) and answers 401 on mismatch). */
static u8 *tdi_tcp_rows(u32 rsz, u32 *nrows)
{
    *nrows = 0; FILE *f = fopen("/proc/net/tcp", "re"); if (!f) return NULL;
    u32 cap = 0, n = 0; u8 *rows = NULL; unsigned long *ino = NULL; char l[512];
    static const u8 stmap[12] = { 0, 5, 3, 4, 6, 7, 11, 1, 8, 10, 2, 9 };   /* Linux TCP_* -> MIB_TCP_STATE_* */
    if (!fgets(l, sizeof l, f)) { fclose(f); return NULL; }
    while (fgets(l, sizeof l, f)) {
        unsigned la, lp, ra, rp, st; unsigned long in = 0;
        if (sscanf(l, " %*u: %x:%x %x:%x %x %*x:%*x %*x:%*x %*x %*u %*u %lu", &la, &lp, &ra, &rp, &st, &in) != 6) continue;
        if (n == cap) { cap = cap ? cap * 2 : 64; rows = realloc(rows, (size_t)cap * rsz); ino = realloc(ino, cap * sizeof *ino); }
        u32 *w = (u32 *)(rows + (size_t)n * rsz); memset(w, 0, rsz);
        w[0] = st < 12 ? stmap[st] : 1; w[1] = la; w[2] = htons((u16)lp); w[3] = ra; w[4] = htons((u16)rp);
        ino[n++] = in;
    }
    fclose(f);
    if (rsz >= 24 && n) {
        DIR *pd = opendir("/proc"); struct dirent *de;
        while (pd && (de = readdir(pd))) {
            if (de->d_name[0] < '1' || de->d_name[0] > '9') continue;
            char p[300], t[64]; snprintf(p, sizeof p, "/proc/%s/fd", de->d_name); DIR *fd = opendir(p); if (!fd) continue;
            struct dirent *fe; unsigned long si;
            while ((fe = readdir(fd))) {
                snprintf(p, sizeof p, "/proc/%s/fd/%s", de->d_name, fe->d_name); ssize_t k = readlink(p, t, sizeof t - 1); if (k <= 0) continue; t[k] = 0;
                if (sscanf(t, "socket:[%lu]", &si) != 1 || !si) continue;
                for (u32 i = 0; i < n; i++) if (ino[i] == si) ((u32 *)(rows + (size_t)i * rsz))[5] = (u32)NTID(atoi(de->d_name));
            }
            closedir(fd);
        }
        if (pd) closedir(pd);
    }
    free(ino); *nrows = n; return rows;
}
/* IOCTL_TCP_QUERY_INFORMATION_EX: in = TDIObjectID { TDIEntityID {entity, instance}; class; type; id } + context; returns bytes written or -1 */
static int tdi_query(const u8 *in, u32 il, u8 *out, u32 ol, u32 *need)
{
    if (!in || il < 20) return -1;
    u32 ent = *(u32 *)in, inst = *(u32 *)(in + 4), cls = *(u32 *)(in + 8), id = *(u32 *)(in + 16);
    if (cls == 0x200 && ent == 0x400 && inst == 0 && (id == 0x101 || id == 0x102 || id == 0x110)) {   /* CO_TL_ENTITY connection table: MIB_TCPROW / _OWNER_PID / _OWNER_MODULE */
        /* One snapshot (full 160-byte rows) serves all queries for 300 ms: iphlpapi counts the rows with one query, allocates, then fetches with
           another (and tdilib re-probes on BUFFER_OVERFLOW); a live /proc/net/tcp that grows in between used to overrun its buffer. */
        static u8 *snap; static u32 snr; static u64 sms; struct timespec ts; clock_gettime(CLOCK_MONOTONIC, &ts);
        u64 now = (u64)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
        if (!snap || now - sms > 300) { free(snap); snap = tdi_tcp_rows(160, &snr); sms = now; }
        u32 rsz = id == 0x101 ? 20 : id == 0x102 ? 24 : 160, tot = snr * rsz, c = 0;
        for (u32 i = 0; i < snr && out && c + rsz <= ol; i++, c += rsz) memcpy(out + c, snap + (size_t)i * 160, rsz);
        *need = tot; return (int)c;
    }
    u8 b[256]; u32 n = 0; memset(b, 0, sizeof b); net_init();
    if (cls == 0x100 && id == 0 && ent == 0) {   /* GENERIC ENTITY_LIST_ID: IF_ENTITY 0,1 + CL_NL_ENTITY 0,1 (iphlpapi pairs the Nth interface with the Nth IP entity) + CO_TL_ENTITY 0 */
        u32 l[] = { 0x200, 0, 0x200, 1, 0x301, 0, 0x301, 1, 0x400, 0 }; memcpy(b, l, n = sizeof l);
    } else if (cls == 0x100 && id == 1) {        /* ENTITY_TYPE_ID: IF_MIB / CL_NL_IP / CO_TL_TCP; no AT (ARP) entities */
        if (ent == 0x200 && inst < 2) *(u32 *)b = 0x202; else if (ent == 0x301 && inst < 2) *(u32 *)b = 0x303; else if (ent == 0x400 && inst == 0) *(u32 *)b = 0x401; else return -1; n = 4;
    } else if (cls == 0x200 && ent == 0x200 && id == 1 && inst < 2) {   /* IF_MIB_STATS_ID -> IFEntry */
        u32 *w = (u32 *)b; const char *d = inst ? "ntlayer host network " NETIF_GUID : "MS TCP Loopback interface";
        w[0] = inst + 1; w[1] = inst ? 6 : 24; w[2] = inst ? 1500 : 65520; w[3] = inst ? 1000000000 : 10000000;
        if (inst) { w[4] = 6; static const u8 mac[6] = { 0x02, 0x4e, 0x54, 0x4c, 0x00, 0x02 }; memcpy(b + 20, mac, 6); }
        w[7] = 1; w[8] = 5;   /* admin up, MIB_IF_OPER_STATUS_OPERATIONAL */
        w[22] = (u32)strlen(d); memcpy(b + 92, d, w[22]); n = 92 + w[22];
    } else if (cls == 0x200 && ent == 0x301 && id == 1 && inst < 2) {   /* IP_MIB_STATS_ID -> IPSNMPInfo */
        u32 *w = (u32 *)b; w[0] = 2; w[1] = 128; w[20] = 2; w[21] = 2; w[22] = 0; n = 23 * 4;
    } else if (cls == 0x200 && ent == 0x301 && id == 0x102 && inst < 2) {   /* IP_MIB_ADDRTABLE_ENTRY_ID -> IPAddrEntry[] */
        u32 *w = (u32 *)b;
        w[0] = htonl(0x7F000001); w[1] = 1; w[2] = htonl(0xFF000000); w[3] = 1; w[4] = 65535;
        w[6] = net_ip; w[7] = 2; w[8] = net_mask; w[9] = 1; w[10] = 65535; n = 48;
    }
    *need = n; if (n > ol) n = ol; if (n && out) memcpy(out, b, n); return (int)n;
}
struct regent { const char *key, *name; u32 type; const char *data; };
#define VKEY "\\Registry\\Machine\\System\\CurrentControlSet\\Control\\Video\\{ntlayer-0}"
static const struct regent regtab[] = {
    { "\\Registry\\Machine\\HARDWARE\\DEVICEMAP\\VIDEO", "MaxObjectNumber", 4, "0" },
    { "\\Registry\\Machine\\HARDWARE\\DEVICEMAP\\VIDEO", "\\Device\\Video0", 1, VKEY "\\0000" },
    { VKEY "\\0000", "InstalledDisplayDrivers", 7, "framebuf" },
    { VKEY "\\0000", "Device Description", 1, "LiberNT NT Layer Display" },
    { VKEY "\\0000", "VgaCompatible", 4, "0" },
    { VKEY "\\Video", "Service", 1, "ntlayervid" },
    { "\\Registry\\Machine\\SYSTEM\\CurrentControlSet\\Control\\Keyboard Layouts\\00000409", "Layout File", 1, "kbdus.dll" },
    { "\\Registry\\Machine\\SYSTEM\\CurrentControlSet\\Control\\Keyboard Layouts\\00000409", "Layout Text", 1, "US" },
    /* The machine environment (not Wow6432Node-redirected, so 32-bit code also sees AMD64). .NET's
       Environment.GetEnvironmentVariable(x, EnvironmentVariableTarget.Machine) reads only this key; the prefix's hive has just
       ComSpec/Path/PATHEXT/TEMP/TMP/windir, and Teams' Squirrel Update.exe (Telemetry.CpuArchitecture..cctor) dereferences the
       null PROCESSOR_ARCHITECTURE. Values match SystemProcessorInformation (AMD64, level 6, revision 0x0a01). */
#define SMENV "\\Registry\\Machine\\SYSTEM\\CurrentControlSet\\Control\\Session Manager\\Environment"
    { SMENV, "OS", 1, "Windows_NT" },
    { SMENV, "PROCESSOR_ARCHITECTURE", 1, "AMD64" },
    { SMENV, "PROCESSOR_IDENTIFIER", 1, "Intel64 Family 6 Model 10 Stepping 1, GenuineIntel" },
    { SMENV, "PROCESSOR_LEVEL", 1, "6" },
    { SMENV, "PROCESSOR_REVISION", 1, "0a01" },
    { SMENV, "USERNAME", 1, "SYSTEM" },
    { SMENV, "DriverData", 1, "C:\\Windows\\System32\\Drivers\\DriverData" },
    { NULL, NULL, 0, NULL }
};
static NTSTATUS ntk_load_gdi(u8 *info);

struct modrec { u64 base, size; char name[64]; int app; u64 dev, ino; };
static struct modrec mods[512]; static int nmods;
/* app: an image from outside the Windows directory (the game's own code), as opposed to the LiberNT system DLLs and drivers */
static void mod_note(u64 base, u64 size, const char *path) { if (nmods < 512) { mods[nmods].base = base; mods[nmods].size = size; snprintf(mods[nmods].name, 64, "%s", basename_of(path));
    mods[nmods].app = !strcasestr(path, "\\windows\\") && !strcasestr(path, "/windows/") && strcasecmp(mods[nmods].name, "ntdll.dll") && strcasecmp(mods[nmods].name, "ntdll32.dll") && !strcasestr(path, ".sys"); nmods++; } }
static int mod_is_app(u64 a) { for (int i = 0; i < nmods; i++) if (a >= mods[i].base && a < mods[i].base + mods[i].size) return mods[i].app; return 0; }
static const char *mod_for(u64 a, u64 *off) { for (int i = 0; i < nmods; i++) if (a >= mods[i].base && a < mods[i].base + mods[i].size) { *off = a - mods[i].base; return mods[i].name; } *off = a; return "?"; }
/* Job objects: only member tracking + JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE are modelled. The job's handles all close when the creating process exits,
   so that is when kill-on-close members are killed (never on NtClose: a same-process duplicate may still be open). Members are only killed while they
   are still our own (unreaped) children, so a recycled pid is never hit. This is a safety net for a parent that dies abnormally; children whose
   IPC channel breaks normally exit on their own. */
struct job { u32 flags; int n; pid_t pids[64]; };
static struct job *jobs[32];
static int pid_is_our_child(pid_t pid)
{
    char p[64], b[512]; snprintf(p, sizeof p, "/proc/%d/stat", (int)pid); int fd = open(p, O_RDONLY | O_CLOEXEC); if (fd < 0) return 0;
    ssize_t n = read(fd, b, sizeof b - 1); close(fd); if (n <= 0) return 0; b[n] = 0; char *e = strrchr(b, ')'); if (!e) return 0;
    char st = 0; int pp = 0; if (sscanf(e + 1, " %c %d", &st, &pp) != 2) return 0; return pp == getpid() && st != 'Z';
}
static void job_kill(struct job *j) { for (int k = 0; k < j->n; k++) if (j->pids[k] > 0 && pid_is_our_child(j->pids[k])) kill(j->pids[k], SIGKILL); j->n = 0; }
static void jobs_on_exit(void) { for (int k = 0; k < 32; k++) if (jobs[k] && (jobs[k]->flags & 0x2000)) job_kill(jobs[k]); }
static void sigalrm_handler(int sig, siginfo_t *si, void *ctx)
{
    sud_selector = ALLOW;
    greg_t *r = ((ucontext_t *)ctx)->uc_mcontext.gregs; u64 off; const char *m = mod_for(r[REG_RIP], &off);
    ntk_fb_dump();
    fprintf(stderr, "[WATCHDOG] rip=%#llx (%s+%#llx) rsp=%#llx\n", (unsigned long long)r[REG_RIP], m, (unsigned long long)off, (unsigned long long)r[REG_RSP]);
    u64 *sp = (u64 *)r[REG_RSP];
    for (int i = 0; i < 48; i++) { if (!mem_readable(&sp[i], 8)) break; m = mod_for(sp[i], &off); if (strcmp(m, "?")) fprintf(stderr, "   [rsp+%#x] %s+%#llx\n", i * 8, m, (unsigned long long)off); }
    jobs_on_exit(); _exit(124);
}
/* ---------------- process state ---------------- */
static __thread u8 *teb;   /* the current thread's TEB64 */
/* Session: set while this thread runs a dead process's win32k exit callouts (ntk_reap_dead_processes). A failure in there (an unhandled
   exception, a bug check) goes back to the reaper instead of ending this process: cleaning up after another process must not kill the
   presenter. ntk_reap_abort is entered by returning from the NtRaiseException handler with rip pointing at it, never from inside a handler. */
static __thread sigjmp_buf *ntk_reap_jb;
static __attribute__((noreturn, used)) void ntk_reap_abort(void) { sud_selector = ALLOW; siglongjmp(*ntk_reap_jb, 1); }
/* NT_EXITTRACE in a WoW64 process: the 32-bit context saved by wow64cpu at the syscall (TEB64 TlsSlots[1] + 4) and every
   dword on the 32-bit stack that points into a PEB32 Ldr module, named module+offset. Diagnostic only. */
static void exit_bt32(void)
{
    if (!teb || !*(u64 *)(teb + 0x1488)) return;
    u8 *cx = (u8 *)(*(u64 *)(teb + 0x1488) + 4); u32 eip = *(u32 *)(cx + 0xb8), esp = *(u32 *)(cx + 0xc4), ebp = *(u32 *)(cx + 0xb4);
    u32 peb32 = *(u32 *)(teb + 0x2000 + 0x30), mb[96], ms[96]; char mn[96][40]; int nm = 0;
    if (peb32 && mem_readable((void *)(u64)peb32, 0x10)) { u32 ldr = *(u32 *)(u64)(peb32 + 0xc), head = ldr + 0xc;
        for (u32 e = *(u32 *)(u64)head; e && e != head && nm < 96; e = *(u32 *)(u64)e) { mb[nm] = *(u32 *)(u64)(e + 0x18); ms[nm] = *(u32 *)(u64)(e + 0x20); unsigned short l = *(unsigned short *)(u64)(e + 0x2c); u32 b = *(u32 *)(u64)(e + 0x30); int k; for (k = 0; k < l / 2 && k < 39; k++) mn[nm][k] = (char)((unsigned short *)(u64)b)[k]; mn[nm][k] = 0; nm++; } }
    fprintf(stderr, "[exit32] eip=%#x esp=%#x ebp=%#x\n", eip, esp, ebp);
    for (u32 a = esp; a < esp + 0x2000 && mem_readable((void *)(u64)a, 4); a += 4) { u32 v = *(u32 *)(u64)a;
        for (int m = 0; m < nm; m++) if (v >= mb[m] + 0x1000 && v < mb[m] + ms[m]) { fprintf(stderr, "[exit32] [%#x] %#x %s+%#x\n", a, v, mn[m], v - mb[m]); break; } }    if (getenv("NT_EXITRAW")) for (u32 a = esp; a < esp + 0x800 && mem_readable((void *)(u64)a, 32); a += 32) fprintf(stderr, "[exitraw] %#x: %08x %08x %08x %08x %08x %08x %08x %08x\n", a, ((u32 *)(u64)a)[0], ((u32 *)(u64)a)[1], ((u32 *)(u64)a)[2], ((u32 *)(u64)a)[3], ((u32 *)(u64)a)[4], ((u32 *)(u64)a)[5], ((u32 *)(u64)a)[6], ((u32 *)(u64)a)[7]);
}
static u8 *peb, *kusd;
static u8 *shadow_peb32;   /* native child of a 32-bit parent (NtCreateProcessEx): low page the parent's kernel32 uses as the child "PEB" (ProcessParameters at +0x10) */
static u8 *peb32; static int wow64;   /* WoW64: 32-bit PEB (below 2GB) when the exe is PE32 i386 */
/* The Windows build we report (KUSD NtBuildNumber, PEB/PEB32 OSBuildNumber, HKLM ...\Windows NT\CurrentVersion): Windows 10 22H2.
   It was 0x4000 (16384), which current software rejects: Wow.exe's loader shows "requires the Windows 10 May 2019 Update (build 18362)".
   NT_OSBUILD=<n> overrides it (e.g. 22631 or 26100 to look like Windows 11). */
static u32 os_build(void) { static u32 b; if (!b) { const char *e = getenv("NT_OSBUILD"); b = e && atoi(e) > 0 ? (u32)atoi(e) : 19045; } return b; }
static u8 *wow_cpu_of(u8 *tb) { return wow64 && tb ? *(u8 **)(tb + 0x1488) : NULL; }   /* TlsSlots[WOW64_TLS_CPURESERVED]: u16 Flags, u16 Machine, WOW64_CONTEXT */
static struct pe ntdll_pe, exe_pe;
static u8 *ntdll32_img;   /* SysWOW64\ntdll.dll, premapped below 2GB and handed to the 64-bit ntdll via LdrSystemDllInitBlock.ntdll_handle */
static void *wow_low(u64 sz)   /* zeroed RW memory below 2GB (TEB/TEB32, PEB32, 32-bit stacks, anything 32-bit code dereferences) */
{
    void *m = low_mmap(sz, 0x80000000ull, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
    if (m == MAP_FAILED) { fprintf(stderr, "[wow64] no low memory for %#lx bytes\n", (unsigned long)sz); _exit(1); }
    resv_add((u64)m, (sz + 0xfff) & ~0xfffull); return m;
}
/* GDT TLS entry 12 (selector 0x63) based at this thread's TEB32: the 32-bit fs. Every thread needs its own (clone copies the parent's). */
static void wow_set_fs32(u8 *teb32)
{
    /* the 64-bit set_thread_area entry point is ENOSYS on this kernel; the ia32 one (int 0x80, nr 243) works from 64-bit code but takes a 32-bit pointer,
       so the user_desc goes in the unused tail of the TEB32 page */
    struct ud { u32 entry, base, limit; u32 seg32 : 1, contents : 2, ro : 1, pages : 1, notpresent : 1, useable : 1, lm : 1; } *d = (struct ud *)(teb32 + 0x1fe0);
    struct ud v = { 12, (u32)(u64)teb32, 0x1fff, 1, 0, 0, 0, 0, 1, 0 }; *d = v;
    long r; __asm__ volatile("int $0x80" : "=a"(r) : "a"(243L), "b"((u64)d) : "memory", "cc");
    if (r || d->entry != 12) fprintf(stderr, "[wow64] set_thread_area(ia32) failed: %ld (entry %u)\n", r, d->entry);
}
/* Fill the TEB32 that sits at teb+0x2000 and link it with the TEB64 (the kernel's MmCreateTeb does this for WoW64 processes). */
static void wow_init_teb32(u8 *tb, u8 *stk_lo, u8 *stk_hi, u32 pid, u32 tid)
{
    u8 *t = tb + 0x2000;
    *(u32 *)(t + 0x0) = 0xffffffff; *(u32 *)(t + 0x4) = (u32)(u64)stk_hi; *(u32 *)(t + 0x8) = (u32)(u64)stk_lo;
    *(u32 *)(t + 0x10) = 30 << 8; *(u32 *)(t + 0x18) = (u32)(u64)t; *(u32 *)(t + 0x20) = pid; *(u32 *)(t + 0x24) = tid;
    *(u32 *)(t + 0x30) = (u32)(u64)peb32; *(u32 *)(t + 0x6b4) = pid; *(u32 *)(t + 0x6b8) = tid;
    *(u16 *)(t + 0xbf8) = 0; *(u16 *)(t + 0xbfa) = 522; *(u32 *)(t + 0xbfc) = (u32)(u64)(t + 0xc00);
    *(u32 *)(t + 0xe0c) = (u32)(u64)stk_lo; *(u32 *)(t + 0xf70) = (u32)(u64)tb; *(int *)(t + 0xfdc) = -0x2000;
    *(u64 *)(tb + 0x0) = (u64)t; *(u32 *)(tb + 0x180c) = 0x2000;
}
/* WOW64_CPURESERVED + WOW64_CONTEXT just below the 64-bit stack top (PspCreateWow64CpuArea); returns the area, *top64 lowered below it */
static u8 *wow_init_cpu(u8 *tb, u64 *top64, u32 eip, u32 eax, u32 ebx, u32 esp)
{
    u8 *a = (u8 *)((*top64 - 0x2d0) & ~0xfull); memset(a, 0, 0x2d0); *top64 = (u64)a;
    *(u16 *)(a + 0) = 1; *(u16 *)(a + 2) = 0x14c;
    u8 *c = a + 4;
    *(u32 *)c = 0x1003f; *(u32 *)(c + 0x1c) = 0x27f; *(u32 *)(c + 0x24) = 0xffff;
    *(u16 *)(c + 0xcc) = 0x27f; *(u32 *)(c + 0xcc + 0x18) = 0x1f80;
    *(u32 *)(c + 0x8c) = 0x2b; *(u32 *)(c + 0x90) = 0x63; *(u32 *)(c + 0x94) = 0x2b; *(u32 *)(c + 0x98) = 0x2b; *(u32 *)(c + 0xc8) = 0x2b; *(u32 *)(c + 0xbc) = 0x23;
    *(u32 *)(c + 0xc0) = 0x202; *(u32 *)(c + 0xb8) = eip; *(u32 *)(c + 0xb0) = eax; *(u32 *)(c + 0xa4) = ebx; *(u32 *)(c + 0xc4) = esp;
    *(u64 *)(tb + 0x1488) = (u64)a; return a;
}
static u8 *ntdll_img;
static int heap_hint;

static u64 filetime_now(void)
{
    struct timespec ts; clock_gettime(CLOCK_REALTIME, &ts);
    return ((u64)ts.tv_sec + 11644473600ull) * 10000000ull + ts.tv_nsec / 100;
}


static void fill_image_info(int fd, u8 *buf)
{
    u8 hdr[0x400]; pread(fd, hdr, sizeof hdr, 0); u8 *nt = hdr + *(u32 *)(hdr + 0x3c); u8 *opt = nt + 24;
    memset(buf, 0, 0x40);
    if (*(u16 *)opt == 0x10b) { *(u64 *)buf = *(u32 *)(opt + 28) + *(u32 *)(opt + 16); *(u64 *)(buf + 0x10) = *(u32 *)(opt + 72); *(u64 *)(buf + 0x18) = *(u32 *)(opt + 76); }
    else { *(u64 *)buf = *(u64 *)(opt + 24) + *(u32 *)(opt + 16); *(u64 *)(buf + 0x10) = *(u64 *)(opt + 72); *(u64 *)(buf + 0x18) = *(u64 *)(opt + 80); }
    *(u32 *)(buf + 0x20) = *(u16 *)(opt + 68); *(u16 *)(buf + 0x24) = *(u16 *)(opt + 50); *(u16 *)(buf + 0x26) = *(u16 *)(opt + 48);
    *(u16 *)(buf + 0x2c) = *(u16 *)(nt + 22); *(u16 *)(buf + 0x2e) = *(u16 *)(opt + 70); *(u16 *)(buf + 0x30) = *(u16 *)(nt + 4);
    buf[0x32] = 1; struct stat st; fstat(fd, &st); *(u32 *)(buf + 0x38) = st.st_size;
}
static int ntk_share_window_open(void); static void ntk_share_window_close(int opened);   /* below ntk.inc */
static int ctl_fd_parent_wait(struct handle *h, i64p tmo)
{
    if (h->exited) return 1;
    struct pollfd p = { h->ctl, POLLIN, 0 };
    int ms = -1; if (tmo && *tmo < 0) ms = (int)((u64)(-*tmo) / 10000); else if (tmo) ms = 0;
    int w = ms ? ntk_share_window_open() : 0; int r = poll(&p, 1, ms); ntk_share_window_close(w); if (r <= 0) return 0;
    u32 st = 0; ssize_t n = read(h->ctl, &st, 4); h->exit_status = n == 4 ? st : 0xC0000005; h->exited = 1;
    int wst = 0; pid_t wr = waitpid(h->pid, &wst, WNOHANG);
    if (getenv("NT_PROCLOG")) fprintf(stderr, "[proc %d] child %d ended: status %#x, reaped=%d wait=%#x%s\n", (int)getpid(), (int)h->pid, h->exit_status, (int)wr, wst, n == 4 ? "" : " (ctl closed with no status)");
    return 1;
}
static int *ev_sig(struct handle *h) { return h->base ? (int *)(h->base + 4) : h->sigp ? h->sigp : &h->signaled; }
#include "nsobj.inc"
/* the same for a semaphore */
static void sem_share(struct handle *h)
{
    if (!h->ss || h->fd >= 0) return;
    int mfd = (int)syscall(SYS_memfd_create, "ntsema", 1); struct sstate *b = mfd >= 0 && !ftruncate(mfd, 4096) ? mmap(0, 4096, PROT_READ | PROT_WRITE, MAP_SHARED, mfd, 0) : MAP_FAILED;
    if (b == MAP_FAILED) { if (mfd >= 0) close(mfd); return; }
    struct sstate *old = h->ss; *b = *old;
    H_EACH(k, 1) if (htab[k].type == H_SEMA && htab[k].ss == old) { htab[k].ss = b; if (&htab[k] != h && htab[k].fd < 0) htab[k].fd = dup(mfd); }
    h->fd = mfd;
}
/* move a mutant's state into a memfd page before it is duplicated into another process; every local handle sharing the state follows */
static void mut_share(struct handle *h)
{
    if (!h->ms || h->fd >= 0) return;
    int mfd = (int)syscall(SYS_memfd_create, "ntmutant", 1); struct mstate *b = mfd >= 0 && !ftruncate(mfd, 4096) ? mmap(0, 4096, PROT_READ | PROT_WRITE, MAP_SHARED, mfd, 0) : MAP_FAILED;
    if (b == MAP_FAILED) { if (mfd >= 0) close(mfd); return; }
    struct mstate *old = h->ms; *b = *old;
    H_EACH(k, 1) if (htab[k].type == H_MUTANT && htab[k].ms == old) { htab[k].ms = b; if (&htab[k] != h && htab[k].fd < 0) htab[k].fd = dup(mfd); }
    h->fd = mfd;
}
/* the same for an unnamed event: every local alias (same sigp) follows. An event win32k holds a kernel object for (base, no fd) cannot move. */
static void ev_share(struct handle *h)
{
    if (h->base || h->fd >= 0) return;
    int mfd = (int)syscall(SYS_memfd_create, "ntevent", 1); u8 *b = mfd >= 0 && !ftruncate(mfd, 4096) ? mmap(0, 4096, PROT_READ | PROT_WRITE, MAP_SHARED, mfd, 0) : MAP_FAILED;
    if (b == MAP_FAILED) { if (mfd >= 0) close(mfd); return; }
    *(int *)(b + 4) = *ev_sig(h); int *sp = h->sigp;
    H_EACH(k, 1) if (&htab[k] != h && htab[k].type == H_EVENT && sp && htab[k].sigp == sp) { htab[k].base = b; htab[k].fd = dup(mfd); }
    h->base = b; h->fd = mfd;
}
static int sync_type(int t) { return t == H_EVENT || t == H_SEMA || t == H_MUTANT; }
static void sync_share(struct handle *h) { if (h->type == H_EVENT) ev_share(h); else if (h->type == H_SEMA) sem_share(h); else if (h->type == H_MUTANT) mut_share(h); }
static int spawn_inherit_all;   /* the CreateProcess in progress asked for handle inheritance (bInheritHandles) */
static const char *self_exe = "/proc/self/exe";
#define SHARE_GET 0          /* send me entry idx and its fd */
#define SHARE_CLOSE_COPIED 1 /* close entry idx, I hold a copy */
#define SHARE_CLOSE 2        /* close entry idx, no copy was made */
static int share_request(int pid, int idx, int op, struct handle *rep, int *repfd); static void share_server_start(void);   /* below ntk.inc */

struct inj_msg { int idx, type; u64 secsize; int secanon; u32 attrs; int inherit; int async; u32 gacc; int gaccv, nodacl; u64 nsid; char path[256]; };
/* Section handles track their granted access and whether the section was created with an empty DACL. Windows checks a duplicate that asks for more
   than the source handle holds against the object's DACL; with an empty DACL (Chromium's base::WritableSharedMemoryRegion/ReadOnlySharedMemoryRegion)
   only the owner's implicit READ_CONTROL|WRITE_DAC survive, so DuplicateHandle(ro, FILE_MAP_WRITE) fails with ACCESS_DENIED -- Chromium's
   CheckPlatformHandlePermissionsCorrespondToMode() IMMEDIATE_CRASHes every CEF subprocess when that dup succeeds. */
static u32 sec_map_generic(u32 a)
{
    if (a & 0x10000000) a |= 0xF001F;                  /* GENERIC_ALL -> SECTION_ALL_ACCESS */
    if (a & 0x80000000) a |= 0x20000 | 1 | 4;          /* GENERIC_READ -> READ_CONTROL|SECTION_QUERY|SECTION_MAP_READ */
    if (a & 0x40000000) a |= 0x20000 | 2;              /* GENERIC_WRITE -> SECTION_MAP_WRITE */
    if (a & 0x20000000) a |= 0x20000 | 8;              /* GENERIC_EXECUTE -> SECTION_MAP_EXECUTE */
    return a & 0x01FFFFFF;
}
/* File handles report what they were opened for in ObjectBasicInformation.GrantedAccess. Chromium's Mojo reads it before it sends a file
   handle to another process and CHECKs when a handle it opened read-only looks writable (WebView2's component unpacker died on FILE_ALL_ACCESS). */
static u32 file_map_generic(u32 a)
{
    if (a & 0x12000000) a |= 0x1F01FF;                 /* GENERIC_ALL, MAXIMUM_ALLOWED -> FILE_ALL_ACCESS (nothing is enforced) */
    if (a & 0x80000000) a |= 0x120089;                 /* GENERIC_READ -> FILE_GENERIC_READ */
    if (a & 0x40000000) a |= 0x120116;                 /* GENERIC_WRITE -> FILE_GENERIC_WRITE */
    if (a & 0x20000000) a |= 0x1200A0;                 /* GENERIC_EXECUTE -> FILE_GENERIC_EXECUTE */
    return a & 0x01FFFFFF;
}
/* the access a duplicate holds: the source's for DUPLICATE_SAME_ACCESS, else what was asked for */
static void dup_gacc(const struct handle *src, struct handle *dst, u32 want, u32 opts)
{
    if ((opts & 2) || (want & 0x02000000)) return;     /* DUPLICATE_SAME_ACCESS / MAXIMUM_ALLOWED: keep the source's */
    if (src->type == H_SECTION) { dst->gacc = sec_map_generic(want); dst->gaccv = 1; }
    else if ((src->type == H_FILE || src->type == H_DIR) && src->gaccv) { dst->gacc = file_map_generic(want); dst->gaccv = 1; }
}
static int sd_empty_dacl(const u8 *sd)   /* SE_DACL_PRESENT with a non-NULL DACL of zero ACEs (WoW64 hands us the 64-bit absolute form) */
{
    if (!sd) return 0; u16 ctl = *(const u16 *)(sd + 2); if (!(ctl & 4)) return 0;
    const u8 *acl = (ctl & 0x8000) ? (*(const u32 *)(sd + 16) ? sd + *(const u32 *)(sd + 16) : NULL) : *(const u8 * const *)(sd + 0x20);
    return acl && *(const u16 *)(acl + 4) == 0;
}
static void drain_injected(void)
{
    for (;;) {
        struct inj_msg m; char cb[CMSG_SPACE(sizeof(int))]; struct iovec iv = { &m, sizeof m };
        struct msghdr mh = { 0 }; mh.msg_iov = &iv; mh.msg_iovlen = 1; mh.msg_control = cb; mh.msg_controllen = sizeof cb;
        ssize_t n = recvmsg(fdsock_in, &mh, MSG_DONTWAIT); if (n != (ssize_t)sizeof m) return;
        struct cmsghdr *c = CMSG_FIRSTHDR(&mh); int fd = -1; if (c && c->cmsg_type == SCM_RIGHTS) memcpy(&fd, CMSG_DATA(c), sizeof fd);
        if (m.idx < INJ_BASE || m.idx >= MAXH - 2) { if (fd >= 0) close(fd); continue; }
        /* built off to the side and published with the type stored last: inj_drainer installs concurrently with guest threads' h_get */
        struct handle e; memset(&e, 0, sizeof e); e.type = H_RESV; e.fd = fd; e.secsize = m.secsize; e.secanon = m.secanon;
        e.attrs = m.attrs; e.inherit = m.inherit; e.async = m.async; e.gacc = m.gacc; e.gaccv = m.gaccv; e.nodacl = m.nodacl; snprintf(e.path, sizeof e.path, "%s", m.path);
        /* events: signal state lives in a shared memfd page (ev_sig reads base+4); semaphores/mutants: shared page, else a local object starting from the sent state */
        if (m.type == H_EVENT && fd >= 0) { void *b = mmap(0, 4096, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0); if (b != MAP_FAILED) e.base = b; }
        if (m.type == H_MUTANT) e.signaled = (int)m.secsize;
        if (m.type == H_SEMA) { void *b = fd >= 0 ? mmap(0, 4096, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0) : MAP_FAILED; if (b != MAP_FAILED) e.ss = b; else if ((e.ss = calloc(1, sizeof *e.ss))) { e.ss->count = (int)m.secsize; e.ss->max = (int)m.attrs; } }
        if (m.type == H_MUTANT) { void *b = fd >= 0 ? mmap(0, 4096, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0) : MAP_FAILED; e.ms = b != MAP_FAILED ? b : calloc(1, sizeof(struct mstate)); }
        for (int t = __atomic_load_n(&inj_top, __ATOMIC_RELAXED); t <= (int)m.idx && !__atomic_compare_exchange_n(&inj_top, &t, (int)m.idx + 1, 0, __ATOMIC_RELEASE, __ATOMIC_RELAXED); ) ;
        e.nsid = m.nsid; ns_hold(&e);
        __atomic_add_fetch(&h_gen[m.idx], 1, __ATOMIC_RELEASE); htab[m.idx] = e; __atomic_store_n(&htab[m.idx].type, m.type, __ATOMIC_RELEASE);
    }
}
/* Child side: drain the parent's injections as they arrive. h_get only drained when the guest looked up an injected index, so a child that
   was not looking (a CEF renderer busy elsewhere) let ~300 datagrams (212 KB sndbuf) pile up, and the parent's blocking sendmsg in
   inject_handle then wedged its NtDuplicateObject caller for good: Battle.net's browser IO thread, i.e. the whole client froze on the
   loading spinner after Play. A host thread (all signals blocked) polls the socket and installs entries as soon as they land. */
static void *inj_drainer(void *a)
{
    (void)a; sigset_t all; sigfillset(&all); pthread_sigmask(SIG_BLOCK, &all, NULL);
    for (;;) { struct pollfd pf = { fdsock_in, POLLIN, 0 }; int r = poll(&pf, 1, -1);
        if (r < 0) { if (errno == EINTR) continue; return NULL; }
        if (pf.revents & POLLIN) { drain_injected(); continue; }
        if (pf.revents & (POLLHUP | POLLERR | POLLNVAL)) return NULL; }
}
static void inj_drainer_start(void)
{
    if (fdsock_in < 0 || getenv("NT_NO_INJDRAIN")) return;
    /* the stack must also hold the static TLS block (~72 KB here): 64 KB made pthread_create fail with EINVAL */
    pthread_t th; pthread_attr_t at; pthread_attr_init(&at); pthread_attr_setstacksize(&at, 256 << 10);
    int pr = pthread_create(&th, &at, inj_drainer, NULL); if (!pr) pthread_detach(th);
    else fprintf(stderr, "[inj] drainer thread: pthread_create %d; injected handles drain lazily\n", pr);
    pthread_attr_destroy(&at);
}
static int inj_next = INJ_BASE, inj_wrapped;
/* duplicate a section/file handle into a running child: pick the index here, ship the fd + metadata over the side socket; the child installs it on first lookup */
static int inject_handle(struct handle *proc, struct handle *src)
{
    /* handles from NtOpenProcess (or pulled from another process) carry no side socket: use the one of our spawn handle for that pid */
    if (proc->fdsock <= 0) H_EACH(k, 1) if (htab[k].type == H_PROCESS && htab[k].pid == proc->pid && htab[k].fdsock > 0) { proc = &htab[k]; break; }
    if (proc->fdsock <= 0 || proc->pid <= 0) return 0;
    /* Indices are reused: the child's htab sits at the same address, so read its slot and take one that is H_NONE there, marking it H_RESV
       (the child drains on lookups of H_RESV slots and never allocates in this range itself) so a second injection cannot pick it before
       the message is drained. */
    static int inj_lock; while (__atomic_exchange_n(&inj_lock, 1, __ATOMIC_ACQUIRE)) syscall(SYS_sched_yield);
    int idx = 0;
    for (int n = 0; n < MAXH - 3 - INJ_BASE; n++) { int k = inj_next; if (++inj_next >= MAXH - 3) { inj_next = INJ_BASE; inj_wrapped = 1; }
        int t = -1; struct iovec l = { &t, sizeof t }, r = { &htab[k].type, sizeof t };
        if (process_vm_readv(proc->pid, &l, 1, &r, 1, 0) != (ssize_t)sizeof t) { if (!inj_wrapped) idx = k; break; }
        if (t != H_NONE) continue;
        int rv = H_RESV; struct iovec l2 = { &rv, sizeof rv }, r2 = { &htab[k].type, sizeof rv }; process_vm_writev(proc->pid, &l2, 1, &r2, 1, 0);
        idx = k; break; }
    __atomic_store_n(&inj_lock, 0, __ATOMIC_RELEASE);
    if (!idx) return 0;
    struct inj_msg m = { 0 }; m.idx = idx; m.type = src->type; m.secsize = src->secsize; m.secanon = src->secanon; m.attrs = src->attrs; m.inherit = 0; m.async = src->async; m.gacc = src->gacc; m.gaccv = src->gaccv; m.nodacl = src->nodacl; m.nsid = src->nsid;
    snprintf(m.path, sizeof m.path, "%s", src->path);
    h_share(src);
    if (src->type == H_SEMA || src->type == H_MUTANT) { struct handle *o = src->type == H_MUTANT && src->base ? &htab[(long)src->base - 1] : src; m.secsize = (u64)(u32)(src->type == H_SEMA ? (src->ss ? src->ss->count : 0) : o->signaled); m.path[0] = 0; }
    char cb[CMSG_SPACE(sizeof(int))] = { 0 }; struct iovec iv = { &m, sizeof m };
    struct msghdr mh = { 0 }; mh.msg_iov = &iv; mh.msg_iovlen = 1;
    if (src->fd >= 0) { mh.msg_control = cb; mh.msg_controllen = sizeof cb;
        struct cmsghdr *c = CMSG_FIRSTHDR(&mh); c->cmsg_level = SOL_SOCKET; c->cmsg_type = SCM_RIGHTS; c->cmsg_len = CMSG_LEN(sizeof(int)); memcpy(CMSG_DATA(c), &src->fd, sizeof(int)); }
    /* never block for good: a child that cannot drain (stopped, wedged) must not take the duplicating thread down with it */
    ssize_t sr; for (int w = 0; (sr = sendmsg(proc->fdsock, &mh, MSG_DONTWAIT)) < 0 && (errno == EAGAIN || errno == EINTR) && w < 50; w++) { struct pollfd pf = { proc->fdsock, POLLOUT, 0 }; poll(&pf, 1, 100); }
    if (sr < 0) { if (errno == EAGAIN) fprintf(stderr, "[inj] pid %d not draining its injected handles: NtDuplicateObject into it fails\n", proc->pid); int none = H_NONE; struct iovec l2 = { &none, sizeof none }, r2 = { &htab[idx].type, sizeof none }; process_vm_writev(proc->pid, &l2, 1, &r2, 1, 0); return 0; }
    return m.idx;
}
static int last_fdsock = -1;
struct hello_msg { u64 peb, teb, params; u32 pid, tid; u64 peb32; };
/* libcef.dll (any case) in host directory d, or in an immediate subdirectory named after the exe (stem = exe name without .exe):
   Battle.net\Battle.net.exe loads Battle.net\Battle.net.<build>\libcef.dll. Any other subdirectory does not count: WoW ships
   _forever_\Utils\LIBCEF.DLL, and Wow.exe rejects the appended switches ("CommandLine Parse Error: -in-process-gpu"). */
static int cef_dir_has_libcef(const char *d, const char *stem)
{
    DIR *D = opendir(d); if (!D) return 0; struct dirent *e; int found = 0; char sub[1400]; size_t sl = strlen(stem);
    while (!found && (e = readdir(D))) { if (e->d_name[0] == '.') continue;
        if (!strcasecmp(e->d_name, "libcef.dll")) found = 1;
        else if ((e->d_type == DT_DIR || e->d_type == DT_UNKNOWN) && sl && !strncasecmp(e->d_name, stem, sl)) { snprintf(sub, sizeof sub, "%s/%s", d, e->d_name); DIR *S = opendir(sub); struct dirent *f;
            if (S) { while ((f = readdir(S))) if (!strcasecmp(f->d_name, "libcef.dll")) { found = 1; break; } closedir(S); } } }
    closedir(D); return found;
}

/* icudtl.dat (any case) in host directory d: every Chromium build (CEF, Electron, Edge and its WebView2 runtime) ships it next to its
   exe. Only the auto-DXVK decision uses it; the CEF switches above stay keyed on libcef.dll. */
static int chromium_dir(const char *d)
{
    DIR *D = opendir(d); if (!D) return 0; struct dirent *e; int found = 0;
    while (!found && (e = readdir(D))) found = !strcasecmp(e->d_name, "icudtl.dat");
    closedir(D); return found;
}

#include "vkd_select.inc"
static int kp_fd = -1;   /* the shared session arena's memfd (ntk.inc), kept across spawn */
static int spawn_child(const char *img, const u8 *params_in, u32 plen, const u8 *envp, u32 envsz, struct hello_msg *hello, int *ctl_out, pid_t *pid_out, const int *stdfd)
{
    /* Inherited stdio: the parent's StandardInput/Output/Error handles (files, ttys, anonymous pipes) become the child's fds 0/1/2 and the
       child's copy of the parameter block is rewritten to its own stdio handles 4/8/0xc. */
    u8 pbuf[0x7000]; const u8 *params = params_in; int sfd[3] = { -1, -1, -1 };
    if (params_in && plen >= 0x38 && plen <= sizeof pbuf) { memcpy(pbuf, params_in, plen); params = pbuf;
        if (stdfd) for (int i = 0; i < 3; i++) if (stdfd[i] >= 0) { sfd[i] = stdfd[i]; *(u64 *)(pbuf + 0x20 + 8 * i) = (u64)(4 + 4 * i); }
        /* Normalized (absolute) string pointers refer to the parent's address space: turn them into block offsets for the child to rebase;
           strings outside the block cannot be carried over and are dropped. */
        if (plen >= 0xf0 && (*(u32 *)(pbuf + 8) & 1)) { static const u16 us[] = { 0x38, 0x50, 0x60, 0x70, 0xb0, 0xc0, 0xd0, 0xe0 };
            for (unsigned i = 0; i < sizeof us / sizeof us[0]; i++) { u64 *bp = (u64 *)(pbuf + us[i] + 8); u64 b = *bp;
                if (!b) continue; if (b >= (u64)params_in && b < (u64)params_in + plen) *bp = b - (u64)params_in; else { *bp = 0; *(u32 *)(pbuf + us[i]) = 0; } }
            *(u32 *)(pbuf + 8) &= ~1u; } }
    int sp[2]; if (socketpair(AF_UNIX, SOCK_STREAM, 0, sp)) return -1;
    int fp[2]; if (socketpair(AF_UNIX, SOCK_DGRAM | SOCK_CLOEXEC, 0, fp)) return -1;
    if (spawn_inherit_all) H_EACH(i, 4) if (i < INJ_BASE && sync_type(htab[i].type) && htab[i].inherit) sync_share(&htab[i]);
    H_EACH(i, 4) if (i < INJ_BASE && htab[i].type == H_FILE && htab[i].inherit) { h_share(&htab[i]); if (spawn_inherit_all) htab[i].given = 1; }   /* a pipe instance given to a child outlives this handle: see NtClose */
    const char *vwhy = NULL; const char *bin = vkd_pick(img, self_exe, &vwhy);   /* which build runs this program (NT_DIRECT) */
    pid_t pid = fork();
    if (pid == 0) {
        /* fds 100/101 become the ctl and fd-passing sockets: move inherited handle fds (and the two sockets) out of those slots first */
        H_EACH(i, 4) if ((htab[i].type == H_FILE || htab[i].type == H_SECTION || sync_type(htab[i].type)) && htab[i].inherit && htab[i].fd > 2 && (htab[i].fd == 100 || htab[i].fd == 101)) htab[i].fd = fcntl(htab[i].fd, F_DUPFD, 200);
        { int cs = fcntl(sp[1], F_DUPFD, 200), cf = fcntl(fp[1], F_DUPFD, 200); int tmp[3]; for (int i = 0; i < 3; i++) tmp[i] = sfd[i] >= 0 ? fcntl(sfd[i], F_DUPFD, 200) : -1;
          for (int i = 0; i < 3; i++) if (tmp[i] >= 0) dup2(tmp[i], i); dup2(cs, 100); dup2(cf, 101);
          for (int i = 0; i < 3; i++) if (tmp[i] >= 0) close(tmp[i]); close(cs); close(cf); }
        { static char lst[32768]; int ln = 0; lst[0] = 0; static int kf[1024]; int nk = 0; kf[nk++] = 100; kf[nk++] = 101; if (kp_fd > 2) kf[nk++] = kp_fd; { const char *fe = getenv("NT_SESSION_FBFD"); if (fe && atoi(fe) > 2) kf[nk++] = atoi(fe); }
          /* an inheritable real handle to ourselves has no host fd: send our pid in the size field, the child makes a handle to its parent */
          if (spawn_inherit_all) H_EACH(i, 4) if (i < INJ_BASE && htab[i].type == H_PROCESS && htab[i].inherit && htab[i].pid == getppid() && ln < (int)sizeof lst - 128)
              ln += snprintf(lst + ln, sizeof lst - ln, "%d:-1:%d:%d:0:0:0:0:0,", i, H_PROCESS, (int)getppid());
          /* files and sections first, so that many sync objects cannot crowd them out */
          for (int pass = 0; pass < 2; pass++) H_EACH(i, 4) {
              if (!(pass ? spawn_inherit_all && i < INJ_BASE && sync_type(htab[i].type) : htab[i].type == H_FILE || htab[i].type == H_SECTION)) continue;
              if (!htab[i].inherit || htab[i].fd <= 2 || htab[i].fd == 100 || htab[i].fd == 101 || ln >= (int)sizeof lst - 128 || nk >= 1024) continue;
              ln += snprintf(lst + ln, sizeof lst - ln, "%d:%d:%d:%lu:%d:%u:%d:%u:%lu,", i, htab[i].fd, htab[i].type, (unsigned long)htab[i].secsize, htab[i].secanon, htab[i].attrs, (htab[i].async ? 1 : 0) | (!strncasecmp(htab[i].path, "\\Device\\NamedPipe", 16) ? 2 : 0) | (htab[i].gaccv ? 4 : 0) | (htab[i].nodacl ? 8 : 0), htab[i].gacc, (unsigned long)(pass ? htab[i].nsid : 0));
              if (pass) fcntl(htab[i].fd, F_SETFD, 0);
              kf[nk++] = htab[i].fd; }
          /* Close every other fd (NT handles are not inherited unless marked so). Only fds < 100 used to be closed, so each child kept copies of the
             parent's fds >= 102 -- including the server end of its own IPC pipe (a socketpair created before the fork). The child's read of its pipe
             then never saw EOF when the parent exited, and the child was left orphaned (it also kept other children's pipes alive). */
          for (int a = 1; a < nk; a++) for (int b = a; b > 0 && kf[b - 1] > kf[b]; b--) { int t = kf[b]; kf[b] = kf[b - 1]; kf[b - 1] = t; }
          { unsigned lo = 3; for (int a = 0; a < nk; a++) { if ((unsigned)kf[a] > lo) syscall(SYS_close_range, lo, (unsigned)kf[a] - 1, 0); if ((unsigned)kf[a] + 1 > lo) lo = (unsigned)kf[a] + 1; } syscall(SYS_close_range, lo, ~0u, 0); }
          if (ln) setenv("NT_INHERIT", lst, 1); }
        setenv("NT_CTL_FD", "100", 1); setenv("NT_CHILD", "1", 1);
        vkd_pass_why(vwhy);
        execl(bin, "ntlayer", sysroot, img, (char *)NULL);
        if (bin != self_exe) { if (vkd_listed(img)) vkd_pass_why("execution failed"); execl(self_exe, "ntlayer", sysroot, img, (char *)NULL); }
        _exit(127);
    }
    close(sp[1]); close(fp[1]); last_fdsock = fp[0];
    u32 hd[3] = { (u32)strlen(img) + 1, plen, envsz };
    if (write(sp[0], hd, sizeof hd) < 0) return -1; write(sp[0], img, hd[0]);
    if (plen) write(sp[0], params, plen); if (envsz && envp) write(sp[0], envp, envsz);
    if (read(sp[0], hello, sizeof *hello) != sizeof *hello) { waitpid(pid, NULL, 0); close(sp[0]); return -1; }
    *ctl_out = sp[0]; *pid_out = pid; return 0;
}

static int child_mode;
struct sring { const char *name; u32 st; u64 a0, a1, a2, a3; int tid; }; static struct sring sring[128]; static unsigned sring_n;   /* NT_EXITTRACE: the last syscalls, printed when the process exits */
static int ctl_fd = -1;


typedef int32_t i32;
/* VMA lookups use the PROCMAP_QUERY ioctl on /proc/self/maps (Linux 6.11+): one O(log n) query instead of having the kernel format the whole maps file,
   which with Firefox's thousands of mappings cost a few ms per NtAllocateVirtualMemory/NtProtectVirtualMemory and was most of the main thread's CPU.
   Falls back to parsing the text when the ioctl is unavailable. The fd is reopened after fork (it would describe the parent's mm). */
struct pmq { u64 size, query_flags, query_addr, vma_start, vma_end, vma_flags, vma_page_size, vma_offset, inode; u32 dev_major, dev_minor, vma_name_size, build_id_size; u64 vma_name_addr, build_id_addr; };
#define PMQ_IOCTL _IOWR('f', 17, struct pmq)
static int pmq_fd = -1, pmq_bad, pmq_atfork_done;
static void pmq_atfork_child(void) { if (pmq_fd >= 0) close(pmq_fd); pmq_fd = -1; }   /* the fd would describe the parent's mm (all forks here go through glibc fork()) */
/* 1: found (vma in *st..*en, *fl = PROCMAP_QUERY_VMA_* bits), 0: no vma at/after a (next=1) or covering a (next=0), -1: ioctl unsupported */
static int pmq_find(u64 a, int next, u64 *st, u64 *en, u64 *fl)
{
    if (pmq_bad) return -1;
    if (pmq_fd < 0) { if (!pmq_atfork_done) { pmq_atfork_done = 1; pthread_atfork(NULL, NULL, pmq_atfork_child); }
        pmq_fd = open("/proc/self/maps", O_RDONLY | O_CLOEXEC); if (pmq_fd < 0) { pmq_bad = 1; return -1; } }
    struct pmq q; memset(&q, 0, sizeof q); q.size = sizeof q; q.query_flags = next ? 0x10 : 0; q.query_addr = a;
    if (ioctl(pmq_fd, PMQ_IOCTL, &q) < 0) { if (errno == ENOENT) return 0; pmq_bad = 1; return -1; }
    *st = q.vma_start; *en = q.vma_end; *fl = q.vma_flags; return 1;
}
static char *pmq_perm(u64 fl, char *p) { p[0] = fl & 1 ? 'r' : '-'; p[1] = fl & 2 ? 'w' : '-'; p[2] = fl & 4 ? 'x' : '-'; p[3] = fl & 8 ? 's' : 'p'; p[4] = 0; return p; }
static int range_state(u64 lo, u64 hi)
{
    u64 covered = 0;
    { u64 a = lo, st, en, fl; int r = 0; while (a < hi && (r = pmq_find(a, 1, &st, &en, &fl)) == 1 && st < hi) { u64 x = st > a ? st : a, y = en < hi ? en : hi; if (x < y) covered += y - x; a = en; }
      if (r >= 0) return covered == 0 ? 0 : covered == hi - lo ? 1 : 2; covered = 0; }
    FILE *f = fopen("/proc/self/maps", "r"); char ln[512];
    if (!f) return 0;
    while (fgets(ln, sizeof ln, f)) { u64 st, en; if (sscanf(ln, "%lx-%lx", &st, &en) != 2) continue; u64 a = st > lo ? st : lo, b = en < hi ? en : hi; if (a < b) covered += b - a; }
    fclose(f); return covered == 0 ? 0 : covered == hi - lo ? 1 : 2;
}
 typedef int64_t i64;
/* the protection a page really has (from the host mapping), as a PAGE_* value; 0 if unmapped. NtProtectVirtualMemory's OldProtect must be
   accurate: hook engines (Firefox's mozglue interceptor) restore the value they got back, and a fixed PAGE_READWRITE made patched code pages non-executable */
static u32 host_page_prot(u64 page)
{
    { u64 st, en, fl; int q = pmq_find(page, 0, &st, &en, &fl);
      if (q == 0) return 0;
      if (q == 1) return !(fl & 1) ? 1 : (fl & 4) ? ((fl & 2) ? 0x40 : 0x20) : ((fl & 2) ? 4 : 2); }
    FILE *f = fopen("/proc/self/maps", "r"); char ln[512]; u32 r = 0;
    if (!f) return 0;
    while (fgets(ln, sizeof ln, f)) { u64 st, en; char pm[8]; if (sscanf(ln, "%lx-%lx %7s", &st, &en, pm) != 3) continue;
        if (page >= st && page < en) { r = pm[0] != 'r' ? 1 : pm[2] == 'x' ? (pm[1] == 'w' ? 0x40 : 0x20) : (pm[1] == 'w' ? 4 : 2); break; } }
    fclose(f); return r;
}
/* Stack overflow. A Windows stack is a reservation whose guard page walks down as the stack grows; when it reaches the bottom pages
   MM raises STATUS_STACK_OVERFLOW (0xC00000FD) and the last page stays uncommitted. Here stacks are mapped readable/writable up front
   and nothing ever stopped a runaway recursion: it ran off DeallocationStack into whatever mapping lies below (a Wow_loader worker
   recursed 17 MB through neighbouring heap and died with an AV far from home). Emulate the end state per thread stack: the bottom
   page is PROT_NONE for good (AV, as on Windows), the STKZ_SOFT bytes above it are a one-shot zone whose first touch raises
   STATUS_STACK_OVERFLOW with that room left for the handlers. NT_NOSTKGUARD=1 turns it off. */
#define STKZ_HARD 0x1000ull
#define STKZ_SOFT 0x4000ull
struct stkz { u64 ds; int armed; };
static struct stkz stkzs[2048]; static int nstkz;
static void stkz_arm(u64 ds, u64 sb)
{
    static int off = -1; if (off < 0) off = getenv("NT_NOSTKGUARD") != NULL;
    if (off || !ds || (ds & 0xfff) || sb <= ds || sb - ds < 0x40000) return;
    int i; for (i = 0; i < nstkz && stkzs[i].ds != ds; i++);
    if (i == nstkz) { if (nstkz >= 2048) return; nstkz++; }
    stkzs[i].ds = ds; stkzs[i].armed = 1;
    mprotect((void *)ds, STKZ_HARD + STKZ_SOFT, PROT_NONE);
    if (getenv("NT_STKLOG")) fprintf(stderr, "[stk] armed overflow zone ds=%#llx sb=%#llx\n", (unsigned long long)ds, (unsigned long long)sb);
}
/* an explicit MEM_COMMIT over a zone means the reservation is not a stack after all (a stack's bottom pages are only ever committed by
   the kernel as it grows): give the zone back */
static void stkz_commit(u64 b, u64 e) { for (int i = 0; i < nstkz; ) { u64 ds = stkzs[i].ds; if (b < ds + STKZ_HARD + STKZ_SOFT && e > ds) { mprotect((void *)ds, STKZ_HARD + STKZ_SOFT, PROT_READ | PROT_WRITE); stkzs[i] = stkzs[--nstkz]; } else i++; } }
static void stkz_drop(u64 b, u64 e) { for (int i = 0; i < nstkz; ) if (stkzs[i].ds >= b && stkzs[i].ds < e) stkzs[i] = stkzs[--nstkz]; else i++; }
/* 1: a in an armed overflow zone (now disarmed and accessible again); 2: a in a stack's inaccessible bottom page; 0: neither */
static int stkz_hit(u64 a)
{
    for (int i = 0; i < nstkz; i++) { u64 ds = stkzs[i].ds;
        if (a >= ds && a < ds + STKZ_HARD) return 2;
        if (a >= ds + STKZ_HARD && a < ds + STKZ_HARD + STKZ_SOFT && stkzs[i].armed) { stkzs[i].armed = 0; mprotect((void *)(ds + STKZ_HARD), STKZ_SOFT, PROT_READ | PROT_WRITE); return 1; } }
    return 0;
}
static NTSTATUS vm_op_inner(int op, u64 *pbase, u64 *psize, u32 a1, u32 a2, u32 *old);
static NTSTATUS vm_op(int op, u64 *pbase, u64 *psize, u32 a1, u32 a2, u32 *old)
{
    u64 b0 = *pbase, s0 = *psize; NTSTATUS rs = vm_op_inner(op, pbase, psize, a1, a2, old);
    static int vmlog = -1; if (vmlog < 0) vmlog = getenv("NT_VMLOG") != NULL;
    if (vmlog) fprintf(stderr, "[vm pid=%d] %c in(base=%#lx size=%#lx a=%#x b=%#x) -> st=%#x base=%#lx size=%#lx\n", (int)getpid(), op, b0, s0, a1, a2, (u32)rs, *pbase, *psize);
    return rs;
}
static NTSTATUS vm_op_inner(int op, u64 *pbase, u64 *psize, u32 a1, u32 a2, u32 *old)
{
    if (op == 'A') {
        u32 type = a1, prot = a2; u64 size = (*psize + 0xfff) & ~0xfffull; u64 want = *pbase;
        int lp = (prot & 0xf0) ? (PROT_READ | PROT_WRITE | PROT_EXEC) : (prot & 0x0f) == 1 ? PROT_NONE : (PROT_READ | PROT_WRITE);
        if (type & (0x80000 | 0x1000000)) {   /* MEM_RESET / MEM_RESET_UNDO: committed pages stay committed with their protection, the contents may be dropped
                                                 (PartitionAlloc's DiscardSystemPages falls back to VirtualAlloc(MEM_RESET) and PCHECKs it; it used to fail with
                                                 CONFLICTING_ADDRESSES and every CEF process died in a ud2). Undo: MADV_FREE pages that were not reclaimed keep their data. */
            if (!want || (type & ~(0x80000u | 0x1000000u))) return ST_INVALID_PARAM;
            u64 al = want & ~0xfffull, end = (want + *psize + 0xfff) & ~0xfffull;
#ifdef NT_VKD
            if (vkd_mem_overlaps(al, end)) return (NTSTATUS)0xC0000018;
#endif
            if (type & 0x80000) madvise((void *)al, end - al, MADV_FREE);
            *pbase = al; *psize = end - al; return ST_OK;
        }
        if (type & 0x4000) {   /* MEM_REPLACE_PLACEHOLDER (VirtualAlloc2): the range must be exactly one placeholder, which becomes this allocation in place */
            u64 al = want & ~0xfffull, end = (want + *psize + 0xfff) & ~0xfffull; int pi = -1;
            for (int i = 0; i < nresv; i++) if (resvs[i].base == al) { pi = i; break; }
            if (!want || pi < 0 || !resvs[pi].ph || resvs[pi].size != end - al) return (NTSTATUS)0xC0000018;   /* STATUS_CONFLICTING_ADDRESSES */
            if (mmap((void *)al, end - al, lp, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED, -1, 0) == MAP_FAILED) return ST_NO_MEMORY;
            resvs[pi].ph = 0; *pbase = al; *psize = end - al; return ST_OK;
        }
        if (want) {
            u64 al = want & ~0xfffull; u64 end = (want + *psize + 0xfff) & ~0xfffull;
#ifdef NT_VKD
            if (vkd_mem_overlaps(al, end)) return (NTSTATUS)0xC0000018;   /* a host library's mapping: neither commit over it nor reserve it */
#endif
            int stt = range_state(al, end);
            if ((type & 0x2000 /*MEM_RESERVE*/) && stt != 0) return (NTSTATUS)0xC0000018;   /* reserving (also reserve+commit) over memory that is already reserved: STATUS_CONFLICTING_ADDRESSES (allocators such as LLVM's retry elsewhere) */
            if ((type & 0x1000) && stt == 1) { if (nstkz) stkz_commit(al, end); mprotect((void *)al, end - al, lp); *pbase = al; *psize = end - al; return ST_OK; }   /* commit of memory that is already mapped (reserve and commit are one mmap here) */
            if (resv_contains(al, end)) { if (type & 0x1000) { mprotect((void *)al, end - al, lp); *pbase = al; *psize = end - al; return ST_OK; } return (NTSTATUS)0xC0000018; }
            if (stt != 0) return (NTSTATUS)0xC0000018;
            void *m = mmap((void *)al, end - al, lp, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED_NOREPLACE, -1, 0); if (m == MAP_FAILED) return (NTSTATUS)0xC0000018;
            resv_add(al, end - al); if (type & 0x40000) resv_set_ph(al, 1);   /* MEM_RESERVE_PLACEHOLDER */
            *pbase = al; *psize = end - al; return ST_OK;
        }
        (void)type;
        u64 lim = vm_limit ? vm_limit : wow64 ? 0x80000000ull : 0;   /* WoW64: 32-bit code (and win32k user-data such as DC_ATTR read by 32-bit gdi32) truncates pointers, so all unplaced allocations stay below 2GB */
        void *m = lim ? low_mmap(size, lim, lp, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0) : mmap64k(size, lp, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
        if (m == MAP_FAILED && !vm_limit && wow64 && (exe_pe.chars & 0x20))   /* large-address-aware 32-bit exe (Windows WoW64 gives it 4GB): no explicit ZeroBits, so spill into 2..4GB once the low 2GB is full */
            m = low_mmap(size, 0xfffe0000ull, lp, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
        if (m == MAP_FAILED) {
            static int nfail; if (nfail++ < 20) { u64 used = 0, lo = 0; FILE *f = fopen("/proc/self/maps", "r"); char ln[512];
                while (f && fgets(ln, sizeof ln, f)) { u64 st, en; if (sscanf(ln, "%lx-%lx", &st, &en) != 2 || st >= 0x100000000ull) continue; if (en > 0x100000000ull) en = 0x100000000ull; used += en - st; if (st < 0x80000000ull) lo += (en > 0x80000000ull ? 0x80000000ull : en) - st; }
                if (f) { rewind(f); int nm = 0; u64 big = 0; while (fgets(ln, sizeof ln, f)) { u64 st, en; if (sscanf(ln, "%lx-%lx", &st, &en) != 2 || st >= 0x80000000ull) continue; nm++; if (en - st >= (8ull << 20)) { big += en - st; fprintf(stderr, "[vm]   %s", ln); } } fprintf(stderr, "[vm]   low2g maps=%d, regions>=8MB total=%luMB\n", nm, (unsigned long)(big >> 20)); }
                if (f) fclose(f);
                fprintf(stderr, "[vm pid=%d] NO_MEMORY size=%#lx limit=%#lx laa=%d wow64=%d low2g-used=%luMB low4g-used=%luMB\n", (int)getpid(), size, lim, !!(exe_pe.chars & 0x20), (int)wow64, (unsigned long)(lo >> 20), (unsigned long)(used >> 20)); }
            return ST_NO_MEMORY; }
        resv_add((u64)m, size); if (type & 0x40000) resv_set_ph((u64)m, 1); *pbase = (u64)m; *psize = size; return ST_OK;   /* 0x40000: MEM_RESERVE_PLACEHOLDER */
    }
    if (op == 'F') {
        /* Windows semantics: the range is [base rounded down, base+size rounded up); size 0 means "the whole region"
           (for MEM_RELEASE base must then be the allocation base). Decommitted pages become inaccessible and read as zero
           when committed again (DONTNEED + PROT_NONE on the private anonymous reservation; the 'A' commit path mprotects them back).
           A bare madvise(DONTNEED) used to leave them readable/writable and silently zero-filled. */
        u64 b = *pbase & ~0xfffull, e = (*pbase + *psize + 0xfff) & ~0xfffull; int ri = -1;
        for (int i = 0; i < nresv; i++) if (b >= resvs[i].base && b < resvs[i].base + resvs[i].size) { ri = i; break; }
#ifdef NT_VKD
        if (vkd_mem_overlaps(b, *psize ? e : b + 0x1000)) return (NTSTATUS)0xC000001A;   /* STATUS_UNABLE_TO_FREE_VM: a host library's mapping */
#endif
        if ((a1 & 0x8000) && (a1 & 3)) {
            /* Placeholders (VirtualAlloc2 / VirtualFree on Windows 10 1803+; Chromium reserves address space so). Neither flag frees address space:
               MEM_PRESERVE_PLACEHOLDER (2) turns [b,e) - part of a placeholder, or an allocation that replaced one - into a placeholder of its own;
               MEM_COALESCE_PLACEHOLDERS (1) merges the adjacent placeholders that make up [b,e) into one. Both used to munmap: the split left a hole
               that thread stacks were later placed in, and the coalesce then unmapped those live stacks (Teams' WebView2 renderer died, "c0000005"). */
            if (!*psize || (a1 & 3) == 3 || (a1 & ~0x8003u)) return ST_INVALID_PARAM;
            if (a1 & 2) {
                if (ri < 0 || e > resvs[ri].base + resvs[ri].size || resvs[ri].view) return (NTSTATUS)0xC0000018;
                if (mmap((void *)b, e - b, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED | MAP_NORESERVE, -1, 0) == MAP_FAILED) return ST_NO_MEMORY;   /* drop the contents, keep the range */
                if (nstkz) stkz_drop(b, e);
                u64 rb = resvs[ri].base, re = rb + resvs[ri].size; int wph = resvs[ri].ph; u32 wown = resvs[ri].owner;
                resv_del(rb);
                if (b > rb) { resv_add(rb, b - rb); resv_set_ph(rb, wph); resv_own(rb, wown); }
                resv_add(b, e - b); resv_set_ph(b, 1);
                if (e < re) { resv_add(e, re - e); resv_set_ph(e, wph); resv_own(e, wown); }
            } else {
                u64 cov = 0; for (int i = 0; i < nresv; i++) if (resvs[i].base >= b && resvs[i].base + resvs[i].size <= e) { if (!resvs[i].ph) return ST_INVALID_PARAM; cov += resvs[i].size; }
                if (cov != e - b) return ST_INVALID_PARAM;   /* [b,e) must be placeholders end to end */
                for (int i = nresv - 1; i >= 0; i--) if (resvs[i].base >= b && resvs[i].base + resvs[i].size <= e) resvs[i] = resvs[--nresv];
                resv_add(b, e - b); resv_set_ph(b, 1);
            }
            *pbase = b; *psize = e - b; return ST_OK;
        }
        if (a1 & 0x8000) {
            if (!*psize) {
                if (ri >= 0 && resvs[ri].base != b) return (NTSTATUS)0xC000009F;   /* STATUS_FREE_VM_NOT_AT_BASE */
                if (ri < 0) { if (range_state(b, b + 0x1000) == 0) return (NTSTATUS)0xC00000A0; e = b; }   /* STATUS_MEMORY_NOT_ALLOCATED; untracked mappings (views, images) are left alone */
                else e = b + resvs[ri].size;
            }
            if (e > b) { munmap((void *)b, e - b); if (b < 0x100000000ull) low_freed(b); if (nstkz) stkz_drop(b, e); }
            if (ri >= 0) {   /* keep the reservation table exact: whole, prefix, suffix or middle release */
                u64 rb = resvs[ri].base, re = rb + resvs[ri].size;
                if (e > re) e = re;
                if (b == rb && e >= re) resv_del(rb);
                else if (b == rb) { resv_del(rb); resv_add(e, re - e); }
                else { resvs[ri].size = b - rb; if (e < re) resv_add(e, re - e); }
            }
        } else if (a1 & 0x4000) {
            if (!*psize) e = ri >= 0 ? resvs[ri].base + resvs[ri].size : b;
            if (ri >= 0 && e > resvs[ri].base + resvs[ri].size) e = resvs[ri].base + resvs[ri].size;
            if (e > b) {
                if (ri >= 0 && range_state(b, e) == 1) { madvise((void *)b, e - b, MADV_DONTNEED); mprotect((void *)b, e - b, PROT_NONE); }   /* private anonymous: zero on next commit, inaccessible until then */
                else madvise((void *)b, e - b, MADV_DONTNEED);   /* not a private allocation (shared view etc.): keep the contents source, just drop pages */
            }
        } else return ST_INVALID_PARAM;
        *pbase = b; *psize = e - b;
        return ST_OK;
    }
    u32 prot = a1; if (old) { u32 hp = host_page_prot(*pbase & ~0xfffull); *old = hp ? hp : 4; }
    /* NtProtectVirtualMemory is applied faithfully (PAGE_READONLY really is read-only, PAGE_EXECUTE_READ really is not writable): JIT compilers such as LLVM
       emit code into a block and then flip the permissions, and a lenient mapping made a later PAGE_READONLY strip the execute bit of live code. */
    int lp = (prot & 0x01) ? PROT_NONE : (prot & 0x02) ? PROT_READ : (prot & 0x04 || prot & 0x08) ? (PROT_READ | PROT_WRITE) : (prot & 0x10) ? (PROT_READ | PROT_EXEC) : (prot & 0x20) ? (PROT_READ | PROT_EXEC) : (prot & 0xc0) ? (PROT_READ | PROT_WRITE | PROT_EXEC) : (PROT_READ | PROT_WRITE);
    u64 a = *pbase & ~0xfffull, e = (*pbase + *psize + 0xfff) & ~0xfffull;
    mprotect((void *)a, e - a, lp);
    /* PAGE_GUARD just below the committed top of a big reservation: a stack from RtlCreateUserStack / kernel32 BaseCreateStack
       (CreateFiber stacks never pass through ut_create). Give it the overflow zone too. */
    if ((prot & 0x100) && !wow64) for (int i = 0; i < nresv; i++) { u64 rb = resvs[i].base, re = rb + resvs[i].size;
        if (a >= rb && e <= re) { if (!resvs[i].view && re - rb >= 0x40000 && a >= rb + 0x10000 && re - e <= 0x400000) stkz_arm(rb, re); break; } }
    return ST_OK;
}

/* ---------------- syscall implementations ---------------- */
struct sc { greg_t *r; u64 a[16]; };
static u64 *stk;

#define A(i) (c->a[i])
/* WoW64: the wow64 thunks (Wine model, wow64_private.h iosb_32to64/put_iosb) pass a 64-bit IO_STATUS_BLOCK that lives in the thunk's stack frame,
   with only Pointer = the caller's IO_STATUS_BLOCK32 filled in, and copy it back when the call returns. An I/O that pends must therefore complete
   into the 32-bit block directly: writing the stale 64-bit one later scribbles 16 bytes over whatever frame now occupies that 64-bit stack slot. */
#define IOSB32_TAG (1ULL << 62)
/* debug: NT_PIPEDUMP=<part of a pipe name> prints what is written to matching pipes (printable bytes, others as '.') */
static void pipe_dump(struct handle *h, const char *dir, const u8 *b, u32 n)
{
    static const char *pd = (const char *)1; if (pd == (const char *)1) pd = getenv("NT_PIPEDUMP");
    if (!pd || !h || !b || !n || !strcasestr(h->path, pd)) return;
    char o[4200]; int k = snprintf(o, sizeof o, "[pipedump %d %s %u] ", (int)getpid(), dir, n);
    for (u32 i = 0; i < n && k < (int)sizeof o - 2; i++) o[k++] = b[i] >= 32 && b[i] < 127 ? b[i] : '.';
    o[k++] = '\n'; write(2, o, k);
}
static u64 iosb_async(u64 iosb)
{
    if (!iosb || !ntdll32_img || iosb < 0x100000000ull) return iosb;
    u64 p = *(u64 *)iosb;
    if (p >= 0x10000 && p < 0x100000000ull && !(p & 3)) return p | IOSB32_TAG;
    return iosb;
}
static int iosb_same(u64 a, u64 b) { return (a & ~IOSB32_TAG) == (b & ~IOSB32_TAG); }
static void put_iosb(u64 iosb, NTSTATUS st, u64 info)
{
    if (iosb & IOSB32_TAG) { u32 *q = (u32 *)(iosb & ~IOSB32_TAG); q[0] = (u32)st; q[1] = (u32)info; return; }
    if (iosb) { *(u64 *)iosb = (u32)st; *(u64 *)(iosb + 8) = info; }
}

/* An overlapped I/O that completes inline still signals its event and posts its IOCP packet before the syscall returns. Under WoW64 the
   thunk copies the 64-bit IOSB back into the caller's OVERLAPPED only after that, so a second thread woken by the packet/event could run
   GetOverlappedResult while OVERLAPPED.Internal still holds STATUS_PENDING -> ERROR_IO_INCOMPLETE (996): Battle.net's tact [aio] then
   failed every large loose-file write ("Failed to write data for loose file ... libcef.dll") and the install died with 5007. Fill the
   32-bit block first, then the 64-bit one (the thunk's copy-back is then a no-op rewrite of the same values). */
static void put_iosb_inline(struct handle *h, u64 iosb, NTSTATUS st, u64 info)
{
    if (h && h->async) { u64 a = iosb_async(iosb); if (a != iosb) put_iosb(a, st, info); }
    put_iosb(iosb, st, info);
}

static void ntk_kick(const void *a);   /* ntk.inc: wake the sleeping waiters watching a signal word */
static void ntk_kick_poller(void);
#include "console.inc"
#include "inputdev.inc"
#include "regcm.inc"      /* registry: LiberNT's cmlib hive engine (third_party/libernt-cmlib) + NekoNT handle/syscall glue */
#include "audiodev.inc"
static int ut_multi(void); static void ut_sleep_bo(i64 *bo, int timed, i64 deadline, i64 cap); static void ntk_watch_reset(void); static void ntk_watch_fd(int fd); static i64 ntk_now100(void);
#include "camdev.inc"     /* cameras: kernel-streaming camera devices over the host's V4L2 capture devices */
/* Anonymous/named pipes (CreatePipe uses \Device\NamedPipe\Win32Pipes.*): host pipe()/socketpair() pairs keyed by name */
struct npipe { char name[256]; int cfd; unsigned seq; int hidx; };
/* PIPE_TYPE_MESSAGE pipes are SOCK_SEQPACKET sockets, so each WriteFile stays one message: on a byte stream two messages written back to
   back came back from one ReadFile merged, and Teams (which reads one JSON message per read from its calling engine) dropped them -- the
   engine's "media initialized" event among them, leaving Settings > Devices empty. A message bigger than the read buffer is read whole
   and handed out in pieces (STATUS_BUFFER_OVERFLOW = ERROR_MORE_DATA until the last), from the handle's mrem. */
static int pipe_ismsg(int fd) { int t = 0; socklen_t l = sizeof t; return fd >= 0 && !getsockopt(fd, SOL_SOCKET, SO_TYPE, &t, &l) && t == SOCK_SEQPACKET; }
static void pmsg_bufs(int fd) { int sz = 4 << 20; setsockopt(fd, SOL_SOCKET, SO_SNDBUF, &sz, sizeof sz); setsockopt(fd, SOL_SOCKET, SO_RCVBUF, &sz, sizeof sz); }
/* one message (or the next piece of one) into buf: bytes, *st = 0 or STATUS_BUFFER_OVERFLOW; 0 = the other end is gone; -1 = errno */
static ssize_t pmsg_read(struct handle *h, int fd, u8 *buf, u32 len, NTSTATUS *st)
{
    *st = 0;
    if (h->mrem) { u32 left = h->mremn - h->mremo, k = left < len ? left : len; memcpy(buf, h->mrem + h->mremo, k); h->mremo += k;
        if (h->mremo < h->mremn) *st = (NTSTATUS)0x80000005; else { free(h->mrem); h->mrem = NULL; h->mremn = h->mremo = 0; } return k; }
    ssize_t m = recv(fd, NULL, 0, MSG_PEEK | MSG_TRUNC);   /* blocks until a message (or EOF): callers poll first */
    if (m < 0) return -1;
    if ((size_t)m <= len) return recv(fd, buf, len, 0);
    u8 *all = malloc((size_t)m); if (!all) return recv(fd, buf, len, 0);
    ssize_t r = recv(fd, all, (size_t)m, 0); if (r <= 0) { free(all); return r; }
    memcpy(buf, all, len); if ((size_t)r > len) { h->mrem = all; h->mremn = (u32)r; h->mremo = len; *st = (NTSTATUS)0x80000005; } else free(all);
    return len;
}
/* one WriteFile = one message; a zero-length one is not sent (a reader could not tell it from the writer closing) */
static ssize_t pmsg_write(int fd, const u8 *buf, u32 len)
{
    if (!len) return 0;
    ssize_t n = send(fd, buf, len, MSG_NOSIGNAL);
    if (n < 0 && errno == EMSGSIZE) { u32 o = 0; while (o < len) { u32 k = len - o > 65536 ? 65536 : len - o; ssize_t r = send(fd, buf + o, k, MSG_NOSIGNAL); if (r < 0) return o ? (ssize_t)o : -1; o += (u32)r; } return len; }   /* past the socket buffer: pieces, boundaries lost */
    return n;
}
#define NPIPE_MAX 512
static unsigned npipe_seq;
static int pipetrace = -1;
#define PTR(...) do { if (pipetrace < 0) pipetrace = getenv("NT_PIPETRACE") != NULL; if (pipetrace) { char _b[400]; int _n = snprintf(_b, sizeof _b, "[pt %d/%ld] ", getpid(), syscall(SYS_gettid)); _n += snprintf(_b + _n, sizeof _b - _n, __VA_ARGS__); write(2, _b, _n); } } while (0)
static struct npipe npipes[NPIPE_MAX];
static NTSTATUS npipe_create(u64 *ph, u32 access, const char *name, int inh, int msg)
{
    int rd = access & (0x80000000u | 0x1 | 0x20000000u | 0x10000000u), wr = access & (0x40000000u | 0x2 | 0x20000000u | 0x10000000u), s, cl;
    int fds[2];
    if (msg) { if (socketpair(AF_UNIX, SOCK_SEQPACKET, 0, fds)) return ST_NO_MEMORY; s = fds[0]; cl = fds[1]; pmsg_bufs(s); pmsg_bufs(cl); }
    else if (rd && wr) { if (socketpair(AF_UNIX, SOCK_STREAM, 0, fds)) return ST_NO_MEMORY; s = fds[0]; cl = fds[1]; }
    else { if (pipe(fds)) return ST_NO_MEMORY; if (wr && !rd) { s = fds[1]; cl = fds[0]; } else { s = fds[0]; cl = fds[1]; } }
    /* servers (e.g. RPC/OLE lrpc) may stack many listening instances of one name that no client ever opens:
       keep at most 8 unopened instances per name, recycling the oldest, so they cannot exhaust the table */
    int slot = -1, same = 0, old = -1;
    for (int i = 0; i < NPIPE_MAX; i++) { if (!npipes[i].name[0]) { if (slot < 0) slot = i; } else if (!strcasecmp(npipes[i].name, name)) { same++; if (old < 0 || npipes[i].seq < npipes[old].seq) old = i; } }
    if (old >= 0 && (same >= 8 || slot < 0)) { close(npipes[old].cfd); npipes[old].name[0] = 0; slot = old; }
    if (slot < 0) { close(s); close(cl); return ST_NO_MEMORY; }
    snprintf(npipes[slot].name, sizeof npipes[slot].name, "%s", name); npipes[slot].cfd = cl; npipes[slot].seq = ++npipe_seq;
    int i = h_alloc(H_FILE); npipes[slot].hidx = i; htab[i].fd = s; htab[i].psrv = 1; htab[i].inherit = inh; snprintf(htab[i].path, sizeof htab[i].path, "%s", name); *ph = I2H(i); return 0;
}
/* Cross-process named pipes. A real named pipe (not CreatePipe's Win32Pipes.*, not OLE's \lrpc\) also gets an abstract AF_UNIX listener
   named after the prefix root + the lowercased pipe name, shared by every instance of that name in the creating process. A client in
   another process that finds no local instance connects to it; FSCTL_PIPE_LISTEN accepts and dup2()s the connection over the instance's
   fd (whose in-process socketpair client end is then dropped). WiX Burn (vc_redist, .NET installers) talks to its elevated/clean-room
   children this way: CreateNamedPipe + PIPE_NOWAIT ConnectNamedPipe loop expecting ERROR_PIPE_LISTENING until the child connects. */
struct xpl { int used, lfd; char name[256]; };
static struct xpl xpls[64];
/* lrpc\msi<pid>: Wine msi's custom-action servers (msiexec -Embedding) call back into the installing process over ncalrpc (remote_GetActionInfo, MsiGetProperty...);
   without a cross-process listener every CA server died with RPC_S_SERVER_UNAVAILABLE (0x6ba) and InstallExecute ended early, "succeeding" with nothing installed (.NET 4.x) */
static int xpl_named(const char *n) { return !strncasecmp(n, "\\Device\\NamedPipe\\", 18) && strncasecmp(n + 18, "Win32Pipes.", 11) && (!strcasestr(n, "\\lrpc\\") || !strncasecmp(n + 18, "lrpc\\msi", 8)) && n[18]; }
static socklen_t xpl_addr(const char *name, struct sockaddr_un *sa)
{
    static char root[PATH_MAX]; if (!root[0] && (!sysroot || !realpath(sysroot, root))) snprintf(root, sizeof root, "%s", sysroot ? sysroot : "/");
    u64 h = 1469598103934665603ull; for (const char *p = root; *p; p++) h = (h ^ (u8)*p) * 1099511628211ull;
    h = (h ^ 0xff) * 1099511628211ull; for (const char *p = name; *p; p++) h = (h ^ (u8)tolower((u8)*p)) * 1099511628211ull;
    memset(sa, 0, sizeof *sa); sa->sun_family = AF_UNIX; int n = snprintf(sa->sun_path + 1, sizeof sa->sun_path - 1, "nekont/pipe/%016llx", (unsigned long long)h);
    return (socklen_t)(offsetof(struct sockaddr_un, sun_path) + 1 + n);
}
/* listener for name: the one this process already has, else bind a new one. 0 = none (another process owns the name, or failure); -1 = in use elsewhere */
static int xpl_get(const char *name, int msg)
{
    int fr = -1; for (int i = 0; i < 64; i++) { if (xpls[i].used && !strcasecmp(xpls[i].name, name)) return i + 1; if (!xpls[i].used && fr < 0) fr = i; }
    if (fr < 0) return 0;
    struct sockaddr_un sa; socklen_t sl = xpl_addr(name, &sa);
    int fd = socket(AF_UNIX, (msg ? SOCK_SEQPACKET : SOCK_STREAM) | SOCK_CLOEXEC | SOCK_NONBLOCK, 0); if (fd < 0) return 0;
    if (bind(fd, (struct sockaddr *)&sa, sl) || listen(fd, 16)) { int e = errno; close(fd); PTR("xpl bind %s: %s\n", name, strerror(e)); return e == EADDRINUSE ? -1 : 0; }
    xpls[fr].used = 1; xpls[fr].lfd = fd; snprintf(xpls[fr].name, sizeof xpls[fr].name, "%s", name); PTR("xpl listen %s fd=%d\n", name, fd); return fr + 1;
}
/* NtClose of an instance: drop the listener once no instance of this process uses it */
static void xpl_release(struct handle *h)
{
    int x = h->xpl; h->xpl = 0; if (x <= 0 || x > 64 || !xpls[x - 1].used) return;
    H_EACH(i, 1) if (&htab[i] != h && htab[i].type == H_FILE && htab[i].xpl == x) return;
    PTR("xpl close %s\n", xpls[x - 1].name); close(xpls[x - 1].lfd); xpls[x - 1].used = 0;
}
static int xpl_slot(int hidx) { for (int i = 0; i < NPIPE_MAX; i++) if (npipes[i].name[0] && npipes[i].hidx == hidx) return i; return -1; }
static void pio_listen_done(struct handle *h);
/* accept a waiting cross-process client onto instance h: 1 if connected */
static int xpl_take(struct handle *h)
{
    if (h->xpl <= 0 || h->xpl > 64 || !xpls[h->xpl - 1].used) return 0;
    int a = accept4(xpls[h->xpl - 1].lfd, NULL, NULL, SOCK_CLOEXEC); if (a < 0) return 0;
    if (pipe_ismsg(a)) pmsg_bufs(a); dup2(a, h->fd); close(a); int k = xpl_slot((int)(h - htab)); if (k >= 0) { close(npipes[k].cfd); npipes[k].name[0] = 0; }
    PTR("xpl accept %s on fd %d\n", h->path, h->fd); return 1;
}
static int npipe_open(const char *name, u64 *ph, int inh)
{
    for (int i = 0; i < NPIPE_MAX; i++) if (npipes[i].name[0] && !strcasecmp(npipes[i].name, name)) { int h = h_alloc(H_FILE); htab[h].inherit = inh; htab[h].fd = npipes[i].cfd; snprintf(htab[h].path, sizeof htab[h].path, "%s", name); npipes[i].name[0] = 0; *ph = I2H(h);
        int sh = npipes[i].hidx; if (sh > 0 && sh < MAXH && htab[sh].type == H_FILE && htab[sh].xpl) pio_listen_done(&htab[sh]); return 1; }
    if (!xpl_named(name)) return 0;
    struct sockaddr_un sa; socklen_t sl = xpl_addr(name, &sa);
    int fd = socket(AF_UNIX, SOCK_STREAM, 0); if (fd < 0) return 0;
    int rc = connect(fd, (struct sockaddr *)&sa, sl);
    if (rc && (errno == ECONNREFUSED || errno == EPROTOTYPE)) {   /* the server's pipe may be message-type: its listener is SOCK_SEQPACKET (abstract names are per socket type) */
        close(fd); fd = socket(AF_UNIX, SOCK_SEQPACKET, 0); if (fd < 0) return 0; pmsg_bufs(fd); rc = connect(fd, (struct sockaddr *)&sa, sl); }
    if (rc) { PTR("xpl connect %s: %s\n", name, strerror(errno)); close(fd); return 0; }
    int h = h_alloc(H_FILE); htab[h].inherit = inh; htab[h].fd = fd; snprintf(htab[h].path, sizeof htab[h].path, "%s", name); *ph = I2H(h);
    PTR("xpl connected %s fd=%d\n", name, fd); return 1;
}
static int ut_multi(void); static void ntk_watch_reset(void); static void ut_sleep_bo(i64 *bo, int timed, i64 deadline, i64 cap); static void pio_poll(void); static i64 ntk_now100(void);
/* another process listens on name: its abstract socket shows in /proc/net/unix as "@nekont/pipe/<hash>" */
static int xpl_remote(const char *name)
{
    for (int i = 0; i < 64; i++) if (xpls[i].used && !strcasecmp(xpls[i].name, name)) return 0;
    struct sockaddr_un sa; socklen_t sl = xpl_addr(name, &sa); char want[120]; int wl = snprintf(want, sizeof want, "@%.*s", (int)(sl - offsetof(struct sockaddr_un, sun_path) - 1), sa.sun_path + 1);
    FILE *f = fopen("/proc/net/unix", "r"); if (!f) return 0; char ln[512]; int found = 0;
    while (!found && fgets(ln, sizeof ln, f)) { char *p = strstr(ln, want); if (p && (p[wl] == '\n' || !p[wl])) found = 1; }
    fclose(f); return found;
}
/* FSCTL_PIPE_WAIT on the \Device\NamedPipe\ root (WaitNamedPipe): FILE_PIPE_WAIT_FOR_BUFFER { i64 Timeout; u32 NameLength; u8 TimeoutSpecified; WCHAR Name[] @14 }.
   OK once an instance can be opened (an unopened local instance, or another process's listener: its backlog holds the connect);
   OBJECT_NAME_NOT_FOUND when no process serves the name (kernelbase -> ERROR_FILE_NOT_FOUND); IO_TIMEOUT when every instance stays busy. */
static NTSTATUS npipe_wait(const u8 *b, u32 len)
{
    if (!b || len < 14) return ST_INVALID_PARAM;
    u32 nl = *(const u32 *)(b + 8); if (14 + nl > len) return ST_INVALID_PARAM;
    char name[300]; int k = snprintf(name, sizeof name, "\\Device\\NamedPipe\\"); for (u32 i = 0; i < nl / 2 && k < (int)sizeof name - 1; i++) name[k++] = (char)((const u16 *)(b + 14))[i]; name[k] = 0;
    i64 to = b[12] ? *(const i64 *)b : -500000; i64 deadline = ntk_now100() + (to < 0 ? -to : 50000000);   /* NMPWAIT_USE_DEFAULT_WAIT: 50 ms; an absolute time (never sent by kernelbase): 5 s */
    for (i64 bo = 0;;) {
        int busy = 0; for (int i = 0; i < NPIPE_MAX; i++) if (npipes[i].name[0] && !strcasecmp(npipes[i].name, name)) return ST_OK;
        if (xpl_named(name) && xpl_remote(name)) return ST_OK;
        H_EACH(i, 1) if (htab[i].type == H_FILE && !strcasecmp(htab[i].path, name)) { busy = 1; break; }
        if (!busy) return (NTSTATUS)0xC0000034;
        if (ntk_now100() >= deadline) return (NTSTATUS)0xC00000B5;
        if (ut_multi()) { ntk_watch_reset(); ut_sleep_bo(&bo, 0, 0, 20000); } else usleep(5000); pio_poll(); }
}
static int pipe_gone(struct handle *h) { char c; return h->fd >= 0 && recv(h->fd, &c, 1, MSG_PEEK | MSG_DONTWAIT) == 0; }
/* FSCTL_PIPE_LISTEN on a cross-process instance */
static int ut_multi(void); static void ntk_watch_reset(void); static void ntk_watch_fd(int fd); static void ut_sleep_bo(i64 *bo, int timed, i64 deadline, i64 cap); static void pio_poll(void); static int pio_cancel(struct handle *h, u64 iosb);
static int pio_queue_accept(struct handle *h, u64 evt, u64 ctx, u64 iosb);
static NTSTATUS xpl_listen(struct handle *h, u64 evt, u64 ctx, u64 iosb)
{
    int hidx = (int)(h - htab);
    if (xpl_slot(hidx) < 0 || xpl_take(h)) return (NTSTATUS)0xC00000B2;      /* a client (local or remote) is already connected */
    if (h->pnowait) return (NTSTATUS)0xC00000B3;                               /* PIPE_NOWAIT: STATUS_PIPE_LISTENING */
    if (h->async) return pio_queue_accept(h, evt, ctx, iosb);
    for (i64 bo = 0;;) { if (xpl_slot(hidx) < 0 || xpl_take(h)) return ST_OK;
        if (ut_multi()) { ntk_watch_reset(); ntk_watch_fd(xpls[h->xpl - 1].lfd); ut_sleep_bo(&bo, 0, 0, 20000); } else usleep(1000); pio_poll(); }
}
/* FSCTL_PIPE_DISCONNECT: drop the client, give the instance a fresh in-process pair so it can listen again */
static void xpl_disconnect(struct handle *h)
{
    int hidx = (int)(h - htab); if (xpl_slot(hidx) >= 0) return;
    int msg = pipe_ismsg(h->fd), fds[2]; if (socketpair(AF_UNIX, msg ? SOCK_SEQPACKET : SOCK_STREAM, 0, fds)) return; if (msg) { pmsg_bufs(fds[0]); pmsg_bufs(fds[1]); }
    pio_cancel(h, 0); dup2(fds[0], h->fd); close(fds[0]);
    int slot = -1; for (int i = 0; i < NPIPE_MAX; i++) if (!npipes[i].name[0]) { slot = i; break; }
    if (slot < 0) { close(fds[1]); return; }
    snprintf(npipes[slot].name, sizeof npipes[slot].name, "%s", h->path); npipes[slot].cfd = fds[1]; npipes[slot].seq = ++npipe_seq; npipes[slot].hidx = hidx;
    PTR("xpl disconnect %s\n", h->path);
}
/* FSCTL_PIPE_PEEK: FILE_PIPE_PEEK_BUFFER { u32 NamedPipeState, ReadDataAvailable, NumberOfMessages, MessageLength; u8 Data[] }.
   PeekNamedPipe is how a parent reads a child's output without blocking: it must report what is queued, or the child fills the pipe and
   both stop. BUFFER_OVERFLOW = more is queued than fitted in Data; PIPE_BROKEN = drained and the writer is gone. */
static NTSTATUS pipe_peek(struct handle *h, u8 *out, u32 len, u64 *info)
{
    if (!out || len < 16) return ST_INFO_LEN;
    memset(out, 0, 16); *(u32 *)out = 3;   /* FILE_PIPE_CONNECTED_STATE */
    if (h->mrem) { u32 left = h->mremn - h->mremo, want = len - 16 < left ? len - 16 : left; memcpy(out + 16, h->mrem + h->mremo, want);   /* rest of a message read in pieces */
        int more = 0; if (h->fd >= 0) ioctl(h->fd, FIONREAD, &more); *(u32 *)(out + 4) = left + (more > 0 ? (u32)more : 0); *(u32 *)(out + 8) = 1; *(u32 *)(out + 12) = left;
        *info = 16 + (u64)want; return want < left ? (NTSTATUS)0x80000005 : ST_OK; }
    int avail = 0; if (h->fd < 0 || ioctl(h->fd, FIONREAD, &avail) || avail < 0) avail = 0;
    if (!avail && h->fd >= 0) { struct pollfd pf = { h->fd, POLLIN, 0 };
        if (poll(&pf, 1, 0) > 0 && (pf.revents & (POLLIN | POLLHUP)) && !ioctl(h->fd, FIONREAD, &avail) && !avail) return (NTSTATUS)0xC000014B; }
    u32 want = len - 16 < (u32)avail ? len - 16 : (u32)avail; ssize_t got = want ? recv(h->fd, out + 16, want, MSG_PEEK | MSG_DONTWAIT) : 0;
    if (got < 0 && errno == ENOTSOCK) { int t[2]; if (!pipe2(t, O_CLOEXEC | O_NONBLOCK)) {   /* a real pipe: tee() copies without consuming */
            ssize_t n = tee(h->fd, t[1], want, SPLICE_F_NONBLOCK); if (n > 0) got = read(t[0], out + 16, (size_t)n); close(t[0]); close(t[1]); } }
    if (got < 0) got = 0;
    *(u32 *)(out + 4) = (u32)avail; *info = 16 + (u64)got;
    if (avail > 0 && pipe_ismsg(h->fd)) { ssize_t m = recv(h->fd, NULL, 0, MSG_PEEK | MSG_TRUNC | MSG_DONTWAIT); if (m > 0) { *(u32 *)(out + 8) = 1; *(u32 *)(out + 12) = (u32)m; if (got > m) got = m, *info = 16 + (u64)got; } }   /* NumberOfMessages, MessageLength */
    return (u32)got < (u32)avail ? (NTSTATUS)0x80000005 : ST_OK;
}
static void pipe_norm(char *n)
{
    static const char *pf[] = { "\\??\\pipe\\", "\\DosDevices\\pipe\\", "\\GLOBAL??\\pipe\\" };
    for (int i = 0; i < 3; i++) { size_t l = strlen(pf[i]); if (!strncasecmp(n, pf[i], l)) { char t[600]; snprintf(t, sizeof t, "\\Device\\NamedPipe\\%s", n + l); snprintf(n, 512, "%s", t); return; } }
}
struct sc;
static void pio_poll(void);
static int ut_multi(void);
static void ut_yield(void);
static void ntk_watch_reset(void);
static void ntk_watch_fd(int fd);
static i64 ntk_now100(void); static void ut_sleep_bo(i64 *bo, int timed, i64 deadline, i64 cap);
static void pio_complete(struct handle *h, u64 evt, u64 ctx, NTSTATUS st, u64 info);
static NTSTATUS afd_create(u64 *ph, const u8 *ea, u32 ealen, u64 iosb);
static NTSTATUS afd_ioctl(struct handle *h, u64 evt, u64 apc, u64 ctx, u64 iosb, u32 code, u8 *in, u32 il, u8 *out, u32 ol);
static int afd_isafd(struct handle *h);
static void afd_cancel(struct handle *h);
static void afd_poll(void);
static int pio_queue(struct handle *h, u64 evt, u64 ctx, u64 iosb, u8 *buf, u32 len); static u64 pio_next_apc;
static int pio_cancel(struct handle *h, u64 iosb);
static NTSTATUS ut_syscall(const char *name, struct sc *c, int *handled);
static u32 ut_tid_of_handle(u64 hv);
static int mut_owner_dead(u64 o); static NTSTATUS mut_release(struct handle *h, u32 *prev);
static void ut_preempt(void);
static int ut_alive;
static __thread u64 user_sb, user_sl;   /* the NT thread's own TEB StackBase/StackLimit (the handler swaps in the altstack) */
static __thread u64 sc_user_rsp, sc_user_rip;   /* guest rsp/rip of the syscall being serviced (KeUserModeCallback runs the callback below it, as NT does) */
/* debug (NT_NANOSTEP=<exe offset of an int3>): single-step the exception dispatch of that int3 with TF, from NT_NANOSTEP_T s after the
   first NtSetEvent(0xb4); one binary record per instruction (rip, 16 GPRs, rflags, tag) to /tmp/wowp/ns.<tid>.<pass>.bin. Nested
   exceptions count depth up, NtContinue counts down; TF is hidden from CONTEXTs and pushf. */
static __thread int ns_depth, ns_fd = -1, ns_len, ns_pend; static __thread u64 ns_steps, ns_rdtsc; static __thread u8 *ns_buf;
static double ns_t0; static int ns_pass; static __thread int ns_sticky, ns_sb4;   /* NT_NANOSTEP_AV: keep tracing across NtContinue until the one after setb4 */
static double ns_now(void) { struct timespec m; clock_gettime(CLOCK_MONOTONIC, &m); return m.tv_sec + m.tv_nsec * 1e-9; }
static void ns_flush(void) { if (ns_fd >= 0 && ns_len) write(ns_fd, ns_buf, ns_len); ns_len = 0; }
static void ns_rec(greg_t *r, u64 tag) {
    if (ns_fd < 0) return; if (ns_len + 152 > (1 << 20)) ns_flush(); u64 *q = (u64 *)(ns_buf + ns_len);
    static const int ix[18] = { REG_RIP, REG_RAX, REG_RCX, REG_RDX, REG_RBX, REG_RSP, REG_RBP, REG_RSI, REG_RDI, REG_R8, REG_R9, REG_R10, REG_R11, REG_R12, REG_R13, REG_R14, REG_R15, REG_EFL };
    for (int k = 0; k < 18; k++) q[k] = (u64)r[ix[k]]; q[18] = tag; ns_len += 152; }
static void ns_stop(const char *why) { ns_flush(); if (ns_fd >= 0) close(ns_fd); ns_fd = -1;
    fprintf(stderr, "[nanostep] stop tid=%ld %s steps=%llu rdtsc=%llu depth=%d mono=%.6f\n", (long)syscall(SYS_gettid), why, (unsigned long long)ns_steps, (unsigned long long)ns_rdtsc, ns_depth, ns_now()); ns_depth = 0; }
static void ns_start(greg_t *r, u32 code) {
    if (!ns_buf) { ns_buf = mmap(NULL, 1 << 20, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0); if (ns_buf == MAP_FAILED) { ns_buf = NULL; return; } }
    char fn[96]; int p = __sync_add_and_fetch(&ns_pass, 1); snprintf(fn, sizeof fn, "/tmp/wowp/ns.%ld.%d.bin", (long)syscall(SYS_gettid), p);
    ns_fd = open(fn, O_WRONLY | O_CREAT | O_TRUNC, 0644); if (ns_fd < 0) return; ns_len = 0; ns_steps = ns_rdtsc = 0; ns_pend = 0; ns_depth = 1 + ns_sticky; ns_sb4 = 0;
    fprintf(stderr, "[nanostep] start %s code=%#x mono=%.6f t0+%.3f\n", fn, code, ns_now(), ns_now() - ns_t0); ns_rec(r, 1 | (u64)code << 32); }
static void ns_step(greg_t *r) {
    static u64 mx; if (!mx) mx = getenv("NT_NANOSTEP_MAX") ? strtoull(getenv("NT_NANOSTEP_MAX"), 0, 0) : 3000000;
    if (ns_pend && mem_readable((void *)r[REG_RSP], 8)) *(u64 *)r[REG_RSP] &= ~0x100ull;   /* the pushf that just ran: hide TF */
    ns_pend = 0; ns_rec(r, 0);
    if (++ns_steps >= mx) { r[REG_EFL] &= ~0x100; ns_stop("cap"); return; }
    u8 *ip = (u8 *)r[REG_RIP]; if (!mem_readable(ip, 4)) return; int o = 0; while (o < 3 && (ip[o] == 0x66 || (ip[o] & 0xf0) == 0x40)) o++;
    if (ip[o] == 0x9c) ns_pend = 1;
    else if (ip[o] == 0x9d || ip[o] == 0xcf) { u64 *sp = (u64 *)r[REG_RSP] + (ip[o] == 0xcf ? 2 : 0);
        if (*sp & 0x100) { fprintf(stderr, "[nanostep] guest sets TF (%s) at %#llx\n", ip[o] == 0x9d ? "popf" : "iret", (unsigned long long)r[REG_RIP]); r[REG_EFL] &= ~0x100; ns_stop("guest-tf"); }
        else *sp |= 0x100; }
    else if (ip[o] == 0x0f && (ip[o + 1] == 0x31 || (ip[o + 1] == 0x01 && ip[o + 2] == 0xf9))) ns_rdtsc++; }
/* debug (NT_HWBP=<Wow_loader offsets, comma separated>): perf hardware execute breakpoints with sigtrap, armed lazily per NT thread at its
   next syscall once Wow_loader.dll is mapped; each hit logs tid, mono time, rcx/rdx/r8/r9/rax and the return address at [rsp]. A hit on the
   first offset that is a store (NT_HWBP_WATCH=1) arms a write watchpoint on rcx in every thread (re-armed lazily). */
#include <linux/perf_event.h>
#include <linux/hw_breakpoint.h>
static u64 hw_off[3]; static int hw_n = -1; static volatile u64 hw_watch; static volatile int hw_watch_gen;
static __thread int hw_armed, hw_wgen, hw_wfd = -1;
static int hw_open(u64 addr, int type, int len, u64 tag) {
    struct perf_event_attr a; memset(&a, 0, sizeof a); a.type = PERF_TYPE_BREAKPOINT; a.size = sizeof a; a.bp_type = type; a.bp_addr = addr; a.bp_len = len;
    a.sample_period = 1; a.exclude_kernel = 1; a.exclude_hv = 1; a.sigtrap = 1; a.remove_on_exec = 1; a.sig_data = tag;
    return (int)syscall(SYS_perf_event_open, &a, 0, -1, -1, PERF_FLAG_FD_CLOEXEC); }
static u64 hw_wlbase(void) { for (int i = 0; i < nmods; i++) if (!strcasecmp(mods[i].name, "Wow_loader.dll")) return mods[i].base; return 0; }
static void hw_arm(void) {
    if (hw_n < 0) { hw_n = 0; const char *e = getenv("NT_HWBP"); while (e && *e && hw_n < 3) { hw_off[hw_n++] = strtoull(e, (char **)&e, 16); if (*e == ',') e++; } }
    if (!hw_n) return; u64 b = hw_wlbase(); if (!b) return;
    if (!hw_armed) { hw_armed = 1; for (int k = 0; k < hw_n; k++) { int fd = hw_open(b + hw_off[k], HW_BREAKPOINT_X, sizeof(long), k);
        if (fd < 0) fprintf(stderr, "[hwbp] tid=%ld arm WL+%#llx failed errno=%d\n", (long)syscall(SYS_gettid), (unsigned long long)hw_off[k], errno); } }
    if (hw_watch && hw_wgen != hw_watch_gen) { hw_wgen = hw_watch_gen; if (hw_wfd >= 0) close(hw_wfd); hw_wfd = hw_open(hw_watch, HW_BREAKPOINT_W, 4, 9); } }
static int hw_hit(greg_t *r, siginfo_t *si) {
    if (si->si_code != TRAP_PERF) return 0; int k = (int)*(unsigned long *)((char *)si + 24);   /* si_perf_data */ u64 o, o2; const char *m = mod_for((u64)r[REG_RIP], &o);
    u64 ret = mem_readable((void *)r[REG_RSP], 8) ? *(u64 *)r[REG_RSP] : 0; const char *m2 = mod_for(ret, &o2);
    fprintf(stderr, "[hwbp] tid=%ld mono=%.6f k=%d %s+%#llx rcx=%#llx rdx=%#llx r8=%#llx r9=%#llx rax=%#llx ret=%s+%#llx\n", (long)syscall(SYS_gettid), ns_now(), k, m,
            (unsigned long long)o, (unsigned long long)r[REG_RCX], (unsigned long long)r[REG_RDX], (unsigned long long)r[REG_R8], (unsigned long long)r[REG_R9], (unsigned long long)r[REG_RAX], m2, (unsigned long long)o2);
    if (k == 9) { u64 *sp = (u64 *)r[REG_RSP]; for (int j = 0; j < 400 && mem_readable(sp + j, 8); j++) { m2 = mod_for(sp[j], &o2); if (strcmp(m2, "?")) fprintf(stderr, "[hwbp]   [%3d] %s+%#llx\n", j, m2, (unsigned long long)o2); } }
    if (k == 0 && getenv("NT_HWBP_WATCH") && !hw_watch) { hw_watch = (u64)r[REG_RCX]; hw_watch_gen++; hw_wgen = 0; hw_arm(); }
    return 1; }
static u64 nt_time(struct timespec ts) { return ((u64)ts.tv_sec + 11644473600ull) * 10000000ull + ts.tv_nsec / 100; }
static u32 nt_file_attrs(const struct stat *st) { u32 a = S_ISDIR(st->st_mode) ? 0x10 : 0x80; if (!(st->st_mode & 0200)) a = (a & ~0x80u) | 1; if (a & 0x1 && !(a & 0x10)) a |= 0; return a; }
/* user-mode APCs (NtQueueApcThread): a FIFO per target NT thread id, delivered like the kernel's KiInitializeUserApc when the target makes an
   alertable wait (NtDelayExecution / NtWaitFor* with Alertable), NtTestAlert, or NtContinue(ctx, TestAlert=TRUE) - which is how
   KiUserApcDispatcher returns, so a queue drains one APC after another. Only the syscall entry/exit points deliver: an APC queued from another
   thread does not interrupt a wait already blocked (it runs at that thread's next alertable point). All access is under the baton. */
struct uapc { u32 tid; u64 routine, a1, a2, a3; };
static struct uapc *uapcs; static int nuapc, capuapc;
static u32 apc_cur_tid(void) { u64 t; __asm__ volatile("movq %%gs:0x48, %0" : "=r"(t)); return (u32)t; }
static __thread int self_imptoken;   /* this thread is impersonating (NtSetInformationThread(NtCurrentThread, ThreadImpersonationToken)): NtOpenThreadToken(NtCurrentThread) must then succeed, not STATUS_NO_TOKEN (ImpersonateSelf + OpenThreadToken, Omaha CAccessToken) */
static __thread int apc_alertable;   /* the current syscall is an alertable wait: threads.inc's blocking loops return STATUS_USER_APC once an APC is queued */
static int apc_kick_word;             /* ntk_kick target: a queued APC wakes alertable waiters so they re-check */
static int apc_pending(u32 tid) { for (int i = 0; i < nuapc; i++) if (uapcs[i].tid == tid) return 1; return 0; }
#define IS_ALERTABLE(n, a) ((SCIS(n, "NtDelayExecution") && (u8)(a)[0]) || (SCIS(n, "NtWaitForSingleObject") && (u8)(a)[1]) \
    || (SCIS(n, "NtWaitForMultipleObjects") && (u8)(a)[3]) || (SCIS(n, "NtSignalAndWaitForSingleObject") && (u8)(a)[2]) || SCIS(n, "NtTestAlert"))
static void ntk_kick(const void *a);
static void apc_queue(u32 tid, u64 routine, u64 a1, u64 a2, u64 a3)
{
    if (nuapc == capuapc) { capuapc = capuapc ? capuapc * 2 : 16; uapcs = realloc(uapcs, capuapc * sizeof *uapcs); }
    uapcs[nuapc++] = (struct uapc){ tid, routine, a1, a2, a3 };
    ntk_kick(&apc_kick_word);
}
/* r = the register state to resume at after the APC (the syscall return point, or the context NtContinue just loaded), rax already the
   status the interrupted call returns. Builds CONTEXT + MACHINE_FRAME below rsp and enters KiUserApcDispatcher. 1 = delivered. */
static int apc_deliver(greg_t *r, ucontext_t *uc)
{
    u32 tid = apc_cur_tid(); int k = 0; while (k < nuapc && uapcs[k].tid != tid) k++; if (k == nuapc) return 0;
    static u64 disp; if (!disp) disp = (u64)find_export(ntdll_img, "KiUserApcDispatcher"); if (!disp) return 0;
    struct uapc a = uapcs[k]; memmove(&uapcs[k], &uapcs[k + 1], (nuapc - k - 1) * sizeof *uapcs); nuapc--;
    u64 rsp0 = r[REG_RSP], fr = (rsp0 - 0x80 - 0x4d0 - 0x30) & ~0xfull; u8 *cx = (u8 *)fr, *mf = cx + 0x4d0;
    memset(cx, 0, 0x4d0 + 0x30);
    *(u64 *)cx = a.a1; *(u64 *)(cx + 8) = a.a2; *(u64 *)(cx + 0x10) = a.a3; *(u64 *)(cx + 0x18) = a.routine;
    *(u32 *)(cx + 0x30) = 0x10000f; *(u32 *)(cx + 0x34) = 0x1f80;
    *(u16 *)(cx + 0x38) = 0x33; *(u16 *)(cx + 0x3a) = 0x2b; *(u16 *)(cx + 0x3c) = 0x2b; *(u16 *)(cx + 0x3e) = 0x53; *(u16 *)(cx + 0x40) = 0x2b; *(u16 *)(cx + 0x42) = 0x2b;
    *(u32 *)(cx + 0x44) = (u32)r[REG_EFL] ? (u32)r[REG_EFL] : 0x246;
    static const int gmap[16] = { REG_RAX, REG_RCX, REG_RDX, REG_RBX, REG_RSP, REG_RBP, REG_RSI, REG_RDI, REG_R8, REG_R9, REG_R10, REG_R11, REG_R12, REG_R13, REG_R14, REG_R15 };
    for (int i = 0; i < 16; i++) *(u64 *)(cx + 0x78 + 8 * i) = (u64)r[gmap[i]];
    *(u64 *)(cx + 0xf8) = (u64)r[REG_RIP];
    if (uc && uc->uc_mcontext.fpregs) { memcpy(cx + 0x100, uc->uc_mcontext.fpregs, 512); *(u32 *)(cx + 0x34) = *(u32 *)(cx + 0x100 + 0x18); }
    else { *(u16 *)(cx + 0x100) = 0x27f; *(u32 *)(cx + 0x118) = 0x1f80; }
    *(u64 *)mf = (u64)r[REG_RIP]; *(u64 *)(mf + 8) = 0x33; *(u64 *)(mf + 0x10) = *(u32 *)(cx + 0x44); *(u64 *)(mf + 0x18) = rsp0; *(u64 *)(mf + 0x20) = 0x2b;
    if (trace) fprintf(stderr, "[apc] tid %u -> %#llx(%#llx,%#llx,%#llx) resume rip=%#llx rax=%#llx\n", tid, (unsigned long long)a.routine, (unsigned long long)a.a1,
                       (unsigned long long)a.a2, (unsigned long long)a.a3, (unsigned long long)r[REG_RIP], (unsigned long long)r[REG_RAX]);
    r[REG_RIP] = (greg_t)disp; r[REG_RSP] = (greg_t)fr;
    return 1;
}
/* CPU topology for SystemLogicalProcessorInformation (0x49) and SystemLogicalProcessorAndGroupInformation (0x6b, via NtQuerySystemInformationEx):
   GetLogicalProcessorInformation[Ex] and GetActiveProcessorCount sit on these. Built once from /sys/devices/system/cpu; online Linux CPUs are
   numbered 0..n-1 in one processor group (capped at 64). Without 0x6b MsQuic's CxPlatProcessorInfoInit failed and Wow.exe called through a NULL
   MsQuic API table. Entries are stored in the x64 SYSTEM_LOGICAL_PROCESSOR_INFORMATION_EX layout; 0x49 is derived from them. */
static u8 topo_ex[16384]; static u32 topo_ex_len; static int topo_np; static pthread_once_t topo_once = PTHREAD_ONCE_INIT;
static int sys_read(const char *path, char *b, int n) { int fd = open(path, O_RDONLY); if (fd < 0) return -1; int k = read(fd, b, n - 1); close(fd); if (k < 0) k = 0; b[k] = 0; while (k && (b[k - 1] == '\n' || b[k - 1] == ' ')) b[--k] = 0; return k; }
static long sys_num(const char *fmt, int a, int b, long dflt) { char p[160], v[64]; snprintf(p, sizeof p, fmt, a, b); if (sys_read(p, v, sizeof v) <= 0) return dflt; char *e; long r = strtol(v, &e, 10); if (*e == 'K') r <<= 10; else if (*e == 'M') r <<= 20; return r; }
static u64 topo_list(const char *s, const int *lin2win) /* "0-3,8,10-11" (Linux CPU numbers) -> Windows affinity mask */
{
    u64 m = 0; while (s && *s) { char *e; long a = strtol(s, &e, 10), b = a; if (e == s) break; if (*e == '-') b = strtol(e + 1, &e, 10);
        for (long i = a; i <= b && i < 1024; i++) if (i >= 0 && lin2win[i] >= 0) m |= 1ull << lin2win[i]; s = *e == ',' ? e + 1 : e; if (!*e) break; }
    return m;
}
static u8 *topo_add(u32 rel, u32 size) { if (topo_ex_len + size > sizeof topo_ex) return NULL; u8 *e = topo_ex + topo_ex_len; memset(e, 0, size); *(u32 *)e = rel; *(u32 *)(e + 4) = size; topo_ex_len += size; return e; }
static void topo_build(void)
{
    static int lin2win[1024]; int win2lin[64], np = 0; char b[4096], p[160];
    for (int i = 0; i < 1024; i++) lin2win[i] = -1;
    if (sys_read("/sys/devices/system/cpu/online", b, sizeof b) > 0) {
        for (char *s = b; *s; ) { char *e; long a = strtol(s, &e, 10), z = a; if (e == s) break; if (*e == '-') z = strtol(e + 1, &e, 10);
            for (long i = a; i <= z && i < 1024; i++) if (np < 64) { lin2win[i] = np; win2lin[np++] = (int)i; } s = *e == ',' ? e + 1 : e; if (!*e) break; } }
    if (!np) { long n = sysconf(_SC_NPROCESSORS_ONLN); if (n < 1) n = 1; if (n > 64) n = 64; for (int i = 0; i < n; i++) { lin2win[i] = i; win2lin[i] = i; } np = (int)n; }
    topo_np = np; u64 all = np >= 64 ? ~0ull : (1ull << np) - 1;
    /* cores: group by thread_siblings_list */
    u64 done = 0; for (int w = 0; w < np; w++) { if (done >> w & 1) continue; u64 m = 0;
        snprintf(p, sizeof p, "/sys/devices/system/cpu/cpu%d/topology/thread_siblings_list", win2lin[w]); if (sys_read(p, b, sizeof b) > 0) m = topo_list(b, lin2win) & all; if (!(m >> w & 1)) m = 1ull << w;
        done |= m; u8 *e = topo_add(0, 0x30); if (!e) break; e[8] = __builtin_popcountll(m) > 1; *(u16 *)(e + 0x1e) = 1; *(u64 *)(e + 0x20) = m; }
    /* caches: dedup by (level, type, shared mask) */
    struct { u8 lvl; u32 type; u64 m; } seen[256]; int ns = 0;
    for (int w = 0; w < np; w++) for (int ix = 0; ix < 16; ix++) {
        snprintf(p, sizeof p, "/sys/devices/system/cpu/cpu%d/cache/index%d/type", win2lin[w], ix); if (sys_read(p, b, sizeof b) <= 0) break;
        u32 type = !strcmp(b, "Data") ? 2 : !strcmp(b, "Instruction") ? 1 : 0; long lvl = sys_num("/sys/devices/system/cpu/cpu%d/cache/index%d/level", win2lin[w], ix, 1);
        snprintf(p, sizeof p, "/sys/devices/system/cpu/cpu%d/cache/index%d/shared_cpu_list", win2lin[w], ix); u64 m = sys_read(p, b, sizeof b) > 0 ? topo_list(b, lin2win) & all : 0; if (!(m >> w & 1)) m |= 1ull << w;
        int dup = 0; for (int k = 0; k < ns; k++) if (seen[k].lvl == lvl && seen[k].type == type && seen[k].m == m) dup = 1; if (dup || ns >= 256) continue;
        seen[ns].lvl = (u8)lvl; seen[ns].type = type; seen[ns++].m = m;
        u8 *e = topo_add(2, 0x38); if (!e) break; long ways = sys_num("/sys/devices/system/cpu/cpu%d/cache/index%d/ways_of_associativity", win2lin[w], ix, 8);
        e[8] = (u8)lvl; e[9] = ways <= 0 || ways > 255 ? 0xff : (u8)ways; *(u16 *)(e + 0xa) = (u16)sys_num("/sys/devices/system/cpu/cpu%d/cache/index%d/coherency_line_size", win2lin[w], ix, 64);
        *(u32 *)(e + 0xc) = (u32)sys_num("/sys/devices/system/cpu/cpu%d/cache/index%d/size", win2lin[w], ix, 32768); *(u32 *)(e + 0x10) = type; *(u16 *)(e + 0x26) = 1; *(u64 *)(e + 0x28) = m; }
    /* packages */
    done = 0; for (int w = 0; w < np; w++) { if (done >> w & 1) continue; u64 m = 0;
        snprintf(p, sizeof p, "/sys/devices/system/cpu/cpu%d/topology/package_cpus_list", win2lin[w]); if (sys_read(p, b, sizeof b) > 0) m = topo_list(b, lin2win) & all;
        else { snprintf(p, sizeof p, "/sys/devices/system/cpu/cpu%d/topology/core_siblings_list", win2lin[w]); if (sys_read(p, b, sizeof b) > 0) m = topo_list(b, lin2win) & all; }
        if (!(m >> w & 1)) m = all & ~done; done |= m;
        u8 *e = topo_add(3, 0x30); if (!e) break; int smt = 0; for (u8 *c = topo_ex; c < e; c += *(u32 *)(c + 4)) if (*(u32 *)c == 0 && (*(u64 *)(c + 0x20) & m) && c[8]) smt = 1;
        e[8] = smt; *(u16 *)(e + 0x1e) = 1; *(u64 *)(e + 0x20) = m; }
    /* NUMA nodes */
    u64 nm = 0; for (int n = 0; n < 64; n++) { snprintf(p, sizeof p, "/sys/devices/system/node/node%d/cpulist", n); if (sys_read(p, b, sizeof b) < 0) continue; u64 m = topo_list(b, lin2win) & all; if (!m) continue;
        u8 *e = topo_add(1, 0x30); if (!e) break; *(u32 *)(e + 8) = n; *(u16 *)(e + 0x1e) = 1; *(u64 *)(e + 0x20) = m; nm |= m; }
    if (!nm) { u8 *e = topo_add(1, 0x30); if (e) { *(u16 *)(e + 0x1e) = 1; *(u64 *)(e + 0x20) = all; } }
    /* the one processor group */
    u8 *e = topo_add(4, 0x50); if (e) { *(u16 *)(e + 8) = 1; *(u16 *)(e + 0xa) = 1; e[0x20] = (u8)np; e[0x21] = (u8)np; *(u64 *)(e + 0x48) = all; }
}
/* SystemLogicalProcessorAndGroupInformation: entries of relationship rel (0xffff = all) into buf; STATUS_INFO_LENGTH_MISMATCH + required size if short */
static NTSTATUS topo_query_ex(u32 rel, u8 *buf, u32 len, u32 *ret)
{
    pthread_once(&topo_once, topo_build); u32 need = 0;
    for (u8 *e = topo_ex; e < topo_ex + topo_ex_len; e += *(u32 *)(e + 4)) if (rel == 0xffff || *(u32 *)e == rel) need += *(u32 *)(e + 4);
    if (ret) *ret = need; if (len < need) return ST_INFO_LEN; u32 o = 0;
    for (u8 *e = topo_ex; e < topo_ex + topo_ex_len; e += *(u32 *)(e + 4)) if (rel == 0xffff || *(u32 *)e == rel) { memcpy(buf + o, e, *(u32 *)(e + 4)); o += *(u32 *)(e + 4); }
    return ST_OK;
}
/* SystemLogicalProcessorInformation (x64): 32-byte {ULONG_PTR ProcessorMask; u32 Relationship; union @0x10}; no group records */
static NTSTATUS topo_query_legacy(u8 *buf, u32 len, u32 *ret)
{
    pthread_once(&topo_once, topo_build); u32 need = 0;
    for (u8 *e = topo_ex; e < topo_ex + topo_ex_len; e += *(u32 *)(e + 4)) if (*(u32 *)e != 4) need += 32;
    if (ret) *ret = need; if (len < need) return ST_INFO_LEN; u8 *o = buf;
    for (u8 *e = topo_ex; e < topo_ex + topo_ex_len; e += *(u32 *)(e + 4)) { u32 r = *(u32 *)e; if (r == 4) continue; memset(o, 0, 32); *(u32 *)(o + 8) = r;
        if (r == 2) { *(u64 *)o = *(u64 *)(e + 0x28); memcpy(o + 0x10, e + 8, 12); }
        else { *(u64 *)o = *(u64 *)(e + 0x20); if (r == 1) *(u32 *)(o + 0x10) = *(u32 *)(e + 8); else o[0x10] = e[8]; }
        o += 32; }
    return ST_OK;
}
static int topo_count(void) { pthread_once(&topo_once, topo_build); return topo_np; }
/* every processor Windows code is told about: the affinity of the system, and of each process and thread (nekoNT pins nothing) */
static u64 topo_mask(void) { int n = topo_count(); return n >= 64 ? ~0ull : (1ull << n) - 1; }
/* ---- disk I/O outside the baton ----
   A slow read or write (seconds, on a busy or spun-down disk) must not stall every other guest thread, so regular-file I/O drops the baton.
   While it is dropped another thread may close the guest handle and reuse the slot: the I/O runs on our own duplicate fd, and afterwards
   *hp is repointed at a snapshot if the slot no longer holds the same object (NT completes an I/O on a closed handle too).
   No lock of our own: Linux already makes read()/write() atomic on a shared file position, and an explicit-offset transfer only touches the
   position in its final lseek, so any interleaving is a valid order. (A lock per inode serialised independent opens of one file.)
   Small reads first try RWF_NOWAIT with the baton held: fully cached data costs no more than before. NT_IOLOCK=1: always hold the baton. */
static int io_baton_drop(void); static void io_baton_retake(void);   /* below ntk.inc */
static int io_unlocked;                 /* transfers running without the baton (changed under it) */
static u32 io_regc[MAXH];               /* per slot: h_gen << 2 | 2 = known | 1 = regular file */
static int io_isreg(int idx, int fd, u32 gen)
{
    u32 c = io_regc[idx]; if ((c & 2) && (c >> 2) == (gen & 0x3fffffff)) return c & 1;
    struct stat st; int r = !fstat(fd, &st) && S_ISREG(st.st_mode); io_regc[idx] = gen << 2 | 2 | r; return r;
}
static int rd_fast_on(void);
/* after a successful baton-held read: let later reads of this slot go through rd_fast */
static void h_io_arm(struct handle *h, int fd, u32 len)
{
    int i = h_ioslot(h);
    if (i <= 0 || i >= INJ_BASE || h->type != H_FILE || h->async || h->fd != fd || fd < 0 || len > 0x10000 || h_posshared[i] || !rd_fast_on()) return;
    if (__atomic_load_n(&h_io[i], __ATOMIC_RELAXED) & H_IO_ARMED) return;
    if (io_isreg(i, fd, h_gen[i])) __atomic_fetch_or(&h_io[i], H_IO_ARMED, __ATOMIC_RELEASE);
}
static ssize_t file_rw(struct handle **hp, struct handle *snap, int wr, int fd, u8 *buf, u32 len, u64 *off, int seekable)
{
    static int keep = -1; if (keep < 0) keep = getenv("NT_IOLOCK") != NULL;
    struct handle *h = *hp; int64_t at = off ? (int64_t)*off : -1; if (at < 0) at = -1;
    int idx = -1, ufd = -1, dropped = 0, slowmark = 0, async = h->async; u32 gen = 0; ssize_t n;
    if (!keep && h->type == H_FILE && h >= htab && h < &htab[MAXH-2] && fd >= 0) {
        idx = (int)(h - htab); gen = __atomic_load_n(&h_gen[idx], __ATOMIC_ACQUIRE);
        int reg = io_isreg(idx, fd, gen);
        if (reg) {
            h_slow_begin(idx); slowmark = 1;
            /* a partial cached read is thrown away and redone below; on the shared position that needs a rewind, safe only while no unlocked transfer can move it */
            if (!wr && len && len <= 0x10000 && (at >= 0 || !__atomic_load_n(&io_unlocked, __ATOMIC_ACQUIRE))) {
                struct iovec iv = { buf, len }; n = preadv2(fd, &iv, 1, at, RWF_NOWAIT);
                if (n == (ssize_t)len) { if (at >= 0 && !async && seekable) lseek(fd, (off_t)at + n, SEEK_SET); h_slow_end(idx); return n; }
                if (n > 0 && at < 0) lseek(fd, -(off_t)n, SEEK_CUR);
            }
        }
        /* a write to a full pipe blocks until the reader drains it, and the reader may need the baton to get there: a parent feeding a
           child's stdin while another of its threads drains the child's stdout deadlocked with both pipes full (tests/pipedl.c) */
        if (reg || wr) {
            if ((ufd = fcntl(fd, F_DUPFD_CLOEXEC, 200)) >= 0) {
                *snap = *h; __atomic_add_fetch(&io_unlocked, 1, __ATOMIC_ACQ_REL);
                if (!(dropped = io_baton_drop())) { __atomic_sub_fetch(&io_unlocked, 1, __ATOMIC_ACQ_REL); close(ufd); }
            }
        }
    }
    int io = dropped ? ufd : fd;
    n = wr ? (at >= 0 ? pwrite(io, buf, len, at) : write(io, buf, len)) : (at >= 0 ? pread(io, buf, len, at) : read(io, buf, len));
    if (n < 0 && errno == ESPIPE) n = wr ? write(io, buf, len) : read(io, buf, len);   /* overlapped pipe I/O passes &OVERLAPPED.Offset (0): no pread on a socket/pipe (gecko IPC channel hello -> 'pipe error 5') */
    else if (n >= 0 && at >= 0 && !async && seekable) lseek(io, (off_t)at + n, SEEK_SET);   /* NT advances CurrentByteOffset of a synchronous handle even for explicit-offset I/O; pread/pwrite do not */
    if (dropped) {
        int e = errno;
        close(ufd); io_baton_retake(); __atomic_sub_fetch(&io_unlocked, 1, __ATOMIC_ACQ_REL);
        if (htab[idx].type != snap->type || __atomic_load_n(&h_gen[idx], __ATOMIC_ACQUIRE) != gen) *hp = snap;
        errno = e;
    }
    if (slowmark) { int e = errno; h_slow_end(idx); errno = e; }
    return n;
}

static int ntk_global_atom(const u16 *nm, u32 chars, int add, u16 *atom, u32 *st);   /* ntk.inc */
static int ntk_query_atom(u16 atom, void *out, u32 len, u32 *retlen, u32 *st);
/* NtReleaseSemaphore and the event calls: do_syscall's, and nt_dsync's without walking its list of services (they sit hundreds of names down) */
static NTSTATUS nt_sem_release(struct sc *c)
{
    struct handle *h = h_get(A(0)); if (!h || h->type != H_SEMA || !h->ss) return ST_INVALID_HANDLE; struct sstate *s = h->ss; int add = (int)A(1); if (add <= 0) return ST_INVALID_PARAM;
    int cur = __atomic_load_n(&s->count, __ATOMIC_ACQUIRE);
    do { if (s->max && (u32)cur + (u32)add > (u32)s->max) return (NTSTATUS)0xC0000047; /* STATUS_SEMAPHORE_LIMIT_EXCEEDED */ } while (!__atomic_compare_exchange_n(&s->count, &cur, cur + add, 0, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE));
    if (A(2)) *(u32 *)A(2) = (u32)cur; ntk_kick(&s->count); return ST_OK;
}
static NTSTATUS nt_event_op(const char *name, struct sc *c)   /* NtSetEvent, NtResetEvent, NtClearEvent, NtPulseEvent */
{
    struct handle *h = h_get(A(0)); if (!h || h->type != H_EVENT) return ST_INVALID_HANDLE;
    int set = SCIS(name, "NtSetEvent");
    if (!SCIS(name, "NtClearEvent") && A(1)) *(u32 *)A(1) = (*ev_sig(h));
    static int tr = -1; if (tr < 0) tr = getenv("NT_EVTRACE") != NULL;
    if (tr) { u64 tt; __asm__ volatile("movq %%gs:0x48, %0" : "=r"(tt)); fprintf(stderr, "[ev] tid=%u %s %#llx was=%d\n", (u32)tt, name, (unsigned long long)A(0), *ev_sig(h)); }
    (*ev_sig(h)) = set ? 1 : 0; if (set) ntk_kick(ev_sig(h)); return ST_OK;
}
static NTSTATUS do_syscall(const char *name, struct sc *c, ucontext_t *uc)
{
    greg_t *r = uc->uc_mcontext.gregs;
#define IS(n) SCIS(name, n)
    /* file-object calls on the -1/-2 process/thread pseudo handles: NT fails them with STATUS_OBJECT_TYPE_MISMATCH. ucrt keeps
       -2 as the osfhandle of stdio without a console, and LLVM's static init in mesa_llvmpipe's DllMain probes it with GetFileType
       / GetFinalPathNameByHandleW; "succeeding" there gave an empty object name and a wcschr(NULL+8) AV that failed the DLL load. */
    if (c->a[0] >= (u64)-2) { size_t nl = strlen(name);
        if (nl > 6 && !strcmp(name + nl - 4, "File") && !IS("NtCreateFile") && !IS("NtOpenFile") && !IS("NtDeleteFile") && !IS("NtQueryAttributesFile")
            && !IS("NtQueryFullAttributesFile") && !IS("NtCreateNamedPipeFile") && !IS("NtCreateMailslotFile") && !IS("NtCreatePagingFile")) return (NTSTATUS)0xC0000024; }
    { int th; NTSTATUS ts = ut_syscall(name, c, &th); if (th) return ts; }
    { static int ht = -1; if (ht < 0) ht = getenv("NT_HTRACE") != NULL; if (ht && (IS("NtQueryObject") || IS("NtClose") || IS("NtDuplicateObject") || IS("NtQueryInformationProcess") || IS("NtQuerySystemInformation"))) { struct handle *hh = IS("NtDuplicateObject") ? h_get(c->a[1]) : IS("NtQueryObject") || IS("NtClose") ? h_get(c->a[0]) : NULL; fprintf(stderr, "[ht %d] %s(%#llx,%#llx,%#llx,%#llx) type=%d path=%.80s\n", getpid(), name, (unsigned long long)c->a[0], (unsigned long long)c->a[1], (unsigned long long)c->a[2], (unsigned long long)c->a[3], hh ? hh->type : -1, hh ? hh->path : ""); } }
    /* ObjectHandleFlagInformation (class 4) = {BOOLEAN Inherit, ProtectFromClose}: kernelbase SetHandleInformation does Query+Set;
       a failing query made the sandbox broker's AddHandleToShare PCHECK -> MOZ_CRASH in the Firefox browser process. */
    if (IS("NtQueryObject") && (u32)c->a[1] == 1) { /* ObjectNameInformation: UNICODE_STRING then chars; files report \Device\HarddiskVolume1\path */
        struct handle *h = h_get(c->a[0]); u8 *b = (u8 *)c->a[2]; u32 len = (u32)c->a[3]; if (!h) return ST_INVALID_HANDLE;
        if ((h->type != H_FILE && h->type != H_DIR) || h >= &htab[MAXH-2]) { /* other objects: their NT name if they have one, else an empty name (sandbox HandleCloserAgent queries every handle; failure = SBOX_FATAL_CLOSEHANDLES 7010) */
            const char *p = h < &htab[MAXH-2] && h->path[0] == '\\' ? h->path : ""; u32 n = strlen(p), need = 16 + n * 2 + 2; if (c->a[4]) *(u32 *)c->a[4] = need; if (len < need) return ST_INFO_LEN;
            *(u16 *)b = n * 2; *(u16 *)(b + 2) = n ? n * 2 + 2 : 0; *(u64 *)(b + 8) = n ? (u64)(b + 16) : 0; for (u32 i = 0; i < n; i++) ((u16 *)(b + 16))[i] = (u8)p[i]; ((u16 *)(b + 16))[n] = 0; return ST_OK; }
        char full[640]; nt_device_path(h->path, full, sizeof full); u32 n = strlen(full), need = 16 + n * 2 + 2;
        if (c->a[4]) *(u32 *)c->a[4] = need; if (len < need) return ST_INFO_LEN;
        *(u16 *)b = n * 2; *(u16 *)(b + 2) = n * 2 + 2; *(u64 *)(b + 8) = (u64)(b + 16); for (u32 i = 0; i < n; i++) ((u16 *)(b + 16))[i] = full[i]; ((u16 *)(b + 16))[n] = 0; return ST_OK; }
    /* ObjectTypeInformation (class 2): OBJECT_TYPE_INFORMATION (0x68 bytes) + type name. Firefox ChannelWin::TransferHandles queries it
       (buffer 0xa8) and only sends File/Event/Section/Semaphore/Mutant handles; failure dropped the message ("Cannot transfer disallowed handle type"). */
    if (IS("NtQueryObject") && (u32)c->a[1] == 2) {
        struct handle *h = h_get(c->a[0]); u8 *b = (u8 *)c->a[2]; u32 len = (u32)c->a[3]; if (!h) return ST_INVALID_HANDLE;
        static const char *tn[] = { "", "File", "File", "Section", "Event", "Key", "Process", "Thread", "Token", "", "Semaphore", "Mutant" };
        static const u8 ti[] = { 0, 37, 37, 42, 16, 44, 7, 8, 5, 0, 17, 18 };
        const char *nm = h->type < (int)(sizeof tn / sizeof *tn) ? tn[h->type] : ""; u8 idx = h->type < (int)sizeof ti ? ti[h->type] : 0;
        if (h->type == H_OTHER) { if (!strcmp(h->path, "iocompletion")) { nm = "IoCompletion"; idx = 38; } else if (!strcmp(h->path, "timer")) { nm = "Timer"; idx = 19; } else if (!strcmp(h->path, "keyedevent")) { nm = "KeyedEvent"; idx = 21; } else { nm = "File"; idx = 37; } }
        if (h >= &htab[MAXH-2]) { nm = h == &htab[MAXH-1] ? "Process" : "Thread"; idx = h == &htab[MAXH-1] ? 7 : 8; }
        u32 n = strlen(nm), need = 0x68 + n * 2 + 2; if (c->a[4]) *(u32 *)c->a[4] = need; if (len < need) return ST_INFO_LEN;
        memset(b, 0, 0x68); *(u16 *)b = n * 2; *(u16 *)(b + 2) = n * 2 + 2; *(u64 *)(b + 8) = (u64)(b + 0x68); *(u32 *)(b + 0x54) = 0x1f01ff; b[0x5a] = idx;
        for (u32 i = 0; i < n; i++) ((u16 *)(b + 0x68))[i] = nm[i]; ((u16 *)(b + 0x68))[n] = 0; return ST_OK; }
    if (IS("NtQueryObject") && (u32)c->a[1] == 4) { struct handle *h = h_get(c->a[0]); if (h && h_is_selfproc(H2I(c->a[0]))) h = &htab[H2I(c->a[0])]; u8 *b = (u8 *)c->a[2]; if (!h) return ST_INVALID_HANDLE; if (c->a[4]) *(u32 *)c->a[4] = 2; if ((u32)c->a[3] < 2) return ST_INFO_LEN; b[0] = h->inherit ? 1 : 0; b[1] = 0; if (getenv("NT_HTRACE")) fprintf(stderr, "[ht %d] handle flags %#llx type=%d inherit=%d path=%.60s\n", getpid(), (unsigned long long)c->a[0], h->type, (int)h->inherit, h->path); return ST_OK; }
    if (IS("NtSetInformationObject") && (u32)c->a[1] == 4) { struct handle *h = h_get(c->a[0]); if (h && h_is_selfproc(H2I(c->a[0]))) h = &htab[H2I(c->a[0])]; if (!h) return ST_INVALID_HANDLE; if ((u32)c->a[3] < 2) return ST_INFO_LEN; h->inherit = ((u8 *)c->a[2])[0] != 0; return ST_OK; }
    { int rh; NTSTATUS rs = reg_syscall(name, c->a, &rh); if (rh) return rs; }
    if (IS("NtClose") && h_is_selfproc(H2I(A(0)))) { htab[H2I(A(0))].type = H_NONE; return ST_OK; }
    if (IS("NtClose")) { struct handle *h = h_get(A(0)); if (!h || h == &htab[MAXH-1] || h == &htab[MAXH-2]) { if (++hc_closebad % 50 == 1 && getenv("NT_HSTAT")) { int ix = H2I(A(0)); fprintf(stderr, "[hstat] closebad h=%#llx idx=%d type=%d tag=%s\n", (unsigned long long)A(0), ix, ix > 0 && ix < MAXH ? htab[ix].type : -1, ix > 0 && ix < MAXH && h_tag[ix] ? h_tag[ix] : "-"); } static int nlog; if (A(0) && A(0) < (u64)-16 && getenv("NT_PROCLOG") && nlog++ < 200) {   /* NULL and pseudo handles are ordinary noise */ int ix = H2I(A(0)), in = ix > 0 && ix < MAXH; fprintf(stderr, "[close] pid=%d tid=%d NtClose(%#llx) fails: idx=%d type=%d last closed by tid=%d how=%c\n", (int)getpid(), (int)syscall(SYS_gettid), (unsigned long long)A(0), ix, in ? htab[ix].type : -1, in ? h_closed[ix].tid : 0, in && h_closed[ix].how ? h_closed[ix].how : '-'); } return ST_INVALID_HANDLE; } if (h->delete_on_close) { char dp[1100]; if (!nt_to_host(h->path, dp, sizeof dp)) { if (h->type == H_DIR) rmdir(dp); else unlink(dp); } h->delete_on_close = 0; } if (afd_isafd(h)) afd_cancel(h); if (h->type == H_FILE) pio_cancel(h, 0); if (h->type == H_FILE && h->xpl) { int k = xpl_slot((int)(h - htab)); if (k >= 0) { if (h->given) npipes[k].hidx = 0; else { close(npipes[k].cfd); npipes[k].name[0] = 0; } } xpl_release(h); }   /* a child holds the server end: the name stays open for clients */ dpend_on_close(h); h_unarm(h); cam_close(h); if (h->mrem) { free(h->mrem); h->mrem = NULL; h->mremn = h->mremo = 0; } if (h->fd >= 0) close(h->fd); ns_drop(h); h->type = H_NONE; { int ix = (int)(h - htab); h_closed[ix].tid = (int)syscall(SYS_gettid); h_closed[ix].how = 'N'; } return ST_OK; }
    if (IS("NtFsControlFile") && (u32)A(5) == 0x110018 && h_get(A(0)) && h_get(A(0))->type == H_OTHER && !strcasecmp(h_get(A(0))->path, "\\Device\\NamedPipe\\")) {
        NTSTATUS r = npipe_wait((const u8 *)A(6), (u32)A(7)); PTR("wait -> %#x\n", r); if (A(4)) put_iosb(A(4), r, 0); return r; }
    if (IS("NtFsControlFile") && h_get(A(0)) && h_get(A(0))->type == H_FILE && !strncasecmp(h_get(A(0))->path, "\\Device\\NamedPipe", 16)) {
        u32 code = (u32)A(5); NTSTATUS r = ST_OK; u64 info = 0;
        if (code == 0x110030 && A(6) && (u32)A(7) >= 15 && (!memcmp((char *)A(6), "ClientProcessId", 15) || !memcmp((char *)A(6), "ServerProcessId", 15))) {   /* FSCTL_PIPE_GET_CONNECTION_ATTRIBUTE: GetNamedPipe{Client,Server}ProcessId (WebView2 opens its host this way to take handles from it) */
            struct handle *ph = h_get(A(0)); struct ucred cr; socklen_t cl = sizeof cr; int want_server = *(char *)A(6) == 'S', pid = (int)getpid();
            if (want_server != ph->psrv) { if (ph->fd >= 0 && !getsockopt(ph->fd, SOL_SOCKET, SO_PEERCRED, &cr, &cl) && cr.pid > 0) pid = cr.pid; else r = (NTSTATUS)0xC00000B0; }   /* STATUS_PIPE_DISCONNECTED */
            if (r == ST_OK) { if ((u32)A(9) < 4 || !A(8)) r = ST_INFO_LEN; else { *(u32 *)A(8) = (u32)pid * 4; info = 4; } } }
        else if (code == 0x110008 && h_get(A(0))->async && !h_get(A(0))->xpl && strcasestr(h_get(A(0))->path, "\\lrpc\\")) return 0x103;  /* LRPC (OLE/COM) server: no cross-process client ever connects; leave the overlapped listen pending instead of faking a connection (rpcrt4 would spin creating instances/threads) */
        if (code == 0x110008 && h_get(A(0))->xpl) { r = xpl_listen(h_get(A(0)), A(1), A(3), A(4)); PTR("listen %s -> %#x\n", h_get(A(0))->path, r); if (r == 0x103) return r; }
        else if (code == 0x110004 && h_get(A(0))->xpl) { xpl_disconnect(h_get(A(0))); r = ST_OK; }
        else if (code == 0x110008 && pipe_gone(h_get(A(0)))) {             /* the only client left and none can ever connect: wait, don't claim a connection (crashpad-handler spun on listen/read) */
            if (h_get(A(0))->async) return 0x103;
            for (i64 bo = 0;;) { if (ut_multi()) { ntk_watch_reset(); ut_sleep_bo(&bo, 0, 0, 200000); } else usleep(20000); pio_poll(); } }
        else if (code == 0x110008) r = (NTSTATUS)0xC00000B2;               /* FSCTL_PIPE_LISTEN: client already connected (socketpair) */
        else if (code == 0x11400C) r = pipe_peek(h_get(A(0)), (u8 *)A(8), (u32)A(9), &info);   /* FSCTL_PIPE_PEEK */
        else if (code == 0x11C017) {   /* FSCTL_PIPE_TRANSCEIVE (TransactNamedPipe): write the request, then wait for and read the reply */
            struct handle *th = h_get(A(0)); int tfd = th->fd; const u8 *in = (const u8 *)A(6); u32 inl = (u32)A(7), outl = (u32)A(9), done = 0; u8 *out = (u8 *)A(8); ssize_t rn = -1;
            if (tfd < 0 || (inl && !in) || (outl && !out)) r = ST_INVALID_PARAM;
            else {
                while (done < inl) { ssize_t w = write(tfd, in + done, inl - done); if (w < 0 && errno == EINTR) continue; if (w <= 0) break; done += (u32)w; }
                if (done < inl) r = errno == EPIPE ? (NTSTATUS)0xC00000B1 : ST_ACCESS_DENIED;   /* STATUS_PIPE_CLOSING */
                else if (outl) {
                    struct pollfd tp = { tfd, POLLIN, 0 };
                    for (i64 bo = 0; poll(&tp, 1, 0) == 0; ) { if (ut_multi()) { ntk_watch_reset(); ntk_watch_fd(tfd); ut_sleep_bo(&bo, 0, 0, 20000); } else usleep(1000); pio_poll(); }
                    do rn = read(tfd, out, outl); while (rn < 0 && errno == EINTR);
                    if (rn <= 0) r = (NTSTATUS)0xC000014B;   /* STATUS_PIPE_BROKEN: the server closed without answering */
                    else info = (u64)rn;
                } }
            PTR("transceive %s in=%u out=%u -> %#x n=%zd\n", th->path, inl, outl, r, rn);
            if (r == ST_OK) { put_iosb_inline(th, A(4), 0, info); pio_complete(th, A(1), A(3), 0, info); return ST_OK; } }
        else if (code == 0x110004 || code == 0x110018) r = ST_OK;  /* disconnect / wait */
        else { if (getenv("NT_UNIMPL")) fprintf(stderr, "[unimpl] pipe fsctl %#x\n", code); r = ST_OK; }
        if (A(4)) put_iosb(A(4), r, info);
        return r; }
    if (IS("NtCreateNamedPipeFile")) { struct objattr *oa = (struct objattr *)A(2); char n[512]; get_objname(oa, n, sizeof n); pipe_norm(n);
        if (oa && oa->root) { struct handle *rh = h_get(oa->root); if (rh) { char t[1100]; snprintf(t, sizeof t, "%s%s%s", rh->path, rh->path[strlen(rh->path)-1]=='\\'?"":"\\", n); snprintf(n, sizeof n, "%s", t); } }
        else if (n[0] != '\\') { char t[600]; snprintf(t, sizeof t, "\\Device\\NamedPipe\\%s", n); snprintf(n, sizeof n, "%s", t); }
        if (trace) fprintf(stderr, "   pipe create: %s\n", n); int xl = 0; if (xpl_named(n)) { xl = xpl_get(n, (u32)A(7) & 1); if (xl < 0 && (u32)A(5) == 2) return ST_ACCESS_DENIED; if (xl < 0) xl = 0; }   /* FILE_FLAG_FIRST_PIPE_INSTANCE (FILE_CREATE) while another process serves the name */
        NTSTATUS r = npipe_create((u64 *)A(0), (u32)A(1), n, oa && (oa->attrs & 2), (u32)A(7) & 1);   /* NamedPipeType: 1 = FILE_PIPE_MESSAGE_TYPE */ if (r == 0) { struct handle *ph = &htab[H2I(*(u64 *)A(0))]; ph->async = !(A(6) & 0x30); ph->xpl = xl; ph->pnowait = (u32)A(9) & 1; } if (r == 0 && A(3)) { ((u64 *)A(3))[0] = 0; ((u64 *)A(3))[1] = 1; } return r; }
    if (IS("NtDeviceIoControlFile") && h_get(A(0)) && h_get(A(0))->type == H_OTHER && !strcmp(h_get(A(0))->path, "\\Device\\MountPointManager")) {
        /* IOCTL_MOUNTMGR_QUERY_DOS_VOLUME_PATH: MOUNTMGR_TARGET_NAME {USHORT len; WCHAR name[]} "\Device\HarddiskVolumeN" -> MOUNTMGR_VOLUME_PATHS {ULONG MultiSzLength; "X:\0\0"} (GetFinalPathNameByHandle) */
        u8 *in = (u8 *)A(6), *out = (u8 *)A(8); u32 inl = (u32)A(7), outl = (u32)A(9);
        if ((u32)A(5) != 0x6D0030 || !in || inl < 2) { put_iosb(A(4), (NTSTATUS)0xC0000010, 0); return (NTSTATUS)0xC0000010; }
        u32 nl = *(u16 *)in / 2; char nm[128]; u32 k = 0; for (; k < nl && k < sizeof nm - 1 && 2 + k * 2 + 2 <= inl; k++) nm[k] = (char)((u16 *)(in + 2))[k]; nm[k] = 0;
        int L = !strncasecmp(nm, "\\Device\\HarddiskVolume", 22) ? drv_of_volno(atoi(nm + 22)) : -1; if (L >= 0) { drv_load(); if (!(drv_mask & 1u << L)) L = -1; }
        if (L < 0) { put_iosb(A(4), ST_NOT_FOUND, 0); return ST_NOT_FOUND; }
        if (outl < 12) { if (outl >= 4) *(u32 *)out = 8; put_iosb(A(4), (NTSTATUS)0x80000005, 4); return (NTSTATUS)0x80000005; }
        *(u32 *)out = 8; u16 *w = (u16 *)(out + 4); w[0] = 'A' + L; w[1] = ':'; w[2] = 0; w[3] = 0; put_iosb(A(4), ST_OK, 12); return ST_OK; }
    if (IS("NtDeviceIoControlFile") && h_get(A(0)) && h_get(A(0))->type == H_OTHER && !strcmp(h_get(A(0))->path, "\\Device\\KsecDD")) {
        /* ksecdd: RtlGenRandom (0x390008) and RtlEncryptMemory/RtlDecryptMemory (0x39000e..0x390022). The "cipher" is a fixed XOR keystream:
           self-inverse, so a decrypt always undoes an encrypt, in this process or any other (advapi32 SystemFunction040/041 rely on this) */
        u32 code = (u32)A(5); u8 *in = (u8 *)A(6), *out = (u8 *)A(8); u32 ilen = (u32)A(7), olen = (u32)A(9); u64 *iosb = (u64 *)A(4);
        if (code == 0x390008 || code == 0x390004) { for (u32 k = 0; k < olen; ) { long r = getrandom(out + k, olen - k, 0); if (r <= 0) break; k += (u32)r; } }
        else if (code >= 0x39000e && code <= 0x390022) { if (olen < ilen) return (NTSTATUS)0xC0000023; if (in && in != out) memmove(out, in, ilen); u64 x = 0x9e3779b97f4a7c15ull; for (u32 k = 0; k < ilen; k++) { x ^= x << 13; x ^= x >> 7; x ^= x << 17; out[k] ^= (u8)(x >> 24); } olen = ilen; }
        else return (NTSTATUS)0xC0000010;
        if (iosb) { iosb[0] = 0; iosb[1] = olen; } return ST_OK; }
    if (IS("NtDeviceIoControlFile") && afd_isafd(h_get(A(0)))) { u32 ioc = (u32)A(5); if ((ioc >> 12) != 0x12) { put_iosb(A(4), 0, 0); return ST_OK; } return afd_ioctl(h_get(A(0)), A(1), A(2), A(3), A(4), ioc, (u8 *)A(6), (u32)A(7), (u8 *)A(8), (u32)A(9)); }
    if (IS("NtDeviceIoControlFile") && h_get(A(0)) && h_get(A(0))->type == H_OTHER && !strncasecmp(h_get(A(0))->path, "\\Device\\Tcp", 11)) {
        /* tcpip TDI (iphlpapi/nsi interface enumeration): IOCTL_TCP_QUERY_INFORMATION_EX 0x120003, see tdi_query */
        u32 code = (u32)A(5); u64 *iosb = (u64 *)A(4); if (code == 0x128004) { if (iosb) { iosb[0] = 0; iosb[1] = 0; } return ST_OK; }   /* TCP_SET_INFORMATION_EX (wshtcpip socket options): accept, the host socket owns them */
        if (code != 0x120003) { if (getenv("NT_UNIMPL")) fprintf(stderr, "[unimpl] \\Device\\Tcp ioctl %#x\n", code); return (NTSTATUS)0xC0000010; }
        u32 need = 0; int n = tdi_query((u8 *)A(6), (u32)A(7), (u8 *)A(8), (u32)A(9), &need);
        if (n < 0) { if (getenv("NT_UNIMPL") && A(7) >= 20) { u32 *q = (u32 *)A(6); fprintf(stderr, "[unimpl] tdi_query ent=%#x inst=%u cls=%#x id=%#x\n", q[0], q[1], q[2], q[4]); } if (iosb) { iosb[0] = 0xC000000D; iosb[1] = 0; } return (NTSTATUS)0xC000000D; }
        /* Too small a buffer is still success, with the size needed, as LiberNT's tcpip.sys answers (info.c InfoCopyOut): the pinned
           release's tdilib asks the size with no buffer and gives up on any failure status (wshtcpip then failed every bind). */
        if (iosb) { iosb[0] = ST_OK; iosb[1] = need > (u32)n ? need : (u32)n; } return ST_OK; }
    if (IS("NtDeviceIoControlFile")) { u64 *iosb = (u64 *)A(4); u64 info = 0; NTSTATUS st; if (cam_kind_of(h_get(A(0)))) { st = cam_ioctl(h_get(A(0)), (u32)A(5), (u8 *)A(6), (u32)A(7), (u8 *)A(8), (u32)A(9), &info); struct handle *ce = A(1) ? h_get(A(1)) : NULL; if (ce && ce->type == H_EVENT && ((u32)st >> 30) != 3) { *ev_sig(ce) = 1; ntk_kick(ev_sig(ce)); } } else if (aud_kind_of(h_get(A(0)))) st = aud_ioctl(h_get(A(0)), A(1), A(4), (u32)A(5), (u8 *)A(6), (u32)A(7), (u8 *)A(8), (u32)A(9), &info); else if (!idev_ioctl(h_get(A(0)), (u32)A(5), (u8 *)A(8), (u32)A(9), &info, &st)) st = console_ioctl(A(0), (u32)A(5), (u8 *)A(6), (u32)A(7), (u8 *)A(8), (u32)A(9), &info);
        if (st != ST_NOTIMPL && iosb) { *(i32 *)iosb = (i32)st; iosb[1] = info; } return st; }
    if (IS("NtFsControlFile") && (u32)A(5) == 0x900a8) { put_iosb(A(4),0xC0000275,0); return 0xC0000275; }
    if (IS("NtTerminateProcess")) { struct handle *th = h_get(A(0)); if (th && th != &htab[MAXH-1] && th->type == H_PROCESS) { if (th->pid > 0 && !th->exited) { kill(th->pid, SIGKILL); th->exited = 1; th->exit_status = (u32)A(1); } return ST_OK; } if (A(0) == 0) { ut_terminate_others((u32)A(1)); return ST_OK; } if (child_mode && ctl_fd >= 0) { u32 xs = (u32)A(1); write(ctl_fd, &xs, 4); } if (trace || getenv("NT_EXITTRACE")) { fprintf(stderr, "[exit] pid=%d child=%d NtTerminateProcess status=%#x\n", (int)getpid(), child_mode, (u32)A(1)); if (getenv("NT_EXITTRACE")) for (unsigned k = sring_n > 128 ? sring_n - 128 : 0; k < sring_n; k++) { struct sring *e = &sring[k & 127]; fprintf(stderr, "   [last %d] %s(%#lx,%#lx,%#lx,%#lx) = %#x\n", e->tid, e->name, e->a0, e->a1, e->a2, e->a3, e->st); } if (getenv("NT_EXITTRACE")) { exit_bt32(); stackon_dump((const u8 *)"exit\n", 5); } } ntk_w32_process_exit(); jobs_on_exit(); dpend_flush(); reg_save(); ntk_fb_dump(); fflush(NULL); _exit((int)A(1)); }
    if (IS("NtTerminateThread")) { if (trace) fprintf(stderr, "[exit] NtTerminateThread\n"); _exit(0); }
    if (IS("NtCallbackReturn")) return ntk_cb_return(A(0), A(1), (NTSTATUS)A(2));
    if (IS("NtContinue")) {
        u8 *ctx = (u8 *)A(0);
        r[REG_RAX] = *(u64 *)(ctx + 0x78); r[REG_RCX] = *(u64 *)(ctx + 0x80); r[REG_RDX] = *(u64 *)(ctx + 0x88);
        r[REG_RBX] = *(u64 *)(ctx + 0x90); r[REG_RSP] = *(u64 *)(ctx + 0x98); r[REG_RBP] = *(u64 *)(ctx + 0xa0);
        r[REG_RSI] = *(u64 *)(ctx + 0xa8); r[REG_RDI] = *(u64 *)(ctx + 0xb0);
        r[REG_R8] = *(u64 *)(ctx + 0xb8); r[REG_R9] = *(u64 *)(ctx + 0xc0); r[REG_R10] = *(u64 *)(ctx + 0xc8); r[REG_R11] = *(u64 *)(ctx + 0xd0);
        r[REG_R12] = *(u64 *)(ctx + 0xd8); r[REG_R13] = *(u64 *)(ctx + 0xe0); r[REG_R14] = *(u64 *)(ctx + 0xe8); r[REG_R15] = *(u64 *)(ctx + 0xf0);
        r[REG_RIP] = *(u64 *)(ctx + 0xf8);
        if (uc->uc_mcontext.fpregs && (*(u32 *)(ctx + 0x30) & 0x8)) for (int xi = 0; xi < 16; xi++) memcpy(&uc->uc_mcontext.fpregs->_xmm[xi], ctx + 0x1a0 + xi * 16, 16);
        { static u64 ustart_addr; if (!ustart_addr) ustart_addr = (u64)find_export(ntdll_img, "RtlUserThreadStart"); if (r[REG_RIP] == ustart_addr) { if ((r[REG_RSP] & 0xf) == 0) r[REG_RSP] -= 0x28;
            *(u64 *)r[REG_RSP] = 0; } }   /* RtlUserThreadStart's return slot ends every stack walk; the loader's frames left stale data there (Chromium's walk faulted in RtlVirtualUnwind) */
        r[REG_EFL] = *(u32 *)(ctx + 0x44);
        if (ns_depth) { ns_rec(r, 2); if (ns_sticky && ns_sb4) { ns_sticky = 0; ns_stop("continue-after-setb4"); } else if (--ns_depth > 0) r[REG_EFL] |= 0x100; else ns_stop("continue"); }
        if ((u8)A(1) && nuapc) apc_deliver(r, uc);   /* TestAlert: KiUserApcDispatcher's NtContinue(ctx, TRUE) runs the next queued APC */
        return (NTSTATUS)0x7fffffff; /* sentinel: registers fully set */
    }
    if (IS("NtAllocateVirtualMemoryEx")) { /* (proc, *base, *size, type, prot, ext, n): same as NtAllocateVirtualMemory without zero-bits; extended params (alignment, numa) ignored */
        struct handle *ph = h_get(A(0)); if (ph && ph != &htab[MAXH-1] && ph->type == H_PROCESS) return ST_NOTIMPL;
        u64 lim = 0; u8 *ext = (u8 *)A(5);
        for (u32 k = 0; ext && k < (u32)A(6); k++) if ((*(u64 *)(ext + k * 16) & 0xff) == 1 /*MemExtendedParameterAddressRequirements*/ && *(u64 *)(ext + k * 16 + 8)) {
            u64 hi = *(u64 *)(*(u64 *)(ext + k * 16 + 8) + 8); if (hi) lim = hi + 1; }
        u32 o = 0; vm_limit = lim; NTSTATUS rs = vm_op('A', (u64 *)A(1), (u64 *)A(2), (u32)A(3), (u32)A(4), &o); vm_limit = 0; return rs;
    }
    if (IS("NtAllocateVirtualMemory") || IS("NtFreeVirtualMemory") || IS("NtProtectVirtualMemory")) {
        int op = IS("NtAllocateVirtualMemory") ? 'A' : IS("NtFreeVirtualMemory") ? 'F' : 'P';
        struct handle *ph = h_get(A(0));
        u64 *pbase = (u64 *)A(1), *psize = (u64 *)(op == 'A' ? A(3) : A(2));
        u32 a1 = op == 'A' ? (u32)A(4) : (u32)A(3), a2 = op == 'A' ? (u32)A(5) : 0; u32 *old = op == 'P' ? (u32 *)A(4) : NULL;
        if (ph && ph != &htab[MAXH-1] && ph->type == H_PROCESS) {
            struct { char c; u64 base, size; u32 a, b; u64 zb; } __attribute__((packed)) cmd = { (char)op, *pbase, *psize, a1, a2, op == 'A' ? A(2) : 0 };
            struct { i32 st; u64 base, size; u32 old; } __attribute__((packed)) rep;
            if (write(ph->ctl, &cmd, sizeof cmd) != sizeof cmd || read(ph->ctl, &rep, sizeof rep) != sizeof rep) return ST_INVALID_HANDLE;
            *pbase = rep.base; *psize = rep.size; if (old) *old = rep.old; return rep.st;
        }
        if (op == 'F' && getenv("NT_VMLOG")) { u64 rsp = c->r[REG_RSP], b = *pbase, s = *psize; u64 sl = user_sl, st = user_sb; if ((rsp >= (b & ~0xfffull) && rsp < b + s) || (b < st && b + (s ? s : 1) > sl)) {
            fprintf(stderr, "[vm] FREE OVER LIVE STACK base=%#lx size=%#lx type=%#x rsp=%#lx stackbase=%#llx stacklimit=%#llx teb1478=%#llx rbx=%#llx rbp=%#llx rsi=%#llx rdi=%#llx r12=%#llx r13=%#llx r14=%#llx r15=%#llx\n", b, s, a1, rsp,
                (unsigned long long)user_sb, (unsigned long long)user_sl, *(unsigned long long *)(teb + 0x1478), (unsigned long long)c->r[REG_RBX], (unsigned long long)c->r[REG_RBP], (unsigned long long)c->r[REG_RSI], (unsigned long long)c->r[REG_RDI], (unsigned long long)c->r[REG_R12], (unsigned long long)c->r[REG_R13], (unsigned long long)c->r[REG_R14], (unsigned long long)c->r[REG_R15]);
            u64 *sp = (u64 *)rsp; for (int i = 0; i < 1024 && (u64)(sp + i) < user_sb; i++) { u64 off; const char *m = mod_for(sp[i], &off); if (strcmp(m, "?")) fprintf(stderr, "   [rsp+%#x] %s+%#llx\n", i * 8, m, (unsigned long long)off); } } }
        if (op == 'F') { /* never decommit/release the caller's live NT stack frames [rsp page, StackBase): the guest would return into zero-filled memory (seen: an
                            intermittent MEM_DECOMMIT of [StackBase-0x1f000, StackBase) from ntdll's heap decommit path during kernel32 init). Windows would fault too, so refuse loudly. */
            u64 rsp = c->r[REG_RSP], sb = user_sb, sl = user_sl, b = *pbase & ~0xfffull, e = (*pbase + *psize + 0xfff) & ~0xfffull;
            if (!*psize) e = b + 0x1000;
            if (rsp >= sl && rsp < sb && b < sb && e > (rsp & ~0xfffull)) {
                fprintf(stderr, "[vm pid=%d] refused NtFreeVirtualMemory(%#lx,%#lx,%#x) over live stack rsp=%#lx stack=%#lx..%#lx\n", (int)getpid(), *pbase, *psize, a1, rsp, sl, sb);
                return ST_INVALID_PARAM;
            }
        }
        if (op == 'F' && getenv("NT_VMSTK")) vmstk_check(*pbase, *psize, a1, c->r[REG_RSP]);   /* debug: a free over another live thread's stack */
        u64 vb0 = *pbase, vs0 = *psize;
        u32 o = 0; if (op == 'A') { vm_limit = zero_bits_limit(A(2)); if (wow64 && (exe_pe.chars & 0x20) && A(2) == 0x7fffffffull && !*pbase) vm_limit = 0; /* the wow64 thunk's default ZeroBits, not an app request: an LAA process may use 2..4GB */ } NTSTATUS rs = vm_op(op, pbase, psize, a1, a2, &o); vm_limit = 0; if (old) *old = o;
        { static u64 vw = 1; if (vw == 1) vw = getenv("NT_VMWATCH") ? strtoull(getenv("NT_VMWATCH"), 0, 16) : 0;   /* debug: every VM op whose range covers one address, with the 32-bit caller chain */
          if (vw && ((vw >= vb0 && vw < vb0 + (vs0 ? vs0 : 1)) || (vw >= *pbase && vw < *pbase + *psize) || (op == 'F' && vb0 == vw))) { u8 *cpu = wow_cpu_of(teb); u64 tt; __asm__ volatile("movq %%gs:0x48, %0" : "=r"(tt));
              fprintf(stderr, "[vmw] tid=%u %c in=%#llx/%#llx out=%#llx/%#llx t=%#x p=%#x st=%#x |", (u32)tt, op, (unsigned long long)vb0, (unsigned long long)vs0, (unsigned long long)*pbase, (unsigned long long)*psize, a1, a2, rs);
              if (cpu) { u32 esp = *(u32 *)(cpu + 4 + 0xc4); int hits = 0; for (int k = 0; k < 1024 && hits < 16; k++) { u32 w; if (!mem_readable((void *)(u64)(esp + 4 * k), 4)) break; w = *(u32 *)(u64)(esp + 4 * k); if ((w >= 0x401000 && w < 0xa00000) || (w >= 0xf00000 && w < 0x1000000) || (w >= 0x1000000 && w < 0x2000000) || (w >= 0x10000000 && w < 0x10100000)) { fprintf(stderr, " %#x", w); hits++; } } }
              fputc('\n', stderr); } }
        return rs;
    }
    if (IS("NtQueryVirtualMemory")) {
        u64 addr = A(1); u32 cls = (u32)A(2); u8 *buf = (u8 *)A(3); u64 len = A(4); u64 *ret = (u64 *)A(5);
        if (cls != 0) return ST_INVALID_PARAM;
        if (len < 0x30) return ST_INFO_LEN;
        static int qvmdbg = -1; if (qvmdbg < 0) qvmdbg = !getenv("NT_QVMDBG") ? 0 : !strcmp(getenv("NT_QVMDBG"), "all") ? 2 : 1;
        { static int qn; if (qvmdbg && ++qn % 3000 == 0) { u64 *sp = (u64 *)c->r[REG_RSP]; fprintf(stderr, "[qvm] #%d addr=%#lx\n", qn, addr); for (int i = 0; i < 400; i++) { u64 off; const char *m = mod_for(sp[i], &off); if (strcmp(m, "?")) fprintf(stderr, "   [rsp+%#x] %s+%#llx\n", i * 8, m, (unsigned long long)off); } } }
        struct handle *qh = h_get(A(0)); int foreign = qh && qh != &htab[MAXH-1] && qh->type == H_PROCESS; char mpath[40] = "/proc/self/maps";
        if (foreign) snprintf(mpath, sizeof mpath, "/proc/%d/maps", (int)qh->pid);   /* other ntlayer process (sandbox broker probing its child): read its host mappings */
        u64 page = addr & ~0xfffull, rs = 0, re = 0, nextstart = ~0ull; char perm[8] = ""; int found = 0;
        int resv_none = 0;   /* tracked page that is PROT_NONE on the host: reserved-only or decommitted -> report MEM_RESERVE */
        for (int i = 0; i < (foreign ? 0 : nresv); i++) if (page >= resvs[i].base && page < resvs[i].base + resvs[i].size) { found = 1; rs = resvs[i].base; re = resvs[i].base + resvs[i].size; snprintf(perm, sizeof perm, "rw-");
            /* RegionSize = run of pages with the same host protection, clipped to the reservation (Windows: same state and protection) */
            u64 ce = 0; char cp[8] = ""; FILE *f = NULL;
            { u64 st, en, fl; int q = pmq_find(page, 0, &st, &en, &fl);
              if (q == 1) { ce = en; pmq_perm(fl, cp); char np[8]; while (pmq_find(ce, 1, &st, &en, &fl) == 1 && st == ce && !strcmp(pmq_perm(fl, np), cp)) ce = en; }
              else if (q < 0) f = fopen("/proc/self/maps", "r"); }
            if (f) { char ln[512]; while (fgets(ln, sizeof ln, f)) { u64 st, en; char pm[8]; if (sscanf(ln, "%lx-%lx %7s", &st, &en, pm) != 3) continue;
                if (!ce && page >= st && page < en) { ce = en; snprintf(cp, sizeof cp, "%s", pm); }
                else if (ce && st == ce && !strcmp(pm, cp)) ce = en;
                else if (ce) break; } fclose(f); }
            if (ce) { if (ce < re) re = ce; if (cp[0] != 'r') resv_none = 1; else snprintf(perm, sizeof perm, "%.3s", cp); }
            break; }
        if (!found) {
            FILE *f = NULL; char ln[512]; int mrg_done = 0; u64 st, en, fl; int q = foreign ? -1 : pmq_find(page, 1, &st, &en, &fl);
            if (q == 1 && st > page) nextstart = st;
            else if (q == 1) { found = 1; rs = st; re = en; pmq_perm(fl, perm); char np[8];
                while (pmq_find(re, 1, &st, &en, &fl) == 1 && st == re && !strcmp(pmq_perm(fl, np), perm) && !resv_contains(st, st + 1)) re = en; }
            if (q < 0) f = fopen(mpath, "r");
            if (!f && foreign) return ST_INVALID_HANDLE;
            if (f) { while (fgets(ln, sizeof ln, f)) { u64 st, en; char pm[8]; if (sscanf(ln, "%lx-%lx %7s", &st, &en, pm) != 3) continue;
                if (!found && page >= st && page < en) { found = 1; rs = st; re = en; snprintf(perm, sizeof perm, "%s", pm); }
                else if (found && st == re && !strcmp(pm, perm) && !mrg_done && !resv_contains(st, st + 1)) re = en;   /* merge adjacent same-protection mappings, but never into a tracked allocation (the kernel merges neighbouring anonymous VMAs) */
                else if (found) mrg_done = 1;
                else if (!found && st > page && nextstart == ~0ull) nextstart = st; } fclose(f); }
        }
        memset(buf, 0, 0x30);
        if (found) {
            u32 prot = perm[0] != 'r' ? 1 : perm[2] == 'x' ? (perm[1] == 'w' ? 0x40 : 0x20) : (perm[1] == 'w' ? 4 : 2);
            u64 off; const char *mn = foreign ? "?" : mod_for(page, &off); u32 type = strcmp(mn, "?") ? 0x1000000 : 0x20000;
            u32 aprot = prot;
            /* an image view is one allocation, as on NT: AllocationBase = the image base and AllocationProtect = PAGE_EXECUTE_WRITECOPY for every
               region of it, and no region runs past SizeOfImage (NT_QVMOLD: the old per-host-mapping values) */
            if (type == 0x1000000 && !getenv("NT_QVMOLD")) { u64 mb = page - off, me = 0; for (int i = 0; i < nmods; i++) if (mods[i].base == mb) { me = mb + mods[i].size; break; }
                rs = mb; aprot = 0x80; if (me && re > me) re = me; }
            *(u64 *)buf = page; *(u64 *)(buf + 8) = rs; *(u32 *)(buf + 0x10) = aprot; *(u64 *)(buf + 0x18) = re - page; *(u32 *)(buf + 0x20) = 0x1000; *(u32 *)(buf + 0x24) = prot; *(u32 *)(buf + 0x28) = type;
            if (resv_none) { *(u32 *)(buf + 0x10) = 4; *(u32 *)(buf + 0x20) = 0x2000; *(u32 *)(buf + 0x24) = 0; }   /* MEM_RESERVE, Protect 0 */
        } else {
            u64 end = nextstart == ~0ull ? 0x7ffffffe0000ull : nextstart;
            *(u64 *)buf = page; *(u64 *)(buf + 8) = 0; *(u64 *)(buf + 0x18) = end > page ? end - page : 0x1000; *(u32 *)(buf + 0x20) = 0x10000; *(u32 *)(buf + 0x24) = 1;
        }
        if (qvmdbg) { static int qd; ++qd; if ((qd > 200 && qd < 240) || qvmdbg == 2) fprintf(stderr, "[qvm] %#lx -> base=%#lx size=%#lx state=%#x\n", addr, *(u64*)(buf+8), *(u64*)(buf+0x18), *(u32*)(buf+0x20)); }
        if (ret) *ret = 0x30;
        return ST_OK;
    }
    if (IS("NtQuerySystemTime")) { *(u64 *)A(0) = filetime_now(); return ST_OK; }
    if (IS("NtQueryPerformanceCounter")) {
        *(u64 *)A(0) = qpc_now(); if (A(1)) *(u64 *)A(1) = 10000000; return ST_OK;
    }
    if (IS("NtQueryInformationProcess")) {
        { struct handle *ph = h_get(A(0)); if (ph && ph != &htab[MAXH-1] && ph->type == H_PROCESS && (u32)A(1) == 0) { u8 *b = (u8 *)A(2); if ((u32)A(3) < 48) return ST_INFO_LEN; { int64_t z = 0; if (!ph->exited) ctl_fd_parent_wait(ph, &z); } memset(b, 0, 48); *(u32 *)b = ph->exit_status; *(u64 *)(b + 8) = ph->child_peb; *(u64 *)(b + 0x10) = topo_mask(); *(u64 *)(b + 0x20) = NTID(ph->pid); if (A(4)) *(u32 *)A(4) = 48; return ST_OK; } }
        u32 cls = (u32)A(1); u8 *buf = (u8 *)A(2); u32 len = (u32)A(3); u32 *ret = (u32 *)A(4);
        if (cls == 27 || cls == 43) { /* ProcessImageFileName (\Device\HarddiskVolume1\..) / ProcessImageFileNameWin32 (C:\..): UNICODE_STRING + chars */
            char img[600] = ""; struct handle *ph = h_get(A(0));
            if (ph && ph != &htab[MAXH-1] && ph->type == H_PROCESS) { if (ph->pid <= 0 || !peer_proc_image(ph->pid, img, sizeof img, NULL)) return ST_ACCESS_DENIED; }
            else { u8 *pp = *(u8 **)(peb + 0x20); u16 il = pp ? *(u16 *)(pp + 0x60) : 0; u16 *iw = pp ? *(u16 **)(pp + 0x68) : NULL; u32 k = 0; for (; iw && k < il / 2 && k < sizeof img - 1; k++) img[k] = (char)iw[k]; img[k] = 0; }
            const char *s = img; if (!strncmp(s, "\\??\\", 4)) s += 4; char full[660];
            if (cls == 27) nt_device_path(s, full, sizeof full); else snprintf(full, sizeof full, "%s", s);
            u32 n = strlen(full), need = 16 + n * 2 + 2; if (ret) *ret = need; if (len < need) return ST_INFO_LEN;
            memset(buf, 0, 16); u16 *w = (u16 *)(buf + 16); for (u32 k = 0; k < n; k++) w[k] = (u8)full[k]; w[n] = 0;
            *(u16 *)buf = n * 2; *(u16 *)(buf + 2) = n * 2 + 2; *(u64 *)(buf + 8) = (u64)w; return ST_OK; }
        if (cls == 0) { if (len < 48) return ST_INFO_LEN; memset(buf, 0, 48); *(u64 *)(buf + 8) = (u64)peb; *(u64 *)(buf + 0x10) = topo_mask(); *(u64 *)(buf + 32) = NTID(getpid()); if (ret) *ret = 48; return ST_OK; }
        if (cls == 1) { /* ProcessQuotaLimits: QUOTA_LIMITS {Paged, NonPaged, MinWS, MaxWS, PagefileLimit : SIZE_T; TimeLimit : LARGE_INTEGER} = no limits */
            if (len < 48) return ST_INFO_LEN; memset(buf, 0xff, 48); *(u64 *)(buf + 16) = 0; if (ret) *ret = 48; return ST_OK; }
        if (cls == 3) { /* ProcessVmCounters: VM_COUNTERS (11 SIZE_T): virtual size, working set, pagefile usage from /proc/self/statm */
            if (len < 88) return ST_INFO_LEN; memset(buf, 0, len < 128 ? len : 128); u64 vsz = 0, rss = 0; FILE *sf = fopen("/proc/self/statm", "r"); if (sf) { fscanf(sf, "%lu %lu", &vsz, &rss); fclose(sf); } vsz *= 4096; rss *= 4096;
            *(u64 *)buf = vsz; *(u64 *)(buf + 8) = vsz; *(u64 *)(buf + 24) = rss; *(u64 *)(buf + 32) = rss; *(u64 *)(buf + 72) = rss; *(u64 *)(buf + 80) = rss; if (ret) *ret = 88; return ST_OK; }
        if (cls == 23) { /* ProcessDeviceMap (query): {ULONG DriveMap; UCHAR DriveType[32]} - GetLogicalDrives, GetDriveType's fast path, the shell's This PC */
            if (len < 36) return ST_INFO_LEN; drv_load(); memset(buf, 0, 36); *(u32 *)buf = drv_mask; for (int i = 0; i < 26; i++) if (drv_mask & 1u << i) buf[4 + i] = 3;   /* DRIVE_FIXED */
            if (ret) *ret = 36; return ST_OK; }
        if (cls == 4) { /* ProcessTimes: KERNEL_USER_TIMES {CreateTime, ExitTime, KernelTime, UserTime}. Unimplemented, GetProcessTimes
                           failed and Wow.exe's crash report read "App Up Time: 20780 days". CreateTime = boot time (btime) + starttime ticks. */
            if (len < 32) return ST_INFO_LEN; struct handle *ph = h_get(A(0)); int pid = ph && ph != &htab[MAXH-1] && ph->type == H_PROCESS && ph->pid > 0 ? ph->pid : getpid();
            u64 btime = 0, st0 = 0, ut = 0, kt = 0; long hz = sysconf(_SC_CLK_TCK); char pth[64], sb[1024]; FILE *f = fopen("/proc/stat", "r");
            if (f) { char ln[256]; while (fgets(ln, sizeof ln, f)) if (!strncmp(ln, "btime ", 6)) { btime = strtoull(ln + 6, 0, 10); break; } fclose(f); }
            snprintf(pth, sizeof pth, "/proc/%d/stat", pid); f = fopen(pth, "r");
            if (f) { size_t n = fread(sb, 1, sizeof sb - 1, f); sb[n] = 0; fclose(f); char *p = strrchr(sb, ')'); if (p) { int fld = 2; for (p++; *p && fld < 22; p++) if (*p == ' ') { fld++; if (fld == 14) ut = strtoull(p + 1, 0, 10); if (fld == 15) kt = strtoull(p + 1, 0, 10); if (fld == 22) st0 = strtoull(p + 1, 0, 10); } } }
            memset(buf, 0, 32); struct timespec cts = { (time_t)(btime + st0 / hz), (long)(st0 % hz) * (1000000000L / hz) };
            *(u64 *)buf = nt_time(cts); *(u64 *)(buf + 16) = kt * (10000000ull / hz); *(u64 *)(buf + 24) = ut * (10000000ull / hz); if (ret) *ret = 32; return ST_OK; }
        if (cls == 38) { /* ProcessCycleTime: PROCESS_CYCLE_TIME_INFORMATION {AccumulatedCycles, CurrentCycleCount} (QueryProcessCycleTime). Chromium's browser
                           process asks for its own and aborts on failure. No cycle counter is reachable per process: CPU time at a nominal 3 GHz. */
            if (len < 16) return ST_INFO_LEN; struct handle *ph = h_get(A(0)); int pid = ph && ph != &htab[MAXH-1] && ph->type == H_PROCESS && ph->pid > 0 ? ph->pid : getpid(); u64 ns = 0;
            if (pid == getpid()) { struct timespec ts; if (!clock_gettime(CLOCK_PROCESS_CPUTIME_ID, &ts)) ns = (u64)ts.tv_sec * 1000000000ull + ts.tv_nsec; }
            else { char pth[64], sb[1024]; u64 ut = 0, kt = 0; long hz = sysconf(_SC_CLK_TCK); snprintf(pth, sizeof pth, "/proc/%d/stat", pid); FILE *f = fopen(pth, "r");
                size_t n = f ? fread(sb, 1, sizeof sb - 1, f) : 0; sb[n] = 0; if (f) fclose(f);   /* exited and reaped: Windows still answers; failing here CHECK-crashed the WebView2 browser */
                char *p = strrchr(sb, ')'); if (p) { int fld = 2; for (p++; *p && fld < 15; p++) if (*p == ' ') { fld++; if (fld == 14) ut = strtoull(p + 1, 0, 10); if (fld == 15) kt = strtoull(p + 1, 0, 10); } }
                ns = (ut + kt) * (1000000000ull / hz); }
            ((u64 *)buf)[0] = ((u64 *)buf)[1] = ns * 3; if (ret) *ret = 16; return ST_OK; }
        if (cls == 36) { if (len < 4) return ST_INFO_LEN; *(u32 *)buf = 0x5eed1234; if (ret) *ret = 4; return ST_OK; }
        if (cls == 26) { if (len < 8) return ST_INFO_LEN; { struct handle *ph = h_get(A(0)); *(u64 *)buf = ph && ph != &htab[MAXH-1] && ph->type == H_PROCESS && ph->pid > 0 ? ph->child_peb32 : (u64)peb32; } if (ret) *ret = 8; return ST_OK; }   /* ProcessWow64Information: the PEB32 */
        if (cls == 29) { *(u32 *)buf = 0; if (ret) *ret = 4; return ST_OK; }
        if (cls == 20 || cls == 58) { /* ProcessHandleCount / ProcessHandleTable (ULONG handle values): the sandbox's HandleCloserAgent (LowerToken)
                                          enumerates handles this way; an empty/failed table made content children exit with SBOX_FATAL_CLOSEHANDLES (7010) */
            if (fdsock_in >= 0) drain_injected(); u32 cnt = 0; H_EACH(i, 1) if (htab[i].type != H_NONE && htab[i].type != H_RESV) { if (cls == 58 && (cnt + 1) * 4 <= len) ((u32 *)buf)[cnt] = (u32)I2H(i); cnt++; }
            if (cls == 20) { if (len < 4) return ST_INFO_LEN; *(u32 *)buf = cnt; if (ret) *ret = 4; return ST_OK; }
            if (ret) *ret = cnt * 4; return cnt * 4 > len ? ST_INFO_LEN : ST_OK; }
        /* anti-debug probes must read "no debugger" exactly as Windows reports it: ProcessDebugPort (7) is a pointer-sized port (writing only
           4 bytes would leave stack garbage in the high half, read as an attached debugger), ProcessDebugObjectHandle (30) fails with
           STATUS_PORT_NOT_SET, ProcessDebugFlags (31) is NoDebugInherit = 1 */
        if (cls == 7) { if (len != 8) return ST_INFO_LEN; *(u64 *)buf = 0; if (ret) *ret = 8; return ST_OK; }
        if (cls == 30) { if (len != 8) return ST_INFO_LEN; *(u64 *)buf = 0; if (ret) *ret = 8; return (NTSTATUS)0xC0000353; }
        if (cls == 31) { if (len != 4) return ST_INFO_LEN; *(u32 *)buf = 1; if (ret) *ret = 4; return ST_OK; }
        if (cls == 52) { /* ProcessMitigationPolicy: {PROCESS_MITIGATION_POLICY Policy; union {DWORD Flags}} - in: Policy; out: no mitigations */
            if (len != 8) return ST_INFO_LEN; *(u32 *)(buf + 4) = 0; if (ret) *ret = 8; return ST_OK; }
        if (cls == 12 || cls == 34) { if (len >= 4) *(u32 *)buf = 0; if (ret) *ret = 4; return ST_OK; }
        if (cls == 14 || cls == 18) { if (len >= 8) *(u64 *)buf = 0; if (ret) *ret = 8; return ST_OK; }
        return ST_NOTIMPL;
    }
    if (IS("NtSetSystemInformation")) { u32 cls = (u32)A(0); if (cls == 26) return ntk_load_gdi((u8 *)A(1)); return ST_OK; }
    /* ThreadNameInformation (38): {UNICODE_STRING ThreadName; WCHAR data[]}. Set/GetThreadDescription. A query too small for the
       record must fail with STATUS_BUFFER_TOO_SMALL and the needed size: kernel32!GetThreadDescription only allocates on that status,
       and on STATUS_SUCCESS returns HRESULT 0x10000000 (a success) with a NULL string, which Wow.exe then reads (+0x2484d3). */
    if ((IS("NtQueryInformationThread") || IS("NtSetInformationThread")) && (u32)c->a[1] == 38) {
        static struct { u32 tid; u16 len; u16 s[255]; } tn[512]; static pthread_mutex_t tnl = PTHREAD_MUTEX_INITIALIZER;
        u32 tid = (i64)c->a[0] == -2 ? *(u32 *)(teb + 0x48) : ut_tid_of_handle(c->a[0]); u8 *buf = (u8 *)c->a[2]; u32 len = (u32)c->a[3];
        pthread_mutex_lock(&tnl); int k = -1, fr = -1; for (int i = 0; i < 512; i++) { if (tid && tn[i].tid == tid) { k = i; break; } if (fr < 0 && !tn[i].tid) fr = i; }
        NTSTATUS st = ST_OK;
        if (IS("NtSetInformationThread")) {
            if (len < 16 || !buf) st = ST_INFO_LEN;
            else { u16 n = *(u16 *)buf / 2; u16 *src = *(u16 **)(buf + 8); if (n > 255) n = 255; if (k < 0) k = fr;
                if (k >= 0 && tid) { tn[k].tid = tid; tn[k].len = n; if (n && src) memcpy(tn[k].s, src, n * 2); else tn[k].len = 0; } }
        } else {
            u32 n = k >= 0 ? tn[k].len : 0, need = 16 + n * 2; if (c->a[4]) *(u32 *)c->a[4] = need;
            if (len < need || !buf) st = ST_BUF_TOO_SMALL;
            else { *(u16 *)buf = *(u16 *)(buf + 2) = (u16)(n * 2); *(u32 *)(buf + 4) = 0; *(u64 *)(buf + 8) = n ? (u64)(buf + 16) : 0; if (n) memcpy(buf + 16, tn[k].s, n * 2); }
        }
        pthread_mutex_unlock(&tnl); return st; }
    if (IS("NtSetInformationThread") && (u32)c->a[1] == 5) { int on = c->a[2] && ((u32)c->a[3] == 4 ? *(u32 *)c->a[2] : *(u64 *)c->a[2]) != 0; if ((i64)c->a[0] == -2) { self_imptoken = on; return ST_OK; } struct handle *t = h_get(c->a[0]); if (t && t->type == H_THREAD) t->imptoken = on; return ST_OK; } /* ThreadImpersonationToken on another thread (sandbox initial token): remembered so NtOpenThreadToken can confirm it */
    if (IS("NtImpersonateThread") || IS("NtImpersonateAnonymousToken")) { if ((i64)c->a[0] == -2) self_imptoken = 1; else { struct handle *t = h_get(c->a[0]); if (t && t->type == H_THREAD) t->imptoken = 1; } return ST_OK; }   /* the target thread now has an impersonation token */
    if (IS("NtSetInformationProcess") || IS("NtSetInformationThread") || IS("NtSetInformationObject")) return ST_OK;
    if (IS("NtQueryInformationThread")) {
        u32 cls = (u32)A(1); u8 *buf = (u8 *)A(2); u32 len = (u32)A(3); u32 *ret = (u32 *)A(4);
        if (cls == 0 && len >= 48) { memset(buf, 0, 48); *(u64 *)(buf + 8) = (u64)teb; *(u64 *)(buf + 16) = NTID(getpid()); *(u64 *)(buf + 24) = *(u64 *)(teb + 0x48); *(u64 *)(buf + 0x20) = topo_mask(); if (ret) *ret = 48; return ST_OK; }
        if (len >= 8) memset(buf, 0, len < 16 ? len : 16);
        if (ret) *ret = len < 8 ? len : 8; return ST_OK;
    }
    if (IS("NtQuerySystemInformationEx") && (u32)A(0) == 0x6b) {   /* SystemLogicalProcessorAndGroupInformation: input is the LOGICAL_PROCESSOR_RELATIONSHIP */
        if (!A(1) || (u32)A(2) < 4) return ST_INVALID_PARAM; u32 rel = *(u32 *)A(1); if (rel > 7 && rel != 0xffff) return ST_INVALID_PARAM;
        return topo_query_ex(rel, (u8 *)A(3), (u32)A(4), (u32 *)A(5)); }
    if (IS("NtQuerySystemInformationEx") && ((u32)A(0) == 181 || (u32)A(0) == 230)) {   /* SystemSupportedProcessorArchitectures(2), 230 is what IsWow64GuestMachineSupported/GetMachineTypeAttributes ask (Inno Setup refuses to run without it): {Machine:16, KernelMode, UserMode, Native, Process, WoW64Container} */
        u32 *o = (u32 *)A(3); u32 len = (u32)A(4); if (len < 12) return ST_INFO_LEN;
        o[0] = 0x8664 | 1u << 16 | 1u << 17 | 1u << 18 | (wow64 ? 0 : 1u << 19); o[1] = 0x14c | 1u << 17 | 1u << 20 | (wow64 ? 1u << 19 : 0); o[2] = 0;
        if (A(5)) *(u32 *)A(5) = 12; return ST_OK; }
    if (IS("NtQuerySystemInformation")) {
        u32 cls = (u32)A(0); u8 *buf = (u8 *)A(1); u32 len = (u32)A(2); u32 *ret = (u32 *)A(3);
        if (cls == 0) {   /* SystemBasicInformation (x64: 0x40 bytes) */
            if (len < 0x40) return ST_INFO_LEN; memset(buf, 0, 0x40); long np = topo_count(); u64 pages = (u64)sysconf(_SC_PHYS_PAGES);
            *(u32 *)(buf + 4) = 156250; *(u32 *)(buf + 8) = 4096; *(u32 *)(buf + 0xc) = (u32)pages; *(u32 *)(buf + 0x10) = 1; *(u32 *)(buf + 0x14) = (u32)pages; *(u32 *)(buf + 0x18) = 0x10000;
            *(u64 *)(buf + 0x20) = 0x10000; *(u64 *)(buf + 0x28) = 0x7FFFFFFEFFFFull; *(u64 *)(buf + 0x30) = np >= 64 ? ~0ull : ((1ull << np) - 1); buf[0x38] = (u8)np; if (ret) *ret = 0x40; return ST_OK; }
        if (cls == 1) {   /* SystemProcessorInformation: PROCESSOR_ARCHITECTURE_AMD64, level 6 */
            if (len < 12) return ST_INFO_LEN; memset(buf, 0, 12); long np = sysconf(_SC_NPROCESSORS_ONLN); *(u16 *)buf = 9; *(u16 *)(buf + 2) = 6; *(u16 *)(buf + 4) = 0x0a01; *(u16 *)(buf + 6) = (u16)(np > 0 ? np : 1); if (ret) *ret = 12; return ST_OK; }
        if (cls == 2) { /* SystemPerformanceInformation (0x138 bytes on x64): the page counters GlobalMemoryStatusEx reads */
            if (len < 0x138) return ST_INFO_LEN; memset(buf, 0, 0x138); u64 tot = (u64)sysconf(_SC_PHYS_PAGES), av = (u64)sysconf(_SC_AVPHYS_PAGES);
            *(u32 *)(buf + 0x2c) = (u32)av; *(u32 *)(buf + 0x30) = (u32)(tot - av); *(u32 *)(buf + 0x34) = (u32)tot * 2; *(u32 *)(buf + 0x38) = (u32)(tot - av); if (ret) *ret = 0x138; return ST_OK; }
        if (cls == 0x2c) {   /* SystemCurrentTimeZoneInformation: UTC, 172 bytes */
            if (len < 172) return ST_INFO_LEN; memset(buf, 0, 172); const char *nm = "UTC"; for (int i = 0; nm[i]; i++) { buf[4 + i * 2] = nm[i]; buf[4 + 20 + 16 + 4 + i * 2 - 0] = 0; }
            for (int i = 0; nm[i]; i++) buf[4 + 64 + 16 + 4 + i * 2] = nm[i]; if (ret) *ret = 172; return ST_OK; }
        if (cls == 0x3e) {   /* SystemEmulationBasicInformation: SystemBasicInformation as a 32-bit process sees it (wow64.dll reads HighestUserAddress) */
            if (len < 0x40) return ST_INFO_LEN; c->a[0] = 0; NTSTATUS s0 = do_syscall(name, c, uc); c->a[0] = 0x3e; if (s0) return s0;
            *(u64 *)(buf + 0x28) = 0x7ffeffff; *(u64 *)(buf + 0x30) = (u32)*(u64 *)(buf + 0x30); return ST_OK; }
        if (cls == 0x3f) {   /* SystemEmulationProcessorInformation: wow64 maps a 32-bit SystemProcessorInformation here; without it 32-bit GetSystemInfo returned all zeros (LLVM's JIT then got AllocationGranularity 0) */
            if (len < 12) return ST_INFO_LEN; memset(buf, 0, 12); long np = sysconf(_SC_NPROCESSORS_ONLN); *(u16 *)buf = 0; *(u16 *)(buf + 2) = 6; *(u16 *)(buf + 4) = 0x0a01; *(u16 *)(buf + 6) = (u16)(np > 0 ? (np > 32 ? 32 : np) : 1); if (ret) *ret = 12; return ST_OK; }
        if (cls == 0xc4 || cls == 0xc8) { if (len < 0x80) return ST_INFO_LEN; memset(buf, 0, 0x80); if (ret) *ret = 0x80; return ST_OK; }
        if (cls == 0x15 || cls == 0x62 || cls == 0xa4) { if (ret) *ret = 0; return ST_OK; }
        /* SystemRangeStartInformation: kernel32 reads it once into SystemRangeStart, and GlobalLock / GlobalSize treat any GMEM_FIXED pointer
           >= it as invalid. Left at 0, every fixed block failed to lock (user32's GetClipboardData copies clipboard data into one: pastes came out empty). */
        if (cls == 0x1c) {   /* SystemTimeAdjustmentInformation (GetSystemTimeAdjustment): {TimeAdjustment, TimeIncrement, Enable}; no adjustment, 15.625 ms tick */
            if (len < 12) return ST_INFO_LEN; *(u32 *)buf = 156250; *(u32 *)(buf + 4) = 156250; *(u32 *)(buf + 8) = 0; buf[8] = 1; if (ret) *ret = 12; return ST_OK; }
        if (cls == 0x49) return topo_query_legacy(buf, len, ret);   /* SystemLogicalProcessorInformation */
        if (cls == 0x32) { if (len < 8) return ST_INFO_LEN; *(u64 *)buf = 0xFFFF800000000000ull; if (ret) *ret = 8; return ST_OK; }
        return ST_NOTIMPL;
    }
    if (IS("NtCreateDirectoryObject") || IS("NtOpenDirectoryObject")) {
        static char dirs[64][160] = { "\\BaseNamedObjects", "\\Windows", "\\Sessions", "\\Sessions\\1", "\\Sessions\\1\\BaseNamedObjects", "\\Sessions\\1\\Windows",
                                      "\\??", "\\GLOBAL??" }; static int ndirs = 8; int create = IS("NtCreateDirectoryObject");   /* \?? : QueryDosDeviceW's first step */
        struct objattr *oa = (struct objattr *)A(2); char n[160]; get_objname(oa, n, sizeof n);
        if (oa && oa->root) { struct handle *rh = h_get(oa->root); if (rh && rh->type == H_OTHER) { char t[320]; snprintf(t, sizeof t, "%s\\%s", rh->path, n); snprintf(n, sizeof n, "%s", t); } }
        int found = 0; for (int i = 0; i < ndirs; i++) if (!strcasecmp(dirs[i], n)) found = 1;
        if (!found) { if (!create) return ST_NOT_FOUND; if (ndirs < 64) snprintf(dirs[ndirs++], sizeof dirs[0], "%s", n); }
        int i = h_alloc(H_OTHER); snprintf(htab[i].path, sizeof htab[i].path, "%s", n); *(u64 *)A(0) = I2H(i); return ST_OK;
    }
    /* Private namespaces (CreatePrivateNamespace / OpenPrivateNamespace): a directory keyed by its boundary descriptor
       (OBJECT_BOUNDARY_DESCRIPTOR: Version, Items, TotalSize, Flags, then {EntryType, EntrySize, data} entries; type 1 is the
       name). The .NET 4 CLR's IPC manager makes one for its Cor_Private_IPCBlock during EEStartup; unimplemented, EEStartup failed. */
    if (IS("NtCreatePrivateNamespace") || IS("NtOpenPrivateNamespace")) {
        static char ns[32][200]; static int nns; int create = IS("NtCreatePrivateNamespace");
        u8 *bd = (u8 *)A(3); if (!bd || !A(0) || !mem_readable(bd, 16)) return ST_INVALID_PARAM;
        u32 items = *(u32 *)(bd + 4), tot = *(u32 *)(bd + 8); if (tot < 16 || tot > 0x10000 || !mem_readable(bd, tot)) return ST_INVALID_PARAM;
        char key[200]; int kl = 0; u32 off = 16;
        for (u32 k = 0; k < items && off + 8 <= tot; k++) { u32 ty = *(u32 *)(bd + off), sz = *(u32 *)(bd + off + 4); if (sz < 8 || off + sz > tot) break;
            for (u32 q = 8; q < sz && kl < (int)sizeof key - 4; q += (ty == 1 ? 2 : 1)) { u32 ch = ty == 1 ? *(u16 *)(bd + off + q) : bd[off + q]; if (ty == 1 && !ch) break;
                if (ty == 1) key[kl++] = ch < 0x80 && ch >= 0x20 && ch != '\\' ? (char)ch : '_'; else kl += snprintf(key + kl, sizeof key - kl, "%02x", ch); }
            if (kl < (int)sizeof key - 2) key[kl++] = ';'; off += (sz + 7) & ~7u; }
        key[kl] = 0;
        int f = -1; for (int i = 0; i < nns; i++) if (!strcmp(ns[i], key)) f = i;
        if (create && f >= 0) return (NTSTATUS)0xC0000035;   /* STATUS_OBJECT_NAME_COLLISION -> ERROR_ALREADY_EXISTS; the caller then opens it */
        if (!create && f < 0) return ST_NOT_FOUND;
        if (f < 0) { if (nns >= 32) return (NTSTATUS)0xC000009A; f = nns; snprintf(ns[nns++], sizeof ns[0], "%s", key); }
        int i = h_alloc(H_OTHER); snprintf(htab[i].path, sizeof htab[i].path, "\\PrivateNamespace\\%d", f); *(u64 *)A(0) = I2H(i);
        if (trace) fprintf(stderr, "   privns: %s %s -> %s\n", create ? "create" : "open", key, htab[i].path);
        return ST_OK;
    }
    if (IS("NtDeletePrivateNamespace")) { return h_get(A(0)) ? ST_OK : ST_INVALID_HANDLE; }
    /* DOS drive links \??\X: (also \GLOBAL??\X:, \DosDevices\X:, or "X:" relative to an opened \?? directory) -> \Device\HarddiskVolumeN.
       QueryDosDeviceW("C:") opens \?? then this link; dotNetFx45 setup (boxstub) rejects every drive whose QueryDosDevice fails as
       "not a hard disk or RAM disk" and exits ERROR_DISK_FULL ("not enough disk space ... to be uncompressed"). */
    if (IS("NtOpenSymbolicLinkObject")) {
        struct objattr *oa = (struct objattr *)A(2); char n[320], t[400]; get_objname(oa, n, sizeof n);
        if (oa && oa->root) { struct handle *rh = h_get(oa->root); if (!rh || rh->type != H_OTHER) return ST_NOT_FOUND; snprintf(t, sizeof t, "%s\\%s", rh->path, n); snprintf(n, sizeof n, "%s", t); }
        const char *p = !strncasecmp(n, "\\??\\", 4) ? n + 4 : !strncasecmp(n, "\\GLOBAL??\\", 10) ? n + 10 : !strncasecmp(n, "\\DosDevices\\", 12) ? n + 12 : NULL;
        int L = p ? drv_letter(p) : -1; if (L < 0 || p[2]) return ST_NOT_FOUND;
        drv_load(); if (!(drv_mask & 1u << L)) return ST_NOT_FOUND;
        int i = h_alloc(H_OTHER); snprintf(htab[i].path, sizeof htab[i].path, "\\SymLink\\%c:", 'A' + L); *(u64 *)A(0) = I2H(i); return ST_OK;
    }
    if (IS("NtQuerySymbolicLinkObject")) {   /* (Handle, PUNICODE_STRING LinkTarget, PULONG ReturnedLength) */
        struct handle *h = h_get(A(0)); if (!h || h->type != H_OTHER || strncmp(h->path, "\\SymLink\\", 9)) return ST_INVALID_HANDLE;
        char tg[64]; snprintf(tg, sizeof tg, "\\Device\\HarddiskVolume%d", drv_volno(drv_letter(h->path + 9)));
        u16 *us = (u16 *)A(1); u32 *rl = (u32 *)A(2); u32 n = strlen(tg) * 2; if (rl) *rl = n + 2;
        if (!us || us[1] < n) return ST_BUF_TOO_SMALL;
        u16 *b = *(u16 **)((u8 *)us + 8); for (u32 k = 0; k < n / 2; k++) b[k] = (u8)tg[k]; if (us[1] >= n + 2) b[n / 2] = 0; us[0] = n; return ST_OK;
    }
    if (IS("NtOpenSection")) {   /* only sections that another handle created by name; KnownDlls etc. stay absent */
        struct objattr *oa = (struct objattr *)A(2); char n[300] = ""; if (oa) get_objname(oa, n, sizeof n); if (!n[0]) return ST_NOT_FOUND;
        int i = h_alloc(H_SECTION); if (!i) return ST_NO_MEMORY; htab[i].inherit = oa && (oa->attrs & 2) ? 1 : 0;
        if (!ns_section_open(n, oa, i)) { htab[i].type = H_NONE; return ST_NOT_FOUND; }
        htab[i].gacc = sec_map_generic((u32)A(1)); htab[i].gaccv = 1; *(u64 *)A(0) = I2H(i); return ST_OK; }
    if (IS("NtOpenFile") || IS("NtCreateFile")) {
        int isopen = IS("NtOpenFile");
        u64 *ph = (u64 *)A(0); struct objattr *oa = (struct objattr *)A(2); u64 iosb = A(3);
        u32 access = (u32)A(1), opts = isopen ? (u32)A(5) : (u32)A(8), disp = isopen ? 1 : (u32)A(7);
        char n[512], hp[1100]; get_objname(oa, n, sizeof n);
        if (oa && oa->root && cam_kind_of(h_get(oa->root)) && !cam_pin_of(h_get(oa->root))) return cam_create_pin(h_get(oa->root), oa, ph, iosb);   /* KsCreatePin */
        if (oa && oa->root) { struct handle *rh = h_get(oa->root); if (rh) { char t[1100]; snprintf(t, sizeof t, "%s%s%s", rh->path, rh->path[strlen(rh->path)-1]=='\\'?"":"\\", n); snprintf(n, sizeof n, "%s", t); } }
        pipe_norm(n);
        if (trace) fprintf(stderr, "   file: %s\n", n);
        if (getenv("NT_FILELOG")) fprintf(stderr, "[file] %s %s disp=%u opts=%#x access=%#x\n", isopen ? "open" : "create", n, disp, opts, access);
        if (!strcasecmp(n, "\\Device\\KsecDD")) { int i = h_alloc(H_OTHER); snprintf(htab[i].path, sizeof htab[i].path, "\\Device\\KsecDD"); *ph = I2H(i); if (iosb) { ((u64 *)iosb)[0] = 0; ((u64 *)iosb)[1] = 1; } return ST_OK; }
        if (!strcasecmp(n, "\\Device\\Afd\\Endpoint")) return afd_create(ph, (u8 *)A(9), (u32)A(10), (u64)iosb);
        if (!strcasecmp(n, "\\Device\\Tcp") || !strcasecmp(n, "\\Device\\Tcp6") || !strcasecmp(n, "\\Device\\Udp") || !strcasecmp(n, "\\Device\\Afd") || !strncasecmp(n, "\\Device\\Afd\\", 12)) { int i = h_alloc(H_OTHER); snprintf(htab[i].path, sizeof htab[i].path, "%s", n); *ph = I2H(i); if (iosb) { ((u64 *)iosb)[0] = 0; ((u64 *)iosb)[1] = 1; } return ST_OK; }
        if (!strncasecmp(n, "\\Device\\NamedPipe", 16)) {
            if (!n[17] || !strcmp(n + 17, "\\")) { int i = h_alloc(H_OTHER);   /* the \Device\NamedPipe\ root (WaitNamedPipe's FSCTL_PIPE_WAIT target) */ snprintf(htab[i].path, sizeof htab[i].path, "\\Device\\NamedPipe\\"); *ph = I2H(i); if (iosb) { ((u64 *)iosb)[0] = 0; ((u64 *)iosb)[1] = 1; } return ST_OK; }
            if (npipe_open(n, ph, oa && (oa->attrs & 2))) { htab[H2I(*ph)].async = !(opts & 0x30); if (iosb) { ((u64 *)iosb)[0] = 0; ((u64 *)iosb)[1] = 1; } return ST_OK; }
            return ST_NOT_FOUND; }
        if (idev_open(n, ph, iosb)) return ST_OK;
        if (aud_open(n, ph, iosb)) return ST_OK;
        { int cr = cam_open(n, ph, iosb); if (cr > 0) return ST_OK; if (cr < 0) return ST_NOT_FOUND; }
        if (!strncasecmp(n, "\\Device\\HarddiskVolume", 22) && isdigit((unsigned char)n[22])) { char *e; int L = drv_of_volno((int)strtol(n + 22, &e, 10)); if (L >= 0 && (!*e || *e == '\\')) { char t[600]; snprintf(t, sizeof t, "\\??\\%c:%s", 'A' + L, *e ? e : "\\"); snprintf(n, sizeof n, "%s", t); } }
        if (!strcasecmp(n, "\\Device\\MountPointManager")) { int i = h_alloc(H_OTHER); snprintf(htab[i].path, sizeof htab[i].path, "\\Device\\MountPointManager"); *ph = I2H(i); put_iosb(iosb, ST_OK, 1); return ST_OK; }
        /* the NUL device (\??\nul from CreateFile("NUL"), \Device\Null): Electron opens it at start-up and aborts without it */
        int is_nul = !strcasecmp(n, "\\??\\nul") || !strcasecmp(n, "\\DosDevices\\nul") || !strcasecmp(n, "\\Device\\Null"); if (is_nul) disp = 1;
        if (!is_nul && (!strncmp(n, "\\Device\\", 8) || !strncmp(n, "\\KnownDlls", 10))) return ST_NOT_FOUND;
        { /* "C:\dir\" names the same object as "C:\dir" (CreateDirectory("C:\windows\Installer\") from msi, then files inside it); keep "\??\C:\" */
          size_t L = strlen(n), keep = !strncmp(n, "\\??\\", 4) && nt_drive_of(n) >= 0 ? 7 : 1; while (L > keep && n[L - 1] == '\\') n[--L] = 0; }
        int rc = nt_to_host(n, hp, sizeof hp);
        if (is_nul) { snprintf(hp, sizeof hp, "/dev/null"); rc = 0; }
        { const char *fs = getenv("NT_FILESUB"), *eq = fs ? strchr(fs, '=') : 0;   /* debug: NT_FILESUB=<substr>=<hostpath>, read-only opens with access 0x80100080 only */
          if (eq && (access == 0x80100080 || getenv("NT_FILESUB_ANY"))) {   /* NT_FILESUB_ANY: every open of the path, the loader's image map included */ char sub[256]; snprintf(sub, sizeof sub, "%.*s", (int)(eq - fs), fs); if (strcasestr(n, sub)) { snprintf(hp, sizeof hp, "%s", eq + 1); rc = 0; fprintf(stderr, "[filesub] %s -> %s\n", n, hp); } } }
        struct stat st; int exists = !rc && stat(hp, &st) == 0;
        int isdir_existing = exists && S_ISDIR(st.st_mode); int want_write = (access & (0x40000000 | 0x2 | 0x4 | 0x10000 | 0x100)) != 0;   /* GENERIC_WRITE, FILE_WRITE_DATA, FILE_APPEND_DATA, DELETE, FILE_WRITE_ATTRIBUTES */
        if (rc && !(disp == 0 || disp == 2 || disp == 3 || disp == 5)) return nt_missing_status(n);
        if (!exists && (disp == 1 || disp == 4)) return rc ? nt_missing_status(n) : ST_NOT_FOUND;
        if (rc && nt_missing_status(n) == ST_PATH_NOT_FOUND) return ST_PATH_NOT_FOUND;
        if (exists && disp == 2) return (NTSTATUS)0xC0000035;               /* FILE_CREATE on an existing name: STATUS_OBJECT_NAME_COLLISION */
        if (isdir_existing && (opts & 0x40)) return (NTSTATUS)0xC00000BA;    /* STATUS_FILE_IS_A_DIRECTORY */
        /* the sysroot is full of symlinks into the LiberNT build tree, which must never be written: copy up before opening a system file for writing */
        if (exists && want_write && !isdir_existing) { struct stat ls; if (lstat(hp, &ls) == 0 && S_ISLNK(ls.st_mode)) { char tmp[1200]; snprintf(tmp, sizeof tmp, "%s.ntcow", hp); int in = open(hp, O_RDONLY), outf = open(tmp, O_WRONLY | O_CREAT | O_TRUNC, 0644);
            if (in >= 0 && outf >= 0) { char cb[65536]; ssize_t nr; while ((nr = read(in, cb, sizeof cb)) > 0) if (write(outf, cb, nr) != nr) break; } if (in >= 0) close(in); if (outf >= 0) close(outf); if (rename(tmp, hp)) unlink(tmp); } }
        int fd; int mkdir_done = 0; int truncated = 0;
        int append_only = (access & 0x4) && !(access & (0x2 | 0x40000000 | 0x10000000)) ? O_APPEND : 0;   /* FILE_APPEND_DATA without FILE_WRITE_DATA/GENERIC_WRITE/GENERIC_ALL: every write lands at end of file */
        if (!exists && (opts & 1 /*FILE_DIRECTORY_FILE*/) && !isopen) { if (mkdir(hp, 0755) != 0) return errno == ENOENT ? ST_PATH_NOT_FOUND : ST_ACCESS_DENIED; mkdir_done = 1; if (stat(hp, &st) == 0) exists = 1; fd = open(hp, O_RDONLY | O_DIRECTORY); }
        else if (isdir_existing) fd = open(hp, O_RDONLY | O_DIRECTORY);
        else if (!exists) fd = open(hp, O_RDWR | O_CREAT | O_EXCL | append_only, 0644);
        else if (want_write) { truncated = (disp == 0 || disp == 4 || disp == 5); fd = open(hp, O_RDWR | (truncated ? O_TRUNC : 0) | append_only); if (fd < 0) fd = open(hp, O_RDONLY); }
        else fd = open(hp, O_RDONLY);
        if (fd < 0) return errno == ENOENT ? ST_PATH_NOT_FOUND : ST_ACCESS_DENIED;
        int i = h_alloc((exists || mkdir_done) && (isdir_existing || mkdir_done) ? H_DIR : H_FILE); htab[i].inherit = oa && (oa->attrs & 2); htab[i].fd = fd; htab[i].delete_on_close = (opts & 0x1000) != 0; htab[i].async = !(opts & 0x30); snprintf(htab[i].path, sizeof htab[i].path, "%s", n);
        htab[i].gacc = file_map_generic(access); htab[i].gaccv = 1;
        u32 info = mkdir_done ? 2 : !exists ? (disp == 0 ? 0 : 2) : truncated ? (disp == 0 ? 0 : 3) : 1;   /* FILE_SUPERSEDED/FILE_CREATED/FILE_OVERWRITTEN/FILE_OPENED */
        *ph = I2H(i); put_iosb(iosb, ST_OK, info); (void)opts; return ST_OK;
    }
    if (IS("NtQueryAttributesFile") || IS("NtQueryFullAttributesFile")) {
        int full = IS("NtQueryFullAttributesFile"); struct objattr *oa = (struct objattr *)A(0); char n[512], hp[1100]; get_objname(oa, n, sizeof n);
        if (oa && oa->root) { struct handle *rh = h_get(oa->root); if (rh) { char t[1100]; snprintf(t, sizeof t, "%s%s%s", rh->path, rh->path[strlen(rh->path)-1]=='\\'?"":"\\", n); snprintf(n, sizeof n, "%s", t); } }
        if (trace) fprintf(stderr, "   attr: %s\n", n);
        struct stat st; if (nt_to_host(n, hp, sizeof hp)) return nt_missing_status(n);
        if (stat(hp, &st)) return ST_NOT_FOUND;
        u8 *b = (u8 *)A(1); u64 mt = nt_time(st.st_mtim), at = nt_time(st.st_atim), ct = nt_time(st.st_ctim);
        if (!full) { memset(b, 0, 40); *(u64 *)b = ct; *(u64 *)(b + 8) = at; *(u64 *)(b + 16) = mt; *(u64 *)(b + 24) = mt; *(u32 *)(b + 32) = nt_file_attrs(&st); }
        else { memset(b, 0, 56); *(u64 *)b = ct; *(u64 *)(b + 8) = at; *(u64 *)(b + 16) = mt; *(u64 *)(b + 24) = mt; *(u64 *)(b + 32) = S_ISDIR(st.st_mode) ? 0 : (st.st_size + 4095) & ~4095ull; *(u64 *)(b + 40) = S_ISDIR(st.st_mode) ? 0 : st.st_size; *(u32 *)(b + 48) = nt_file_attrs(&st); }
        return ST_OK;
    }
    if (IS("NtQueryInformationFile") && ((u32)A(4) == 23 || (u32)A(4) == 24) && h_get(A(0)) && h_get(A(0))->type == H_FILE && !strncasecmp(h_get(A(0))->path, "\\Device\\NamedPipe", 16)) {   /* Chromium asks which end a received pipe handle is */
        struct handle *h = h_get(A(0)); u32 cls = (u32)A(4), need = cls == 23 ? 8 : 40, *o = (u32 *)A(2); if ((u32)A(3) < need) return ST_INFO_LEN;
        memset(o, 0, need);
        if (cls == 23) o[1] = h->pnowait;                                    /* FilePipeInformation {ReadMode, CompletionMode} */
        else { int av = 0; if (h->fd >= 0) ioctl(h->fd, FIONREAD, &av);      /* FILE_PIPE_LOCAL_INFORMATION */
            o[1] = 2 /* full duplex */; o[2] = ~0u; o[3] = 1; o[4] = o[6] = o[7] = 65536; o[5] = (u32)av; o[8] = 3 /* connected */; o[9] = h->psrv; }
        put_iosb(A(1), 0, need); return ST_OK; }
    if (IS("NtQueryInformationFile")) {
        struct handle *h = h_get(A(0)); u64 iosb = A(1); u8 *buf = (u8 *)A(2); u32 len = (u32)A(3), cls = (u32)A(4);
        if (!h || h->fd < 0) return ST_INVALID_HANDLE;
        struct stat st; fstat(h->fd, &st);
        if (cls == 5) { if (len < 24) return ST_INFO_LEN; memset(buf, 0, 24); *(u64 *)buf = (st.st_size + 4095) & ~4095ull; *(u64 *)(buf + 8) = st.st_size; *(u32 *)(buf + 16) = 1; buf[21] = S_ISDIR(st.st_mode); put_iosb(iosb, 0, 24); return ST_OK; }
        if (cls == 4) { if (len < 40) return ST_INFO_LEN; memset(buf, 0, 40); *(u64 *)buf = nt_time(st.st_ctim); *(u64 *)(buf + 8) = nt_time(st.st_atim); *(u64 *)(buf + 16) = nt_time(st.st_mtim); *(u64 *)(buf + 24) = nt_time(st.st_mtim); *(u32 *)(buf + 32) = nt_file_attrs(&st); put_iosb(iosb, 0, 40); return ST_OK; }
        if (cls == 14) { *(u64 *)buf = h_lseek(h, 0, SEEK_CUR); put_iosb(iosb, 0, 8); return ST_OK; }
        if (cls == 6) { if (len < 8) return ST_INFO_LEN; *(u64 *)buf = st.st_ino; put_iosb(iosb, 0, 8); return ST_OK; }
        if (cls == 34) { /* FileNetworkOpenInformation */ if (len < 56) return ST_INFO_LEN; memset(buf, 0, 56); *(u64 *)buf = nt_time(st.st_ctim); *(u64 *)(buf + 8) = nt_time(st.st_atim); *(u64 *)(buf + 16) = nt_time(st.st_mtim); *(u64 *)(buf + 24) = nt_time(st.st_mtim); *(u64 *)(buf + 32) = S_ISDIR(st.st_mode) ? 0 : (st.st_size + 4095) & ~4095ull; *(u64 *)(buf + 40) = S_ISDIR(st.st_mode) ? 0 : st.st_size; *(u32 *)(buf + 48) = nt_file_attrs(&st); put_iosb(iosb, 0, 56); return ST_OK; }
        if (cls == 35) { /* FileAttributeTagInformation: attributes + reparse tag (none) */ if (len < 8) return ST_INFO_LEN; *(u32 *)buf = nt_file_attrs(&st); *(u32 *)(buf + 4) = 0; put_iosb(iosb, 0, 8); return ST_OK; }
        if (cls == 28) { /* FileCompressionInformation (GetCompressedFileSize): uncompressed, size = file size */ if (len < 16) return ST_INFO_LEN; memset(buf, 0, 16); *(u64 *)buf = S_ISDIR(st.st_mode) ? 0 : st.st_size; put_iosb(iosb, 0, 16); return ST_OK; }
        if (cls == 7 || cls == 16 || cls == 8) { if (len >= 4) *(u32 *)buf = 0; put_iosb(iosb, 0, 4); return ST_OK; }
        if (cls == 9 || cls == 0x30) { const char *p = h->path; if (!strncmp(p, "\\??\\", 4)) p += 4; if (p[0] && p[1] == ':') p += 2; int n = strlen(p); if (!n) { p = "\\"; n = 1; } if (len < 8) return ST_INFO_LEN; *(u32 *)buf = n * 2;
            if (len < 4 + n * 2) { /* NT: partial name + full FileNameLength + STATUS_BUFFER_OVERFLOW (ntmarta/GetFinalPathNameByHandle size from it; Burn's ResetPathPermissions) */
                for (int i = 0; i < (int)(len - 4) / 2; i++) ((u16 *)(buf + 4))[i] = p[i]; put_iosb(iosb, (NTSTATUS)0x80000005, len & ~1u); return (NTSTATUS)0x80000005; } for (int i = 0; i < n; i++) ((u16 *)(buf + 4))[i] = p[i]; put_iosb(iosb, 0, 4 + n * 2); return ST_OK; }
        if (trace) fprintf(stderr, "   NtQueryInformationFile unhandled class %u\n", cls);
        return ST_NOTIMPL;
    }
    if (IS("NtQueryVolumeInformationFile")) {
        struct handle *h = h_get(A(0)); u64 iosb = A(1); u8 *buf = (u8 *)A(2); u32 len = (u32)A(3), cls = (u32)A(4);
        if (!h) return ST_INVALID_HANDLE;
        struct statvfs sv; int svr = h->fd >= 0 ? fstatvfs(h->fd, &sv) : -1;
        if (svr) { char hp[1024]; if (nt_to_host(h->path, hp, sizeof hp) < 0 || statvfs(hp, &sv)) { snprintf(hp, sizeof hp, "%s/c", sysroot); if (statvfs(hp, &sv)) memset(&sv, 0, sizeof sv); } }   /* no fd (directory/device handle): ask the host path, never fd 0 */
        u64 bs = sv.f_frsize ? sv.f_frsize : 4096;
        int L = nt_drive_of(h->path); if (L < 0) L = 2;
        if (cls == 1) { /* FileFsVolumeInformation: C: keeps LIBERNT/0x1234ABCD; host drives are labelled after their directory (Z: = "Root") */
            char lab[64] = "LIBERNT"; u32 ser = 0x1234ABCD;
            if (L != 2) { if (!drv_loaded) drv_load(); const char *r = drv_root[L], *b = strrchr(r, '/'); b = b && b[1] ? b + 1 : NULL; if (b && !strncmp(b, "smb-share:", 10)) { const char *sh = strstr(b, ",share="); if (sh) b = sh + 7; } snprintf(lab, sizeof lab, "%.32s", b ? b : "Root");
                for (char *q = lab; *q; q++) if ((unsigned char)*q >= 0x80) *q = '_'; ser = 0x4E540000u ^ (u32)(drv_dev[L] * 2654435761u) ^ (u32)L; }
            u32 nl = strlen(lab) * 2, need = 18 + nl; if (len < need) return ST_BUF_TOO_SMALL; memset(buf, 0, need); *(u64 *)buf = 0; *(u32 *)(buf + 8) = ser; *(u32 *)(buf + 12) = nl; buf[16] = 0; for (u32 i = 0; i < nl / 2; i++) ((u16 *)(buf + 18))[i] = lab[i]; put_iosb(iosb, 0, need); return ST_OK; }
        if (cls == 3) { if (len < 24) return ST_INFO_LEN; *(u64 *)buf = sv.f_blocks * bs / 4096; *(u64 *)(buf + 8) = sv.f_bavail * bs / 4096; *(u32 *)(buf + 16) = 8; *(u32 *)(buf + 20) = 512; put_iosb(iosb, 0, 24); return ST_OK; }
        if (cls == 7) { if (len < 32) return ST_INFO_LEN; *(u64 *)buf = sv.f_blocks * bs / 4096; *(u64 *)(buf + 8) = sv.f_bavail * bs / 4096; *(u64 *)(buf + 16) = sv.f_bavail * bs / 4096; *(u32 *)(buf + 24) = 8; *(u32 *)(buf + 28) = 512; put_iosb(iosb, 0, 32); return ST_OK; }
        if (cls == 4) { if (len < 8) return ST_INFO_LEN; *(u32 *)buf = 7; *(u32 *)(buf + 4) = 0; put_iosb(iosb, 0, 8); return ST_OK; }
        if (cls == 5) { const char *fsn = "NTFS"; u32 nl = 8, need = 12 + nl; if (len < need) return ST_BUF_TOO_SMALL; *(u32 *)buf = 0x000700FF & 0x3F; *(u32 *)(buf + 4) = 255; *(u32 *)(buf + 8) = nl; for (u32 i = 0; i < 4; i++) ((u16 *)(buf + 12))[i] = fsn[i]; put_iosb(iosb, 0, need); return ST_OK; }
        if (trace) fprintf(stderr, "   NtQueryVolumeInformationFile unhandled class %u\n", cls);
        return ST_NOTIMPL;
    }
    if (IS("NtQueryDebugFilterState")) return ST_OK;   /* DbgPrint filter: off (programs call this on every message) */
    /* byte-range locks (SQLite, Firefox's update/profile locks): Linux OFD locks are per open file description, the closest match to
       Windows' per-handle locks. Blocking requests are not waited on (one NT thread runs at a time), they fail with LOCK_NOT_GRANTED too. */
    if (IS("NtLockFile") || IS("NtUnlockFile")) {
        int lk = IS("NtLockFile"); struct handle *h = h_get(A(0)); if (!h) return ST_INVALID_HANDLE;
        u64 off = *(u64 *)A(lk ? 5 : 2), len = *(u64 *)A(lk ? 6 : 3);
        if (h->type == H_FILE && h->fd >= 0 && len && off < (1ull << 62)) {
            struct flock fl = { .l_type = !lk ? F_UNLCK : (A(9) & 0xff) ? F_WRLCK : F_RDLCK, .l_whence = SEEK_SET, .l_start = (off_t)off,
                                .l_len = (len > (1ull << 62) - off) ? 0 : (off_t)len };
            if (fcntl(h->fd, F_OFD_SETLK, &fl) < 0) {
                if (errno == EAGAIN || errno == EACCES) return (NTSTATUS)0xC0000054; /* STATUS_LOCK_NOT_GRANTED */
                if (lk && errno == EBADF) { fl.l_type = F_RDLCK; fcntl(h->fd, F_OFD_SETLK, &fl); } /* write lock on a read-only fd */
            }
        }
        put_iosb(A(lk ? 4 : 1), 0, 0);
        if (lk && A(1)) { struct handle *e = h_get(A(1)); if (e && e->type == H_EVENT) { *ev_sig(e) = 1; ntk_kick(ev_sig(e)); } }
        return ST_OK;
    }
    if (IS("NtFlushBuffersFile")) { struct handle *h = h_get(A(0)); if (!h) return ST_INVALID_HANDLE; if (h->fd >= 0 && h->type == H_FILE) fsync(h->fd); put_iosb(A(1), 0, 0); return ST_OK; }
    if (IS("NtSetInformationFile")) {
        struct handle *h = h_get(A(0)); u64 iosb = A(1); u8 *buf = (u8 *)A(2); u32 len = (u32)A(3), cls = (u32)A(4);
        if (!h) return ST_INVALID_HANDLE;
        if (cls == 23 && len >= 8 && !strncasecmp(h->path, "\\Device\\NamedPipe", 16)) { h->pnowait = ((u32 *)buf)[1] & 1; PTR("pipe info %s readmode=%u nowait=%u\n", h->path, ((u32 *)buf)[0], ((u32 *)buf)[1]); put_iosb(iosb, 0, 0); return ST_OK; }   /* FilePipeInformation {ReadMode, CompletionMode} (SetNamedPipeHandleState) */
        if (cls == 41 && len >= 1) { h->skipcp = buf[0] & 1; put_iosb(iosb, 0, 0); return ST_OK; }   /* FileIoCompletionNotificationInformation: FILE_SKIP_COMPLETION_PORT_ON_SUCCESS (honoured by AFD) */
        if (cls == 30 && len >= 16) { h->iocp = ((u64 *)buf)[0]; h->iocp_key = ((u64 *)buf)[1]; put_iosb(iosb, 0, 0); return ST_OK; }   /* FileCompletionInformation */
        if (cls == 14 /*FilePositionInformation*/) { if (len < 8 || h->fd < 0) return ST_INFO_LEN; if (h_lseek(h, *(i64 *)buf, SEEK_SET) < 0) return ST_INVALID_PARAM; put_iosb(iosb, 0, 0); return ST_OK; }
        if (cls == 20 /*FileEndOfFileInformation*/) { if (len < 8 || h->fd < 0) return ST_INFO_LEN; if (ftruncate(h->fd, *(i64 *)buf) < 0) return ST_ACCESS_DENIED; put_iosb(iosb, 0, 0); return ST_OK; }
        if ((cls == 13 || (cls == 64 && len >= 4 && !(*(u32 *)buf & 2))) && len >= 1 && h->type == H_FILE) {   /* regular file, not POSIX semantics: delete-pending (dpend) */
            struct stat st; int k = dpend_find(h->fd, &st); char hp[1100];
            if (k >= 0 || (h->fd >= 0 && !fstat(h->fd, &st) && S_ISREG(st.st_mode) && !nt_to_host(h->path, hp, sizeof hp) && ndpend < (int)(sizeof dpend / sizeof dpend[0]))) {
                if (!(buf[0] & 1)) { if (k >= 0) dpend[k] = dpend[--ndpend]; }
                else if (k < 0) { char dir[1100]; snprintf(dir, sizeof dir, "%s", hp); char *sl = strrchr(dir, '/'); if (sl && sl != dir) *sl = 0;
                    if (access(dir, W_OK | X_OK)) return ST_ACCESS_DENIED;
                    dpend[ndpend].dev = st.st_dev; dpend[ndpend].ino = st.st_ino; snprintf(dpend[ndpend].hp, sizeof dpend[ndpend].hp, "%s", hp); ndpend++; }
                put_iosb(iosb, 0, 0); return ST_OK; } }
        if (cls == 13 || cls == 64 /*FileDisposition(Ex)Information: delete on close -> unlink now, the open fd stays valid*/) { if (len >= 1 && (buf[0] & 1)) { char hp[1100]; if (!nt_to_host(h->path, hp, sizeof hp)) { int rr = h->type == H_DIR ? rmdir(hp) : unlink(hp); if (rr) { if (trace) fprintf(stderr, "   delete %s failed: %s\n", hp, strerror(errno)); return errno == ENOTEMPTY || errno == EEXIST ? (NTSTATUS)0xC0000101 : ST_ACCESS_DENIED; } } else if (trace) fprintf(stderr, "   delete: cannot resolve %s\n", h->path); } put_iosb(iosb, 0, 0); return ST_OK; }
        if (cls == 10 || cls == 65 /*FileRenameInformation(Ex)*/) { if (len < 20) return ST_INFO_LEN; u32 nl = *(u32 *)(buf + 16); char nt[600], hp_new[1100], hp_old[1100]; u16_to_ascii((u16 *)(buf + 20), nl / 2, nt, sizeof nt);
            if (nt_to_host(nt, hp_new, sizeof hp_new) && nt_missing_status(nt) != ST_NOT_FOUND) return ST_PATH_NOT_FOUND;   /* the target may be missing (that is the point), its directory may not */
            if (nt_to_host(h->path, hp_old, sizeof hp_old)) return ST_NOT_FOUND;
            if (!(buf[0] & 1) && access(hp_new, F_OK) == 0) return (NTSTATUS)0xC0000035; /* STATUS_OBJECT_NAME_COLLISION */
            if (rename(hp_old, hp_new)) return ST_ACCESS_DENIED; snprintf(h->path, sizeof h->path, "%s", nt);
            { struct stat st; int k = dpend_find(h->fd, &st); if (k >= 0) snprintf(dpend[k].hp, sizeof dpend[k].hp, "%s", hp_new); }   /* a delete-pending file is deleted under its new name */
            put_iosb(iosb, 0, 0); return ST_OK; }
        if (cls == 11 || cls == 72 /*FileLink(Ex)Information: CreateHardLinkW (Omaha CopyOfflineFiles hard-links the offline payload into EdgeUpdate\Offline)*/) {
            if (len < 20) return ST_INFO_LEN; u32 nl = *(u32 *)(buf + 16); char nt[600], hp_new[1100], hp_old[1100]; u16_to_ascii((u16 *)(buf + 20), nl / 2, nt, sizeof nt);
            if (nt_to_host(nt, hp_new, sizeof hp_new) && nt_missing_status(nt) != ST_NOT_FOUND) return ST_PATH_NOT_FOUND;
            if (nt_to_host(h->path, hp_old, sizeof hp_old)) return ST_NOT_FOUND;
            if (access(hp_new, F_OK) == 0) { if (!(buf[0] & 1)) return (NTSTATUS)0xC0000035; unlink(hp_new); }
            if (link(hp_old, hp_new)) {   /* no hard links across mounts / on this fs: a copy is what the caller can observe */
                int in = open(hp_old, O_RDONLY | O_CLOEXEC), outf = in < 0 ? -1 : open(hp_new, O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0644); int ok = in >= 0 && outf >= 0;
                if (ok) { char cb[65536]; ssize_t nr; while ((nr = read(in, cb, sizeof cb)) > 0) if (write(outf, cb, nr) != nr) { ok = 0; break; } if (nr < 0) ok = 0; }
                if (in >= 0) close(in); if (outf >= 0) close(outf); if (!ok) { if (outf >= 0) unlink(hp_new); return ST_ACCESS_DENIED; } }
            put_iosb(iosb, 0, 0); return ST_OK; }
        put_iosb(iosb, 0, 0); return ST_OK;   /* basic info (times/attributes), allocation, mode, ...: accepted */
    }
    if (IS("NtReadFile")) {
        struct handle *h = h_get(A(0)); u64 iosb = A(4); u8 *buf = (u8 *)A(5); u32 len = (u32)A(6); u64 *off = (u64 *)A(7);
        if (!h) { if (getenv("NT_RDTRACE")) fprintf(stderr, "[rd] t%u BADHANDLE %#llx len=%u\n", (u32)*(u64 *)(teb + 0x48), (unsigned long long)A(0), len); return ST_INVALID_HANDLE; }
        { NTSTATUS ist; if (idev_read(h, iosb, buf, len, &ist)) return ist; }
        if (aud_kind_of(h)) return aud_read(h, A(1), iosb, buf, len);
        int fd = h->fd; if (h == &htab[MAXH-1]) fd = 0;
        int ispipe = h->type == H_FILE && !strncasecmp(h->path, "\\Device\\NamedPipe", 16) && fd >= 0;
        if (ispipe) {
            struct pollfd pf = { fd, POLLIN, 0 };
            if (!h->mrem && poll(&pf, 1, 0) == 0) {
                PTR("read h=%#llx fd=%d len=%u async=%d iocp=%#llx evt=%#llx -> %s\n", (unsigned long long)A(0), fd, len, h->async, (unsigned long long)h->iocp, (unsigned long long)A(1), h->async ? "queued" : "sync-wait");
                if (h->async) { pio_next_apc = A(2); return pio_queue(h, A(1), A(3), iosb, buf, len); }
                for (i64 bo = 0; poll(&pf, 1, 0) == 0; ) { if (ut_multi()) { ntk_watch_reset(); ntk_watch_fd(fd); ut_sleep_bo(&bo, 0, 0, 20000); } else usleep(1000); pio_poll(); }
            }
        }
        if (ispipe && (h->mrem || pipe_ismsg(fd))) {   /* message pipe: one message, or the next piece of one */
            NTSTATUS mst; ssize_t n = pmsg_read(h, fd, buf, len, &mst);
            if (n == 0 && !mst && len) return (NTSTATUS)0xC000014B;   /* STATUS_PIPE_BROKEN, as below */
            if (n < 0) { put_iosb(iosb, ST_END_OF_FILE, 0); return ST_END_OF_FILE; }
            PTR("read h=%#llx fd=%d len=%u msg -> n=%zd st=%#x\n", (unsigned long long)A(0), fd, len, n, (unsigned)mst);
            u64 apc_io = A(2) && h->async ? iosb_async(iosb) & ~IOSB32_TAG : 0;
            put_iosb_inline(h, iosb, mst, n); pio_complete(h, A(1), A(3), mst, n);
            if (apc_io) apc_queue(apc_cur_tid(), A(2), A(3), apc_io, 0);
            return mst;
        }
        struct handle snap; ssize_t n = file_rw(&h, &snap, 0, fd, buf, len, off, !ispipe);
        { static const char *rt; static int ri; if (!ri) { ri = 1; rt = getenv("NT_RDTRACE"); } if (rt && strcasestr(h->path, rt)) { static int rn; if (++rn <= (getenv("NT_RDTRACE_N") ? atoi(getenv("NT_RDTRACE_N")) : 400)) fprintf(stderr, "[rd] t%u %s off=%lld len=%u async=%d evt=%#llx apc=%#llx -> n=%zd errno=%d\n", (u32)*(u64 *)(teb + 0x48), h->path, off ? (long long)*off : -999LL, len, h->async, (unsigned long long)A(1), (unsigned long long)A(2), n, n < 0 ? errno : 0); } }
        if (n == 0 && len == 0 && !ispipe) { put_iosb(iosb, 0, 0); return ST_OK; }   /* zero-length read is success, not EOF */
        if (n == 0 && !strncasecmp(h->path, "\\Device\\NamedPipe", 16)) return (NTSTATUS)0xC000014B;   /* STATUS_PIPE_BROKEN: every writer closed. A synchronous NT_ERROR completes nothing (no IOSB/event/IOCP packet); posting one made mio (audioipc) drop its overlapped Arc twice -> use-after-free */
        if (n < 0 && errno == EFAULT) return (NTSTATUS)0xC0000005;   /* inaccessible buffer: ERROR_NOACCESS, not end of file; nothing completes */
        if (n <= 0) { put_iosb(iosb, ST_END_OF_FILE, 0); return ST_END_OF_FILE; }
        if (ispipe) PTR("read h=%#llx fd=%d len=%u async=%d iocp=%#llx evt=%#llx -> now n=%zd\n", (unsigned long long)A(0), fd, len, h->async, (unsigned long long)h->iocp, (unsigned long long)A(1), n);
        if (!ispipe && h != &snap) h_io_arm(h, fd, len);
        u64 apc_io = A(2) && h->async ? iosb_async(iosb) & ~IOSB32_TAG : 0;   /* before the IOSB is written: WoW64 keeps the 32-bit block's address there */
        put_iosb_inline(h, iosb, 0, n); if (h->type == H_FILE) pio_complete(h, A(1), A(3), 0, n);
        if (apc_io) apc_queue(apc_cur_tid(), A(2), A(3), apc_io, 0);   /* ReadFileEx: its completion routine runs even when the read completed at once */
        return ST_OK;   /* any file, not just pipes: an overlapped disk read bound to an IOCP
            must post its packet even when it completes inline (Battle.net tact reads its cached build config that way and waited forever at 25%) */
    }
    if (IS("NtCancelIoFile") || IS("NtCancelIoFileEx")) { struct handle *h = h_get(A(0)); if (afd_isafd(h)) afd_cancel(h); if (h && h->type == H_FILE && !afd_isafd(h)) pio_cancel(h, IS("NtCancelIoFileEx") ? A(1) : 0); if (aud_kind_of(h)) { NTSTATUS r = aud_cancel(h, IS("NtCancelIoFileEx") ? A(1) : 0); u64 ios = IS("NtCancelIoFileEx") ? A(2) : A(1); if (ios) put_iosb(ios, r, 0); return r; } put_iosb(IS("NtCancelIoFileEx") ? A(2) : A(1), 0, 0); return ST_OK; }
    if (IS("NtWriteFile")) {
        struct handle *h = h_get(A(0)); u64 iosb = A(4); u8 *buf = (u8 *)A(5); u32 len = (u32)A(6); u64 *off = (u64 *)A(7);
        if (!h) return ST_INVALID_HANDLE;
        { static const char *so; static int sinit; if (!sinit) { sinit = 1; so = getenv("NT_STACKON"); } if (so && buf && len && memmem(buf, len, so, strlen(so))) stackon_dump(buf, len); }  /* debug: guest stack module hits when a write contains the marker */
        int fd = h->fd;
        if (aud_kind_of(h)) return aud_write(h, A(1), iosb, buf, len);
        pipe_dump(h, "w", buf, len);
        if (h->type == H_NONE || fd < 0) return ST_INVALID_HANDLE;
        int npw = !strncasecmp(h->path, "\\Device\\NamedPipe", 16);
        struct handle snap; ssize_t n = npw && pipe_ismsg(fd) ? pmsg_write(fd, buf, len) : file_rw(&h, &snap, 1, fd, buf, len, off, !npw);
        if (!strncasecmp(h->path, "\\Device\\NamedPipe", 16)) PTR("write h=%#llx fd=%d len=%u async=%d iocp=%#llx evt=%#llx -> n=%zd errno=%d\n", (unsigned long long)A(0), fd, len, h->async, (unsigned long long)h->iocp, (unsigned long long)A(1), n, n < 0 ? errno : 0);
        if (n < 0) return errno == EPIPE ? (NTSTATUS)0xC00000B1 /* STATUS_PIPE_CLOSING */ : ST_ACCESS_DENIED;
        u64 apc_io = A(2) && h->async ? iosb_async(iosb) & ~IOSB32_TAG : 0;   /* before the IOSB is written: WoW64 keeps the 32-bit block's address there */
        put_iosb_inline(h, iosb, 0, n); if (h->type == H_FILE) pio_complete(h, A(1), A(3), 0, n);
        if (apc_io) apc_queue(apc_cur_tid(), A(2), A(3), apc_io, 0);   /* WriteFileEx: its completion routine, as for reads */
        return ST_OK;   /* event + IOCP packet for every file, as in NtReadFile */
    }
    if (IS("NtCreateSection")) {
        u64 *ph = (u64 *)A(0); u32 prot = (u32)A(4), attrs = (u32)A(5); struct handle *fh = h_get(A(6));
        int i = h_alloc(H_SECTION); if (!i) return ST_NO_MEMORY;
        htab[i].inherit = A(2) && (((struct objattr *)A(2))->attrs & 2) ? 1 : 0;   /* CreateFileMapping's SECURITY_ATTRIBUTES.bInheritHandle: Chromium's broker puts DLL sections in the child's handle list, which kernel32 rejects (87) for non-inheritable ones */
        htab[i].attrs = attrs; htab[i].gacc = sec_map_generic((u32)A(1)); htab[i].gaccv = 1; htab[i].nodacl = A(2) && sd_empty_dacl(*(u8 **)(A(2) + 0x20));
        char sn[300] = ""; struct objattr *soa = (struct objattr *)A(2); if (soa) get_objname(soa, sn, sizeof sn);
        if (sn[0] && !(attrs & 0x1000000) && ns_section_open(sn, soa, i)) { *ph = I2H(i); return (NTSTATUS)0x40000000; /* STATUS_OBJECT_NAME_EXISTS */ }
        if (fh && fh->fd >= 0) { h_share(fh); htab[i].fd = dup(fh->fd); h_share(&htab[i]); snprintf(htab[i].path, sizeof htab[i].path, "%s", fh->path);
            /* a writable data section with MaximumSize past the end of the file extends the file to that size (MmCreateSection): Chromium's
               MemoryMappedFile READ_WRITE_EXTEND relies on it, so the WebView2 setup.exe extracting MSEDGE.7z into a fresh file mapped a
               zero-length view and its first store AV'd (setup exit 0xc0000005, Edge Update installer error 0x80040902) */
            struct stat fst; u32 pp = prot & 0xff; u64 msz = A(3) ? *(u64 *)A(3) : 0;
            if (!(attrs & 0x1000000) && msz && (pp == 0x04 || pp == 0x40) && !fstat(htab[i].fd, &fst) && S_ISREG(fst.st_mode) && (u64)fst.st_size < msz
                && ftruncate(htab[i].fd, (off_t)msz)) { close(htab[i].fd); htab[i].type = H_NONE; return (NTSTATUS)0xC0000040; /* STATUS_SECTION_TOO_BIG */ } }
        else if (!(attrs & 0x1000000)) {
            /* pagefile-backed section (CreateFileMapping(INVALID_HANDLE_VALUE, ...)): MaximumSize is mandatory and every view must see the same
               pages, so it is a memfd of exactly that size (it used to be an unrelated fixed 1MB anonymous mapping per view) */
            u64 msz = A(3) ? *(u64 *)A(3) : 0; if (!msz) msz = 0x100000; msz = (msz + 0xfff) & ~0xfffull;
            int mfd = (int)syscall(SYS_memfd_create, "ntsection", 1 /*MFD_CLOEXEC*/);
            if (mfd < 0 || ftruncate(mfd, (off_t)msz)) { if (mfd >= 0) close(mfd); htab[i].type = H_NONE; return ST_NO_MEMORY; }
            htab[i].fd = mfd; htab[i].secanon = 1; htab[i].secsize = msz;
            if (A(3)) *(u64 *)A(3) = msz;
        }
        if (attrs & 0x1000000) {
            if (htab[i].fd < 0) { htab[i].type = H_NONE; return ST_INVALID_PARAM; }
            struct stat st; fstat(htab[i].fd, &st); u8 hdr[0x400]; ssize_t n = pread(htab[i].fd, hdr, sizeof hdr, 0);
            if (n < 0x200 || *(u16 *)hdr != 0x5a4d) { close(htab[i].fd); htab[i].type = H_NONE; return (NTSTATUS)0xC000007B; }
        }
        if (sn[0]) ns_section_publish(sn, soa, i);
        *ph = I2H(i); return ST_OK;
    }
    if (IS("NtMapViewOfSection")) {
        struct handle *s = h_get(A(0)); u64 *pbase = (u64 *)A(2); u64 *psize = (u64 *)A(6);
        if (!s || s->type != H_SECTION) return ST_INVALID_HANDLE;
        if (s->attrs & 0x1000000) {
            struct pe pe; map_image_lim = *pbase ? 0 : zero_bits_limit(A(3)); u8 *m = map_image(s->fd, &pe, 0); map_image_lim = 0; if (!m) return (NTSTATUS)0xC000007B;
            { size_t pl = strlen(s->path); if (((pl >= 11 && !strcasecmp(s->path + pl - 11, "sechost.dll")) || (pl >= 12 && !strcasecmp(s->path + pl - 12, "advapi32.dll"))) && !getenv("NT_NOSCM")) patch_sechost(m, pe.machine == 0x8664);
              if (pl >= 15 && !strcasecmp(s->path + pl - 15, "SetupEngine.dll") && pe.machine == 0x14c && !getenv("NT_NOIRONMAN")) patch_ironman(m); }
            /* a relocatable image that missed its preferred base is relocated here, like the NT memory manager does (ASLR): the view's
               OptionalHeader.ImageBase then holds the real base and the map returns STATUS_SUCCESS. Left to ntdll (STATUS_IMAGE_NOT_AT_BASE),
               LiberNT's LdrRelocateImage kept the file's ImageBase in the mapped header, unlike Windows. NT_NOKRELOC restores the old path.
               Note: this was tried for Wow_loader's c00000e5 INTERNAL_ERROR 0x1100 on the winsxs COMCTL32.dll and did NOT fix it (r140, r141) */
            if (pe.base != (u8 *)pe.pref && !getenv("NT_NOKRELOC") && img_reloc(m, pe.pref)) pe.pref = (u64)m;
            mod_note((u64)m, pe.size, s->path); { struct stat mst; if (s->fd >= 0 && !fstat(s->fd, &mst)) { mods[nmods-1].dev = mst.st_dev; mods[nmods-1].ino = mst.st_ino; } } build_sysnames(m); img_secprot_w(m, pe.base != (u8 *)pe.pref); *pbase = (u64)m; *psize = pe.size; if (trace) fprintf(stderr, "   mapped image %s at %p (pref %#lx)\n", s->path, m, pe.pref); { extern void b32_mapped_ext(u64, u64); b32_mapped_ext((u64)m, pe.size); } if (getenv("NT_BP")) { const char *bn = strrchr(s->path, '\\'); bn = bn ? bn + 1 : s->path; ntk_bp_install(bn, m, pe.size); }
            return (pe.base != (u8 *)pe.pref) ? (NTSTATUS)0x40000003 : ST_OK;
        }
        /* WoW64: unplaced data views stay below 2GB like NtAllocateVirtualMemory's. 32-bit callers get a ZeroBits mask from the wow64 thunk, but
           the in-process win32k does not: DIB_CreateDIBSection's ZwMapViewOfSection(ZeroBits 0) mapped Chromium's software-compositor DIB above
           4GB and the 32-bit GPU process got the truncated pointer (memset AV at libcef+0x318e992, 3 GPU crashes, "GPU process isn't usable") */
        u64 vlim = zero_bits_limit(A(3)); if (!vlim && wow64) vlim = 0x80000000ull;
        /* Win32Protect PAGE_EXECUTE_*: the view must be executable (wow_loader.dll's Arxan layer writes code into a pagefile-section view
           mapped PAGE_EXECUTE_READWRITE and calls it; a rw view faulted on the instruction fetch and killed Wow.exe). Writes stay allowed. */
        int vprot = PROT_READ | PROT_WRITE | (((u32)A(9) & 0xf0) ? PROT_EXEC : 0);
        if (s->fd >= 0 && s->secanon) {
            u64 off = A(5) ? (*(u64 *)A(5) & ~0xffffull) : 0; if (off >= s->secsize) return (NTSTATUS)0xC000001F /*STATUS_INVALID_VIEW_SIZE*/;
            u64 sz = *psize ? *psize : s->secsize - off; sz = (sz + 0xfff) & ~0xfffull; if (off + sz > s->secsize) return (NTSTATUS)0xC000001F;
            void *m = !*pbase && vlim ? low_mmap(sz, vlim, vprot, MAP_SHARED, s->fd, (off_t)off)
                    : *pbase ? mmap((void *)(*pbase & ~0xffffull), sz, vprot, MAP_SHARED | MAP_FIXED_NOREPLACE, s->fd, (off_t)off) : mmap64k(sz, vprot, MAP_SHARED, s->fd, (off_t)off);
            if (trace) fprintf(stderr, "   anon view base=%#lx off=%#lx size=%#lx alloc=%#lx prot=%#lx -> %p\n", *pbase, off, sz, (u64)A(8), (u64)A(9), m);
            if (m == MAP_FAILED) return *pbase ? (NTSTATUS)0xC0000018 : ST_NO_MEMORY;
            resv_add_view((u64)m, sz); *pbase = (u64)m; *psize = sz; if (A(5)) *(u64 *)A(5) = off; return ST_OK;
        }
        if (s->fd >= 0) {
            struct stat st; fstat(s->fd, &st); u64 sz = *psize ? *psize : st.st_size;
            /* a PAGE_READWRITE / PAGE_EXECUTE_READWRITE view of a file opened for writing is the file itself on NT: stores reach the file and every
               other view of it (MapViewOfFile(FILE_MAP_WRITE)). MAP_PRIVATE dropped them: wininet's cache_container_set_size wrote the index.dat
               header through such a view, the file stayed 32 KB of zeros, and the next process's validation -> FreeUrlCacheSpaceW -> delete
               (fails on an MTA thread) -> open_index recursed until Battle.net's 32-bit urlcache thread overflowed its stack. WRITECOPY and
               read-only views stay private. NT_PRIVVIEW=1 restores the old behaviour. */
            int vfl = MAP_PRIVATE; { u32 wp = (u32)A(9) & 0xff; int ffl = fcntl(s->fd, F_GETFL); if ((wp == 0x04 || wp == 0x40) && ffl >= 0 && (ffl & O_ACCMODE) == O_RDWR && S_ISREG(st.st_mode) && !getenv("NT_PRIVVIEW")) vfl = MAP_SHARED; }
            void *m = !*pbase && vlim ? low_mmap((sz + 0xfff) & ~0xfffull, vlim, vprot, vfl, s->fd, A(5) ? *(u64 *)A(5) : 0)
                    : *pbase ? mmap((void *)*pbase, (sz + 0xfff) & ~0xfffull, vprot, vfl | MAP_FIXED_NOREPLACE, s->fd, A(5) ? *(u64 *)A(5) : 0) : mmap64k((sz + 0xfff) & ~0xfffull, vprot, vfl, s->fd, A(5) ? *(u64 *)A(5) : 0);
            if (getenv("NT_SHVIEW")) fprintf(stderr, "[shview] %s %s off=%#llx sz=%#llx prot=%#x -> %p\n", vfl == MAP_SHARED ? "SHARED" : "private", s->path, A(5) ? (unsigned long long)*(u64 *)A(5) : 0ULL, (unsigned long long)sz, (u32)A(9), m);
            if (m != MAP_FAILED && *pbase && (u64)m != *pbase) { munmap(m, (sz + 0xfff) & ~0xfffull); m = MAP_FAILED; }
            if (m == MAP_FAILED) return *pbase ? (NTSTATUS)0xC0000018 : ST_NO_MEMORY; resv_add_view((u64)m, (sz + 0xfff) & ~0xfffull); *pbase = (u64)m; *psize = (sz + 0xfff) & ~0xfffull; if (getenv("NT_VMLOG")) fprintf(stderr, "[vm pid=%d] M file %s -> %#lx size=%#lx\n", (int)getpid(), s->path, (u64)m, (u64)*psize); return ST_OK;
        }
        void *m = mmap(NULL, 0x100000, vprot, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0); resv_add((u64)m, 0x100000); *pbase = (u64)m; return ST_OK;
    }
    if (IS("NtUnmapViewOfSection") || IS("NtUnmapViewOfSectionEx")) {
        /* Session 8p: data/pagefile views are really unmapped (they used to leak: WoW maps+unmaps thousands of file views per area load and
           the leaked views filled the 2GB WoW64 address space, slowing every later low allocation). Image views and untracked addresses
           are still left alone; another process's views too. NT_NOUNMAP=1 restores the old no-op. */
        static int nounmap = -1; if (nounmap < 0) nounmap = getenv("NT_NOUNMAP") != NULL;
        struct handle *ph = h_get(A(0)); if (nounmap || (ph && ph != &htab[MAXH-1] && ph->type == H_PROCESS)) return ST_OK;
        u64 a = A(1);
        { static int vl = -1; if (vl < 0) vl = getenv("NT_VMLOG") != NULL;
          if (vl) { int f = -1; for (int i = 0; i < nresv; i++) if (a >= resvs[i].base && a < resvs[i].base + resvs[i].size) { f = i; break; }
              fprintf(stderr, "[vm pid=%d] U base=%#lx -> resv %s base=%#lx size=%#lx view=%d\n", (int)getpid(), a, f < 0 ? "none" : "hit", f < 0 ? 0 : resvs[f].base, f < 0 ? 0 : resvs[f].size, f < 0 ? 0 : resvs[f].view); } }
#ifdef NT_VKD
        if (vkd_mem_overlaps(a, a + 1)) return (NTSTATUS)0xC0000019;   /* STATUS_NOT_MAPPED_VIEW: a host library's mapping is no view of the program's */
#endif
        /* only a view's own base unmaps it: NtUnmapViewOfSection with an address inside a view fails on Windows (STATUS_NOT_MAPPED_VIEW). Matching anywhere
           inside let a stray unmap of 0x...d30000 (win32k's font view bookkeeping) drop the whole 3MB sortdefault.nls view of a WebView2 process, whose
           next string compare then read through freed memory (kernelbase append_weights / get_char_type access violations) */
        for (int i = 0; i < nresv; i++) if (resvs[i].view && a > resvs[i].base && a < resvs[i].base + resvs[i].size) return (NTSTATUS)0xC0000019;   /* STATUS_NOT_MAPPED_VIEW */
        for (int i = 0; i < nresv; i++) if (resvs[i].view && a == resvs[i].base) {
            u64 b = resvs[i].base, sz = resvs[i].size;
            if (IS("NtUnmapViewOfSectionEx") && ((u32)A(2) & 2)) {   /* MEM_PRESERVE_PLACEHOLDER (UnmapViewOfFile2): the view's range becomes a placeholder again */
                if (mmap((void *)b, sz, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED | MAP_NORESERVE, -1, 0) == MAP_FAILED) return ST_NO_MEMORY;
                resvs[i].view = 0; resvs[i].ph = 1; return ST_OK; }
            munmap((void *)b, sz); resv_del(b); if (b < 0x100000000ull) low_freed(b); return ST_OK; }
        /* The main exe's image view at its exact base is unmapped too (NT_IMGUNMAP=1: any image but ntdll; DLL views are otherwise
           still kept, FreeLibrary never unmapped them here): Wow_loader's anti-tamper remaps Wow.exe by copying it into a pagefile
           section, unmapping the image at 0x140000000 and mapping the section back at that base. The no-op unmap made that map fail with
           STATUS_CONFLICTING_ADDRESSES and Wow.exe then ran its still-encrypted .text (c000001d). The mods[] record is kept for fault naming. */
        if ((u8 *)a != ntdll_img && ((u8 *)a == exe_pe.base || getenv("NT_IMGUNMAP")))
            for (int i = 0; i < nresv; i++) if (!resvs[i].view && a == resvs[i].base) {
                int img = 0; for (int k = 0; k < nmods; k++) if (mods[k].base == a) img = 1;
                if (!img) break;
                u64 sz = resvs[i].size; if (trace) fprintf(stderr, "   unmapped image view at %#lx size %#lx\n", a, sz);
                munmap((void *)a, sz); resv_del(a); if (a < 0x100000000ull) low_freed(a); break; }
        return ST_OK;
    }
    if (IS("NtAreMappedFilesTheSame")) {   /* two image views backed by the same file? (the CLR asks about its private oleaut32 copy) */
        int a = -1, b = -1; for (int i = 0; i < nmods; i++) { if (A(0) >= mods[i].base && A(0) < mods[i].base + mods[i].size) a = i; if (A(1) >= mods[i].base && A(1) < mods[i].base + mods[i].size) b = i; }
        if (a < 0 || b < 0) return (NTSTATUS)0xC00000D4;   /* an untracked (data) view: treat as a different file */   /* STATUS_NO_SUCH_FILE */
        return (mods[a].ino && mods[a].dev == mods[b].dev && mods[a].ino == mods[b].ino) ? ST_OK : (NTSTATUS)0xC00000D4;   /* STATUS_NOT_SAME_DEVICE */
    }
    if (IS("NtQuerySection")) {
        struct handle *s = h_get(A(0)); u32 cls = (u32)A(1); u8 *buf = (u8 *)A(2); u64 *ret = (u64 *)A(4);
        if (!s || s->type != H_SECTION) return ST_INVALID_HANDLE;
        if (cls == 1 && (s->attrs & 0x1000000)) {
            fill_image_info(s->fd, buf);
            if (ret) *ret = 0x40; return ST_OK;
        }
        if (cls == 0) { /* SectionBasicInformation {BaseAddress, AllocationAttributes, MaximumSize}; Chromium/Firefox IPC requires
                           (attrs & (SEC_FILE|SEC_IMAGE|SEC_RESERVE|SEC_COMMIT|SEC_NOCACHE)) == SEC_COMMIT for pagefile sections */
            if (A(3) < 0x18) return ST_INFO_LEN;
            u32 at = s->attrs; u64 sz = s->secsize;
            if (s->secanon) { if (!(at & (0x4000000 | 0x8000000))) at |= 0x8000000; }
            else { at |= 0x800000; /* SEC_FILE */ if (s->fd >= 0) { struct stat st; if (!fstat(s->fd, &st)) sz = st.st_size; } }
            *(u64 *)buf = 0; *(u32 *)(buf + 8) = at; *(u32 *)(buf + 12) = 0; *(u64 *)(buf + 0x10) = sz;
            if (ret) *ret = 0x18; return ST_OK;
        }
        return ST_NOTIMPL;
    }
    /* semaphores and mutants (mutant ownership: struct mstate; named ones are looked up by name within the process only -- there is no cross-process object namespace) */
    if (IS("NtCreateSemaphore") || IS("NtOpenSemaphore") || IS("NtCreateMutant") || IS("NtOpenMutant")) {
        int sema = IS("NtCreateSemaphore") || IS("NtOpenSemaphore"), create = IS("NtCreateSemaphore") || IS("NtCreateMutant"); struct objattr *oa = (struct objattr *)A(2); char n[300] = ""; if (oa) get_objname(oa, n, sizeof n);
        if (n[0]) H_EACH(i, 1) if (htab[i].type == (sema ? H_SEMA : H_MUTANT) && htab[i].path[0] && !strcasecmp(htab[i].path, n)) { int j = h_alloc(htab[i].type); htab[j].fd = -1; htab[j].pid = i; /* alias of i */ snprintf(htab[j].path, sizeof htab[j].path, "%s", n); htab[j].base = (u8 *)(long)(i + 1); htab[j].ms = htab[i].ms; htab[j].ss = htab[i].ss; htab[j].nsid = htab[i].nsid; ns_hold(&htab[j]); if (htab[i].fd >= 0) { htab[j].fd = dup(htab[i].fd); h_share(&htab[j]); } htab[j].inherit = oa && (oa->attrs & 2); *(u64 *)A(0) = I2H(j); return create ? (NTSTATUS)0x40000000 : ST_OK; }
        if (n[0]) { int ex = 0, i = ns_sync_open(sema ? H_SEMA : H_MUTANT, n, oa, create, create && sema ? (u32)A(4) : 0, !create ? 0 : sema ? (int)A(3) : (A(3) & 0xff) != 0, &ex); if (i) { htab[i].inherit = oa && (oa->attrs & 2); *(u64 *)A(0) = I2H(i); return create && ex ? (NTSTATUS)0x40000000 : ST_OK; } }
        if (!create) return ST_NOT_FOUND;
        int i = h_alloc(sema ? H_SEMA : H_MUTANT); htab[i].fd = -1; snprintf(htab[i].path, sizeof htab[i].path, "%s", n);
        if (sema) { htab[i].ss = calloc(1, sizeof *htab[i].ss); if (!htab[i].ss) { htab[i].type = H_NONE; return ST_NO_MEMORY; } htab[i].ss->count = (int)A(3); htab[i].ss->max = (int)A(4); } else { htab[i].signaled = 1; htab[i].attrs = 0; htab[i].ms = calloc(1, sizeof(struct mstate)); if (A(3) & 0xff) { htab[i].ms->owner = mut_me(); htab[i].ms->count = 1; } }
        htab[i].inherit = oa && (oa->attrs & 2); *(u64 *)A(0) = I2H(i); return ST_OK;
    }
    if (IS("NtReleaseSemaphore")) return nt_sem_release(c);
    if (IS("NtQuerySemaphore")) { struct handle *h = h_get(A(0)); u8 *buf = (u8 *)A(2); if (!h || h->type != H_SEMA || !h->ss) return ST_INVALID_HANDLE; if (A(3) < 8) return ST_INFO_LEN; *(u32 *)buf = (u32)h->ss->count; *(u32 *)(buf + 4) = (u32)h->ss->max; if (A(4)) *(u32 *)A(4) = 8; return ST_OK; }
    if (IS("NtReleaseMutant")) { struct handle *h = h_get(A(0)); if (!h || h->type != H_MUTANT) return ST_INVALID_HANDLE; return mut_release(h, (u32 *)A(1)); }
    if (IS("NtQueryMutant")) { /* class 0 MUTANT_BASIC_INFORMATION { LONG CurrentCount; BOOLEAN OwnedByCaller, AbandonedState; } */
        struct handle *h = h_get(A(0)); u8 *buf = (u8 *)A(2); if (!h || h->type != H_MUTANT || !h->ms) return ST_INVALID_HANDLE; if ((u32)A(1) != 0) return ST_INVALID_PARAM; if (A(3) < 8) return ST_INFO_LEN;
        u64 o = __atomic_load_n(&h->ms->owner, __ATOMIC_ACQUIRE); int ab = o && mut_owner_dead(o); *(i32 *)buf = o && !ab ? 1 - h->ms->count : 1; buf[4] = o == mut_me(); buf[5] = (u8)ab; if (A(4)) *(u32 *)A(4) = 8; return ST_OK; }
    /* job objects (chromium sandbox wraps every child in a job): accepted, limits not enforced */
    if (IS("NtCreateJobObject")) { int i = h_alloc(H_OTHER); snprintf(htab[i].path, sizeof htab[i].path, "\\Job"); struct job *j = calloc(1, sizeof *j); htab[i].base = (u8 *)j; for (int k = 0; k < 32; k++) if (!jobs[k]) { jobs[k] = j; break; } *(u64 *)A(0) = I2H(i); return ST_OK; }
    if (IS("NtSetInformationJobObject") || IS("NtAssignProcessToJobObject") || IS("NtTerminateJobObject")) {
        struct handle *jh = h_get(A(0)); struct job *j = jh && jh->type == H_OTHER && !strcmp(jh->path, "\\Job") ? (struct job *)jh->base : NULL; if (!j) return ST_OK;   /* job handles duplicated from another process carry no state */
        if (IS("NtSetInformationJobObject") && ((u32)A(1) == 2 || (u32)A(1) == 9) && A(2) && (u32)A(3) >= 0x14) j->flags = *(u32 *)(A(2) + 0x10);   /* JOBOBJECT_BASIC/EXTENDED_LIMIT_INFORMATION.LimitFlags */
        if (IS("NtAssignProcessToJobObject")) { struct handle *ph = h_get(A(1)); if (ph && ph->type == H_PROCESS && ph->pid > 0 && j->n < 64) j->pids[j->n++] = ph->pid; }
        if (IS("NtTerminateJobObject")) job_kill(j);
        if (trace || getenv("NT_EXITTRACE")) fprintf(stderr, "[job] %s flags=%#x members=%d\n", name, j->flags, j->n);
        return ST_OK; }
    if (IS("NtQueryInformationJobObject")) { if (A(2) && A(3)) memset((void *)A(2), 0, (u32)A(3)); if (A(4)) *(u32 *)A(4) = (u32)A(3); return ST_OK; }
    if (IS("NtIsProcessInJob")) return 0x00000123;  /* STATUS_PROCESS_NOT_IN_JOB */
    if (IS("NtCreateEvent") || IS("NtOpenEvent")) {   /* named events are looked up by name within the process; an alias shares the signal state via sigp */
        int create = IS("NtCreateEvent"); struct objattr *oa = (struct objattr *)A(2); char n[300] = ""; if (oa) get_objname(oa, n, sizeof n);
        if (n[0] && getenv("NT_EVTRACE")) fprintf(stderr, "[ev] %s '%s' type=%d init=%d\n", name, n, (int)A(3), (int)(A(4) & 0xff));
        if (n[0]) H_EACH(k, 1) if (htab[k].type == H_EVENT && htab[k].path[0] && !strcasecmp(htab[k].path, n)) { struct handle *src = &htab[k];
            if (!src->base && !src->sigp) { src->sigp = malloc(sizeof(int)); *src->sigp = src->signaled; }
            int j = h_alloc(H_EVENT); if (!j) return (NTSTATUS)0xC000009A; src = &htab[k]; htab[j].fd = -1; htab[j].attrs = src->attrs; htab[j].sigp = src->sigp; htab[j].base = src->base; if (src->base && src->fd >= 0) { htab[j].fd = dup(src->fd); h_share(&htab[j]); }
            htab[j].nsid = src->nsid; ns_hold(&htab[j]); snprintf(htab[j].path, sizeof htab[j].path, "%s", n); htab[j].inherit = oa && (oa->attrs & 2); *(u64 *)A(0) = I2H(j); return create ? (NTSTATUS)0x40000000 : ST_OK; }
        if (n[0]) { int ex = 0, i = ns_sync_open(H_EVENT, n, oa, create, create ? (u32)A(3) : 0, create ? (strcasestr(n, "SvcctrlStartEvent_A3752DX") ? 1 : (int)(A(4) & 0xff)) : 0, &ex);
            if (i) { htab[i].inherit = oa && (oa->attrs & 2); *(u64 *)A(0) = I2H(i); return create && ex ? (NTSTATUS)0x40000000 : ST_OK; } }
        if (!create) return ST_NOT_FOUND;
        int i = h_alloc(H_EVENT); if (!i) return (NTSTATUS)0xC000009A; if (h_caller[i]) h_proto_probe(i); htab[i].attrs = (u32)A(3); htab[i].signaled = (int)(A(4) & 0xff); snprintf(htab[i].path, sizeof htab[i].path, "%s", n);
        /* advapi32 WaitForSCManager (OpenSCManager*) creates Global\SvcctrlStartEvent_A3752DX and waits up to 3 minutes for services.exe to set it.
           There is no SCM here: report it as already started so OpenSCManager fails fast on the RPC instead (Wow.exe stalled 180 s on it). */
        if (strcasestr(n, "SvcctrlStartEvent_A3752DX")) htab[i].signaled = 1;
        htab[i].inherit = oa && (oa->attrs & 2); *(u64 *)A(0) = I2H(i); return ST_OK; }
    if (IS("NtSetEvent") || IS("NtResetEvent") || IS("NtClearEvent") || IS("NtPulseEvent")) return nt_event_op(name, c);
    if (IS("NtQueryEvent")) { struct handle *h = h_get(A(0)); u8 *buf = (u8 *)A(2); if (!h || h->type != H_EVENT) return ST_INVALID_HANDLE; if (A(3) < 8) return ST_INFO_LEN; *(u32 *)buf = h->attrs; *(u32 *)(buf + 4) = (*ev_sig(h)); if (A(4)) *(u32 *)A(4) = 8; return ST_OK; }
    if (IS("NtWaitForSingleObject") || IS("NtWaitForMultipleObjects")) {
        int multi = IS("NtWaitForMultipleObjects"); u32 cnt = multi ? (u32)A(0) : 1; u64 *hs = multi ? (u64 *)A(1) : &A(0); int any = multi ? ((u32)A(2) == 1) : 1; i64p tmo = (i64p)(multi ? A(4) : A(2));
        /* a shared event or semaphore can be signaled by another process while this one has only one thread: poll it until the timeout */
        int shared = 0;
        struct timespec t0; clock_gettime(CLOCK_MONOTONIC, &t0); i64 waited = 0, limit = !tmo ? -1 : *tmo < 0 ? -*tmo : 0;
        if (tmo && *tmo > 0) { struct timespec rt; clock_gettime(CLOCK_REALTIME, &rt); limit = *tmo - (((i64)rt.tv_sec + 11644473600ll) * 10000000 + rt.tv_nsec / 100); if (limit < 0) limit = 0; }
    again:;
        for (u32 k = 0; k < cnt; k++) { struct handle *h = h_get(hs[k]); if (h && ((h->type == H_EVENT && (h->nsid || (h->base && h->fd >= 0))) || (h->type == H_SEMA && h->fd >= 0))) shared = 1; }
        int nsig = 0; int first = -1; aud_poll(); pio_poll();   /* single-threaded: no poller completes a queued overlapped pipe read, so its event never got set (tests/pipemsg.c) */
        for (u32 k = 0; k < cnt; k++) { struct handle *h = h_get(hs[k]); if (!h) return ST_INVALID_HANDLE; if (h->type == H_MUTANT && h->base) h = &htab[(long)h->base - 1]; int sg = (h->type == H_SEMA) ? (h->ss && h->ss->count > 0) : (h->type == H_MUTANT) ? 1 : (h->type == H_EVENT) ? (*ev_sig(h)) : (h->type == H_PROCESS && h != &htab[MAXH-1]) ? ctl_fd_parent_wait(h, tmo) : 1; if (sg) { nsig++; if (first < 0) first = k; } }
        if ((any && nsig) || (!any && nsig == (int)cnt)) {
            int lost = 0;   /* another process can take a semaphore between the check and here */
            for (u32 k = 0; k < cnt; k++) { struct handle *h = h_get(hs[k]); if ((h->type == H_SEMA) && (!any || (int)k == first) && !sem_take(h->ss)) lost = 1; if (h->type == H_EVENT && h->attrs == 1 && (*ev_sig(h)) && (!any || (int)k == first)) (*ev_sig(h)) = 0; }
            if (lost) goto again;
            return any ? (NTSTATUS)first : 0;
        }
        if (shared) { if (limit >= 0 && waited >= limit) return (NTSTATUS)0x102;
            int w = ntk_share_window_open(); usleep(1000); ntk_share_window_close(w); struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); waited = (i64)(t.tv_sec - t0.tv_sec) * 10000000 + (t.tv_nsec - t0.tv_nsec) / 100; goto again; }
        /* an unshared event or semaphore becomes shared if another process pulls it while we sleep: keep looking (at most 5 s unless it does) */
        { int pullable = 0; for (u32 k = 0; k < cnt; k++) { struct handle *h = h_get(hs[k]); if (h && (h->type == H_EVENT || h->type == H_SEMA)) pullable = 1; }
          if (pullable && waited < 50000000 && (limit < 0 || waited < limit)) { int w = ntk_share_window_open(); usleep(1000); ntk_share_window_close(w); struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); waited = (i64)(t.tv_sec - t0.tv_sec) * 10000000 + (t.tv_nsec - t0.tv_nsec) / 100; goto again; }
          if (pullable) { if (!tmo && trace) fprintf(stderr, "   WARNING: infinite wait on unsignaled object (single-threaded): returning TIMEOUT\n"); return (NTSTATUS)0x102; } }
        if (tmo && *tmo < 0) { u64 us = (u64)(-*tmo) / 10; if (us > 5000000) us = 5000000; usleep(us); }
        else if (!tmo && trace) fprintf(stderr, "   WARNING: infinite wait on unsignaled object (single-threaded): returning TIMEOUT\n");
        return (NTSTATUS)0x102;
    }
    if (IS("NtDelayExecution")) { i64p tmo = (i64p)A(1);
        if (apc_alertable) {   /* SleepEx(n, TRUE): a queued APC (an I/O completion routine whose pipe read finishes meanwhile) ends it */
            i64 dl = tmo && *tmo < 0 ? ntk_now100() - *tmo : tmo && *tmo > 0 ? ntk_now100() + 50000000 : ntk_now100();
            for (;;) { pio_poll(); aud_poll(); if (apc_pending(apc_cur_tid())) return (NTSTATUS)0xC0; if (tmo && ntk_now100() >= dl) return ST_OK;
                int w = ntk_share_window_open(); usleep(1000); ntk_share_window_close(w); } }
        if (tmo && *tmo < 0) { u64 us = (u64)(-*tmo) / 10; if (us > 5000000) us = 5000000; int w = ntk_share_window_open(); usleep(us); ntk_share_window_close(w); } return ST_OK; }

    if (IS("NtCreateUserProcess")) {
        u8 *params = (u8 *)A(8), *ci = (u8 *)A(9), *al = (u8 *)A(10);
        char img[512] = ""; u8 *imginfo = NULL; u64 *clientid = NULL;
        if (al) { u64 total = *(u64 *)al; for (u64 o = 8; o + 32 <= total; o += 32) { u64 attr = *(u64 *)(al + o) & 0xffff, sz = *(u64 *)(al + o + 8), val = *(u64 *)(al + o + 16);
            if (attr == 5) u16_to_ascii((u16 *)val, sz / 2, img, sizeof img); else if (attr == 6) imginfo = (u8 *)val; else if (attr == 3) clientid = (u64 *)val; } }
        char hp[1100]; if (nt_to_host(img, hp, sizeof hp) || access(hp, R_OK)) { *(u32 *)(ci + 8) = 1; return ST_NOT_FOUND; }
        int ifd = open(hp, O_RDONLY); u8 mz[0x400]; ssize_t nr = pread(ifd, mz, sizeof mz, 0);
        if (nr < 0x100 || *(u16 *)mz != 0x5a4d) { close(ifd); *(u32 *)(ci + 8) = 3; return (NTSTATUS)0xC000007B; }
        if (imginfo) fill_image_info(ifd, imginfo);
        close(ifd);
        u32 plen = *(u32 *)(params + 0), envsz = (u32)*(u64 *)(params + 0x3f0); u8 *envp = (u8 *)*(u64 *)(params + 0x80);
        if (plen > 0x7000) plen = 0x7000; if (envsz > 0x8000) envsz = 0x8000;
        struct hello_msg hello; int spctl; pid_t pid;
        int stdfd[3]; for (int i = 0; i < 3; i++) { struct handle *sh0 = h_get(*(u64 *)(params + 0x20 + 8 * i)); stdfd[i] = sh0 && sh0->type == H_FILE && sh0->fd >= 0 ? sh0->fd : -1; }
        if (trace) fprintf(stderr, "   spawn %s stdfd=%d,%d,%d handles=%#lx,%#lx,%#lx\n", img, stdfd[0], stdfd[1], stdfd[2], *(u64 *)(params + 0x20), *(u64 *)(params + 0x28), *(u64 *)(params + 0x30));
        if (getenv("NT_PROCLOG")) { u16 cl = *(u16 *)(params + 0x70); u64 cb = *(u64 *)(params + 0x78); if (cb && cb < 0x10000) cb += (u64)params; char cs[1600] = ""; if (cb) u16_to_ascii((u16 *)cb, cl / 2, cs, sizeof cs); fprintf(stderr, "[proc %d] spawn %s cmd=%s\n", (int)getpid(), img, cs); }
        spawn_inherit_all = ((u32)A(6) & 4) != 0;
        int spr = spawn_child(img, params, plen, envp, envsz, &hello, &spctl, &pid, stdfd); spawn_inherit_all = 0; if (spr) return ST_NO_MEMORY;
        int sp[2] = { spctl, -1 };
        int pi = h_alloc(H_PROCESS), ti = h_alloc(H_THREAD);
        htab[pi].pid = pid; htab[pi].ctl = sp[0]; htab[pi].fdsock = last_fdsock; htab[pi].child_peb = hello.peb; htab[pi].child_peb32 = hello.peb32; htab[pi].exit_status = 0x103;
        htab[ti].pid = pid; htab[ti].ctl = sp[0]; htab[ti].attrs = pi;
        *(u64 *)A(0) = I2H(pi); *(u64 *)A(1) = I2H(ti);
        if (clientid) { clientid[0] = hello.pid; clientid[1] = hello.tid; }
        *(u32 *)(ci + 8) = 6; *(u32 *)(ci + 0x10) = 0; *(u64 *)(ci + 0x18) = 0; *(u64 *)(ci + 0x20) = 0;
        *(u64 *)(ci + 0x28) = hello.params; *(u64 *)(ci + 0x38) = hello.peb; *(u32 *)(ci + 0x40) = (u32)hello.peb32;   /* PebAddressWow64: kernel32 CreateProcessInternalW fails an i386 image with STATUS_INVALID_IMAGE_FORMAT (OS error 193) when it is 0 on an x64 system */
        if (trace) fprintf(stderr, "   spawned child pid %d peb %#lx for %s\n", pid, hello.peb, img);
        return ST_OK;
    }

    if (IS("NtCreateProcessEx") || IS("NtCreateProcess")) {
        struct handle *sh = h_get(A(5)); if (!sh || sh->type != H_SECTION) return ST_INVALID_HANDLE;
        struct hello_msg hello; int spctl; pid_t pid;
        spawn_inherit_all = ((u32)A(4) & 4) != 0;
        int spr = spawn_child(sh->path, NULL, 0, NULL, 0, &hello, &spctl, &pid, NULL); spawn_inherit_all = 0; if (spr) return ST_NO_MEMORY;
        int pi = h_alloc(H_PROCESS); htab[pi].pid = pid; htab[pi].ctl = spctl; htab[pi].fdsock = last_fdsock; htab[pi].child_peb = hello.peb; htab[pi].child_peb32 = hello.peb32; htab[pi].exit_status = 0x103;
        htab[pi].attrs = hello.tid; *(u64 *)A(0) = I2H(pi); *(u64 *)(teb + 0x28) = hello.peb;
        if (peb32 && hello.peb32) *(u32 *)(teb + 0x2000 + 0x14) = (u32)hello.peb32; /* 32-bit kernel32 reads the child PEB32 from TEB32.ArbitraryUserPointer */
        else if (peb32) {   /* 32-bit parent, native child: kernel32 writes PARAMS32 through a 32-bit "PEB" pointer; give it a low page in the child, which converts it at resume */
            struct { char c; u64 base, size; u32 a, b; u64 zb; } __attribute__((packed)) cmd = { 'A', 0, 0x1000, 0x3000, 4, 0x7fffffff };
            struct { i32 st; u64 base, size; u32 old; } __attribute__((packed)) rp;
            if (write(spctl, &cmd, sizeof cmd) == sizeof cmd && read(spctl, &rp, sizeof rp) == sizeof rp && !rp.st && rp.base && rp.base < 0x80000000ull) {
                char l = 'L'; write(spctl, &l, 1); write(spctl, &rp.base, 8); *(u32 *)(teb + 0x2000 + 0x14) = (u32)rp.base; }
        }
        if (trace) fprintf(stderr, "   spawned (empty) child pid %d peb %#lx for %s\n", pid, hello.peb, sh->path);
        return ST_OK;
    }
    if (IS("NtCreateThread")) {
        struct handle *ph = h_get(A(3)); if (!ph || ph->type != H_PROCESS || ph == &htab[MAXH-1]) return ST_INVALID_HANDLE;
        u64 *cid = (u64 *)A(4); u8 *ctx = (u8 *)A(5), *itcb = (u8 *)A(6); int susp = (int)(A(7) & 0xff);
        char cc = 'C'; write(ph->ctl, &cc, 1); write(ph->ctl, ctx, 0x4d0); write(ph->ctl, itcb, 0x28);
        int ti = h_alloc(H_THREAD); htab[ti].pid = ph->pid; htab[ti].ctl = ph->ctl; htab[ti].attrs = H2I(A(3));
        *(u64 *)A(0) = I2H(ti); if (cid) { cid[0] = NTID(ph->pid); cid[1] = ph->attrs; }
        if (!susp) { char r = 'R'; write(ph->ctl, &r, 1); htab[ti].signaled = 1; }
        return ST_OK;
    }
    if (IS("NtResumeThread")) {
        struct handle *h = h_get(A(0)); if (!h || h->type != H_THREAD) return ST_INVALID_HANDLE;
        if (A(1)) *(u32 *)A(1) = 1;
        if (getenv("NT_DBGCHILD")) fprintf(stderr, "[resume] h=%#lx pid=%d ctl=%d signaled=%d\n", (u64)A(0), h->pid, h->ctl, h->signaled);
        if (h->pid > 0 && h->ctl > 0 && !h->signaled) { char r = 'R'; write(h->ctl, &r, 1); h->signaled = 1; }
        return ST_OK;
    }
    if (IS("NtReadVirtualMemory") || IS("NtWriteVirtualMemory")) {
        struct handle *h = h_get(A(0)); int wr = IS("NtWriteVirtualMemory"); u64 addr = A(1), buf = A(2), n = A(3); u64 *ret = (u64 *)A(4);
        if (!h) return ST_INVALID_HANDLE;
        if (h == &htab[MAXH-1]) {   /* self: dbghelp/crash handlers probe bad addresses (e.g. 0x4) -> must fail, not fault ntlayer */
            struct iovec l = { (void *)buf, n }, rm = { (void *)addr, n };
            ssize_t r = wr ? process_vm_writev(getpid(), &l, 1, &rm, 1, 0) : process_vm_readv(getpid(), &l, 1, &rm, 1, 0);
            if (r < 0 && wr && errno == EFAULT) { r = -1; }
            if (ret) *ret = r > 0 ? r : 0;
            if (r == (ssize_t)n) return ST_OK;
            return r > 0 ? (NTSTATUS)0x8000000D : (NTSTATUS)0xC0000005; }   /* STATUS_PARTIAL_COPY / ACCESS_VIOLATION */
        if (h->type != H_PROCESS) return ST_INVALID_HANDLE;
        struct iovec l = { (void *)buf, n }, rm = { (void *)addr, n };
        ssize_t r = wr ? process_vm_writev(h->pid, &l, 1, &rm, 1, 0) : process_vm_readv(h->pid, &l, 1, &rm, 1, 0);
        if (r < 0) { if (trace) fprintf(stderr, "   process_vm %s failed: %s\n", wr ? "write" : "read", strerror(errno)); return (NTSTATUS)0xC0000005; }
        if (ret) *ret = r; return ST_OK;
    }
    if (IS("NtOpenProcess") && A(0) && A(3)) { /* our own children (ipc_channel_win "privileged handle"): hand out a copy of the spawn handle */
        u64 cpid = *(u64 *)A(3); H_EACH(i, 1) if (htab[i].type == H_PROCESS && htab[i].pid > 0 && NTID(htab[i].pid) == cpid) {
            int n = h_alloc(H_PROCESS); if (!n) return ST_NO_MEMORY; htab[n] = htab[i]; htab[n].inherit = 0; *(u64 *)A(0) = I2H(n); return ST_OK; } }
    if (IS("NtOpenProcess") && A(0) && A(3)) { u64 cpid = *(u64 *)A(3); if (getenv("NT_UNIMPL")) fprintf(stderr, "[unimpl] NtOpenProcess cid=%llu self=%llu ppid=%llu\n", (unsigned long long)cpid, (unsigned long long)NTID(getpid()), (unsigned long long)NTID(getppid()));
        if (cpid == NTID(getpid())) { int n = h_alloc(H_PROCESS); if (!n) return ST_NO_MEMORY; htab[n].pid = h_mypid(); htab[n].fd = -1; htab[n].ctl = -1; htab[n].exit_status = 0x103; htab[n].inherit = A(2) && (((struct objattr *)A(2))->attrs & 2); *(u64 *)A(0) = I2H(n); return ST_OK; }   /* a real handle, not -1 (callers test for INVALID_HANDLE_VALUE) */
        if (child_mode && cpid == NTID(getppid())) { int n = h_alloc(H_PROCESS); if (!n) return ST_NO_MEMORY; htab[n].pid = getppid(); htab[n].exit_status = 0x103; htab[n].ctl = -1; *(u64 *)A(0) = I2H(n); return ST_OK; }
        if (cpid && !(cpid & 3) && peer_proc_image((int)(cpid / 4), NULL, 0, NULL)) { int n = h_alloc(H_PROCESS); if (!n) return ST_NO_MEMORY; htab[n].pid = (int)(cpid / 4); htab[n].exit_status = 0x103; htab[n].ctl = -1; *(u64 *)A(0) = I2H(n); return ST_OK; } }
    if (IS("NtOpenProcess") || IS("NtOpenThread")) return ST_ACCESS_DENIED;
    if (IS("NtDuplicateObject")) {
        { /* source handle lives in another (child) process: ipc_channel_win's privileged side pulls handles the child "leaked"
             with DuplicateHandle(child, h, self, .., CLOSE_SOURCE).  htab sits at the same address in every process (static no-pie),
             so read the entry with process_vm_readv and fetch its fd with pidfd_getfd. */
          struct handle *sp = h_get(A(0));
          if (sp && sp != &htab[MAXH-1] && sp->type == H_PROCESS && sp->pid > 0) {
            int ri = H2I(A(1)); struct handle rh; u64 *out = (u64 *)A(3);
            if (ri <= 0 || ri >= MAXH - 2) return ST_INVALID_HANDLE;
            struct iovec l = { &rh, sizeof rh }, rv = { &htab[ri], sizeof rh };
            /* close without taking a copy: the owner does it, so that its fd really closes (a pipe's other end then sees EOF) */
            if (!out && ((u32)A(6) & 1) && share_request(sp->pid, ri, SHARE_CLOSE, NULL, NULL)) return ST_OK;
            /* Yama stops a child from reading its parent's memory: the owner answers itself. It also shares an event, semaphore or mutant it
               never shared, whose state is otherwise private memory. */
            int sfd = -1, seen = process_vm_readv(sp->pid, &l, 1, &rv, 1, 0) == (ssize_t)sizeof rh;
            if (out && (!seen || (sync_type(rh.type) && rh.fd < 0 && !(rh.type == H_EVENT && rh.base)))) {
                struct handle got; if (share_request(sp->pid, ri, SHARE_GET, &got, &sfd)) { rh = got; if (rh.type == H_MUTANT) rh.base = NULL; seen = 1; } }
            if (!seen || rh.type == H_NONE || rh.type == H_RESV) { PTR("dup pull idx %d from pid %d failed\n", ri, sp->pid); if (sfd >= 0) close(sfd); return ST_INVALID_HANDLE; }
            int nfd = sfd;
            if (rh.fd >= 0 && nfd < 0) { int pfd = (int)syscall(SYS_pidfd_open, sp->pid, 0); nfd = pfd >= 0 ? (int)syscall(SYS_pidfd_getfd, pfd, rh.fd, 0) : -1; if (pfd >= 0) close(pfd);
                if (nfd < 0) { PTR("dup pull fd %d from pid %d: %s\n", rh.fd, sp->pid, strerror(errno)); return ST_ACCESS_DENIED; } }
            int sig = rh.signaled;
            if (rh.type == H_EVENT && !rh.base && rh.sigp) { struct iovec l2 = { &sig, sizeof sig }, r2 = { rh.sigp, sizeof sig }; process_vm_readv(sp->pid, &l2, 1, &r2, 1, 0); }
            if (rh.type == H_MUTANT && rh.base) { struct handle oh; struct iovec l2 = { &oh, sizeof oh }, r2 = { &htab[(long)rh.base - 1], sizeof oh }; if (process_vm_readv(sp->pid, &l2, 1, &r2, 1, 0) == (ssize_t)sizeof oh) sig = oh.signaled; }
            u8 *nb = NULL; if (rh.type == H_EVENT && rh.base && nfd >= 0) { nb = mmap(0, 4096, PROT_READ | PROT_WRITE, MAP_SHARED, nfd, 0); if (nb == MAP_FAILED) nb = NULL; }
            struct sstate *nss = NULL; if (rh.type == H_SEMA && out) { void *sb = nfd >= 0 ? mmap(0, 4096, PROT_READ | PROT_WRITE, MAP_SHARED, nfd, 0) : MAP_FAILED;
                if (sb != MAP_FAILED) nss = sb; else if ((nss = calloc(1, sizeof *nss))) { struct iovec l2 = { nss, sizeof *nss }, r2 = { rh.ss, sizeof *nss }; if (process_vm_readv(sp->pid, &l2, 1, &r2, 1, 0) != (ssize_t)sizeof *nss) nss->count = 0; } }
            if (!out) { if (nfd >= 0) close(nfd); if ((u32)A(6) & 1) { int none = H_NONE; struct iovec l3 = { &none, sizeof none }, r3 = { &htab[ri].type, sizeof none }; process_vm_writev(sp->pid, &l3, 1, &r3, 1, 0); } return ST_OK; }
            int i = h_alloc(rh.type); if (!i) { if (nfd >= 0) close(nfd); return ST_NO_MEMORY; }
            htab[i] = rh; h_share(&htab[i]); ns_hold(&htab[i]); htab[i].fd = nfd; htab[i].base = nb; htab[i].sigp = NULL; htab[i].dnames = NULL; htab[i].dn = htab[i].dpos = 0; memset(&htab[i].pe, 0, sizeof htab[i].pe);
            htab[i].signaled = sig; htab[i].inherit = ((u32)A(5) & 2) ? 1 : 0; htab[i].iocp = 0; htab[i].iocp_key = 0; htab[i].fdsock = 0; htab[i].ms = NULL; htab[i].ss = nss; htab[i].xpl = 0;
            /* a shared mutant maps its memfd page; if the owner could not be asked to share it, the copy starts free */
            if (rh.type == H_MUTANT) { void *mb = nfd >= 0 ? mmap(0, 4096, PROT_READ | PROT_WRITE, MAP_SHARED, nfd, 0) : MAP_FAILED; htab[i].ms = mb != MAP_FAILED ? mb : calloc(1, sizeof(struct mstate)); }
            if (((u32)A(6) & 1) && !share_request(sp->pid, ri, SHARE_CLOSE_COPIED, NULL, NULL)) { int none = H_NONE; struct iovec l3 = { &none, sizeof none }, r3 = { &htab[ri].type, sizeof none }; process_vm_writev(sp->pid, &l3, 1, &r3, 1, 0); }
            PTR("dup pull idx %d type %d fd %d->%d path=%.60s from pid %d -> local %d\n", ri, rh.type, rh.fd, nfd, rh.path, sp->pid, i);
            *out = I2H(i); return ST_OK; } }
        struct handle *src = h_get(A(1)); u64 *out = (u64 *)A(3); if ((u32)A(6) & 1) hc_dupcs++;
        if (!src) return ST_INVALID_HANDLE; if (!out) { if (((u32)A(6) & 1) && src < &htab[MAXH-2] && src->type != H_OTHER) { dpend_on_close(src); h_unarm(src); if (src->fd >= 0) close(src->fd); ns_drop(src); src->type = H_NONE; } return ST_OK; }
        { struct handle *tp0 = h_get(A(2)); if (tp0 && tp0 != &htab[MAXH-1]) PTR("dup xproc src=0x%lx type=%d fd=%d path=%.60s\n", (unsigned long)A(1), src->type, src->fd, src->path); }
        if (src >= &htab[MAXH-2]) { int i = h_alloc(src == &htab[MAXH-1] ? H_PROCESS : H_THREAD); if (src == &htab[MAXH-1] && i) { htab[i].pid = h_mypid(); htab[i].ctl = -1; htab[i].exit_status = 0x103; } if (i) htab[i].inherit = ((u32)A(5) & 2) ? 1 : 0; *out = I2H(i); return ST_OK; }
        if (src->type == H_SECTION && src->nodacl && src->gaccv && !((u32)A(6) & 2) && !((u32)A(4) & 0x02000000)
            && (sec_map_generic((u32)A(4)) & ~src->gacc & ~(0x100000u | 0x20000 | 0x40000))) return (NTSTATUS)0xC0000022;   /* see sd_empty_dacl */
        { struct handle *tp = h_get(A(2)); if (tp && tp != &htab[MAXH-1] && tp->type == H_PROCESS && tp->pid > 0 && src->type == H_EVENT) ev_share(src);   /* cross-process event: shared memfd page */
          if (tp && tp != &htab[MAXH-1] && tp->type == H_PROCESS && tp->pid > 0 && (((src->type == H_SECTION || src->type == H_FILE || src->type == H_EVENT) && src->fd >= 0) || src->type == H_SEMA || src->type == H_MUTANT)) { if (src->type != H_EVENT) sync_share(src);
            struct handle sx = *src; dup_gacc(src, &sx, (u32)A(4), (u32)A(6)); int own = src->type != H_SECTION && sx.gacc == src->gacc;
            if (!own) h_share(src);   /* inject_handle marks the slot it is given; a copy has none */
            int ix = inject_handle(tp, own ? src : &sx); PTR("dup inject type %d fd %d -> pid %d (tp idx %ld) fdsock %d: idx %d\n", src->type, src->fd, tp->pid, (long)(tp - htab), tp->fdsock, ix); if (ix) { *out = I2H(ix); if ((u32)A(6) & 1) { h_unarm(src); if (src->fd >= 0) close(src->fd); ns_drop(src); src->type = H_NONE; } return ST_OK; } } }
        if (src->type == H_EVENT && !src->base && !src->sigp) { src->sigp = malloc(sizeof(int)); *src->sigp = src->signaled; }
        if ((u32)A(6) & 1) { hc_dupcs_ign++; struct handle *tq = h_get(A(2)); if (tq && tq != &htab[MAXH-1]) hc_dupx_fall++; }
        int i = h_alloc(src->type); if (!i) return (NTSTATUS)0xC000009A; htab[i] = *src; ns_hold(&htab[i]);
        dup_gacc(src, &htab[i], (u32)A(4), (u32)A(6)); if (src->fd >= 0) { h_share(src); htab[i].fd = dup(src->fd); h_share(&htab[i]); } if (!((u32)A(6) & 4)) htab[i].inherit = ((u32)A(5) & 2) ? 1 : 0; *out = I2H(i);
        if (((u32)A(6) & 1) && src->type != H_OTHER) { h_unarm(src); if (src->fd >= 0) close(src->fd); ns_drop(src); src->type = H_NONE; h_closed[src - htab].tid = (int)syscall(SYS_gettid); h_closed[src - htab].how = 'D'; }  /* DUPLICATE_CLOSE_SOURCE: the object lives on in the copy */
        return ST_OK;
    }
    if (IS("NtOpenProcessToken") || IS("NtOpenProcessTokenEx") || IS("NtOpenThreadToken") || IS("NtOpenThreadTokenEx")) { if (IS("NtOpenThreadToken") || IS("NtOpenThreadTokenEx")) { struct handle *t = (i64)A(0) == -2 ? NULL : h_get(A(0)); if ((i64)A(0) == -2 ? !self_imptoken : (!t || t->type != H_THREAD || !t->imptoken)) return (NTSTATUS)0xC000007C; int i = h_alloc(H_TOKEN); htab[i].imptoken = 1 + 2; *(u64 *)A(IS("NtOpenThreadToken") ? 3 : 4) = I2H(i); return ST_OK; } int i = h_alloc(H_TOKEN); *(u64 *)A(IS("NtOpenProcessToken") ? 2 : 3) = I2H(i); return ST_OK; }
    if (IS("NtDuplicateToken") || IS("NtFilterToken")) { struct handle *t = h_get(A(0)); if (!t || t->type != H_TOKEN) return ST_INVALID_HANDLE; int imp = t->imptoken;
        /* token handles remember primary vs impersonation (imptoken = 1 + SECURITY_IMPERSONATION_LEVEL): NtDuplicateToken(.., ObjectAttributes, EffectiveOnly, TokenType, &New) takes
           the level from ObjectAttributes->SecurityQualityOfService. kernelbase CheckTokenMembership(token) fails ERROR_NO_IMPERSONATION_TOKEN on a primary token, so Omaha's
           IsUserAdmin (ImpersonateSelf, OpenThreadToken, CheckTokenMembership) said "not admin" and the WebView2 handoff failed with E_ACCESSDENIED. */
        if (IS("NtDuplicateToken")) { if ((u32)A(4) == 2) { u8 *oa = (u8 *)A(2); u8 *q = oa ? *(u8 **)(oa + 0x28) : NULL; u32 lvl = q ? *(u32 *)(q + 4) : 2; imp = 1 + (lvl > 3 ? 2 : lvl); } else imp = 0; }
        int i = h_alloc(H_TOKEN); htab[i].imptoken = imp; *(u64 *)A(5) = I2H(i); return ST_OK; }
    if (IS("NtAdjustPrivilegesToken") || IS("NtAdjustGroupsToken")) { struct handle *t = h_get(A(0)); if (!t || t->type != H_TOKEN) return ST_INVALID_HANDLE;  /* accepted, not enforced; PreviousState reported empty */
        if (A(4) && (u32)A(3) >= 4) *(u32 *)A(4) = 0; if (A(5)) *(u32 *)A(5) = 4; return ST_OK; }
    if (IS("NtSetInformationToken")) { struct handle *t = h_get(A(0)); return t && t->type == H_TOKEN ? ST_OK : ST_INVALID_HANDLE; }  /* sandbox sets TokenDefaultDacl/IntegrityLevel on the restricted token: accept, tokens are not enforced */
    if (IS("NtQuerySecurityObject")) { /* minimal self-relative SD: owner/group S-1-5-18, empty DACL/SACL (sandbox AlternateDesktop/GetSecurityInfo) */
        u32 si = (u32)A(1), len = (u32)A(3), need = 20; u8 sd[256] = { 1, 0 }; u16 ctl = 0x8000;
        static const u8 sys[12] = { 1, 1, 0, 0, 0, 0, 0, 5, 18, 0, 0, 0 }, acl[8] = { 2, 0, 8, 0, 0, 0, 0, 0 };
        /* Files under C:\Windows get Windows' real system-file SD (owner TrustedInstaller, DACL TI full / SYSTEM,Admins,Users read+execute), so
           SfcIsFileProtected answers TRUE for protected system DLLs like on Windows. Wow_loader's checker SfcIsFileProtected()s system32\COMCTL32.dll;
           FALSE sent it down a hash/verify path that ended in c00000e5 e1d05001/0x1100 ~30 s in. NT_SDTI=0 restores the old minimal SD. */
        { static int sdti = -1; if (sdti < 0) { const char *e = getenv("NT_SDTI"); sdti = !(e && *e == '0'); }
          struct handle *h = sdti ? h_get(A(0)) : NULL; if (h && getenv("NT_SDTI_LOG")) fprintf(stderr, "[sdti] h=%#llx type=%d path=%s\n", (unsigned long long)A(0), h->type, h->path);
          if (h && h < &htab[MAXH-2] && h->type == H_FILE && (strcasestr(h->path, "C:\\windows\\") || strcasestr(h->path, "/c/windows/"))) {
            static const u8 ti[32] = { 1, 6, 0, 0, 0, 0, 0, 5, 80, 0, 0, 0, 0xb5, 0x89, 0xfb, 0x38, 0x19, 0x84, 0xc2, 0xcb, 0x5c, 0x6c, 0x23, 0x6d, 0x57, 0x00, 0x77, 0x6e, 0xc0, 0x02, 0x64, 0x87 };
            static const u8 adm[16] = { 1, 2, 0, 0, 0, 0, 0, 5, 32, 0, 0, 0, 0x20, 2, 0, 0 }, usr[16] = { 1, 2, 0, 0, 0, 0, 0, 5, 32, 0, 0, 0, 0x21, 2, 0, 0 };
            if (si & 1) { *(u32 *)(sd + 4) = need; memcpy(sd + need, ti, 32); need += 32; }
            if (si & 2) { *(u32 *)(sd + 8) = need; memcpy(sd + need, sys, 12); need += 12; }
            if (si & 4) { u8 *a = sd + need; u32 o = 8; ctl |= 0x1004; *(u32 *)(sd + 16) = need;
                const u8 *sids[4] = { ti, sys, adm, usr }; const u32 sl[4] = { 32, 12, 16, 16 }, mk[4] = { 0x1f01ff, 0x1200a9, 0x1200a9, 0x1200a9 };
                for (int i = 0; i < 4; i++) { a[o] = 0; a[o + 1] = 0; *(u16 *)(a + o + 2) = 8 + sl[i]; *(u32 *)(a + o + 4) = mk[i]; memcpy(a + o + 8, sids[i], sl[i]); o += 8 + sl[i]; }
                a[0] = 2; a[1] = 0; *(u16 *)(a + 2) = o; *(u16 *)(a + 4) = 4; *(u16 *)(a + 6) = 0; need += o; }
            if (si & 8) { ctl |= 0x10; *(u32 *)(sd + 12) = need; memcpy(sd + need, acl, 8); need += 8; }
            *(u16 *)(sd + 2) = ctl; if (A(4)) *(u32 *)A(4) = need;
            if (len < need) return 0xC0000023; memcpy((void *)A(2), sd, need); return ST_OK; } }
        if (si & 1) { *(u32 *)(sd + 4) = need; memcpy(sd + need, sys, 12); need += 12; }
        if (si & 2) { *(u32 *)(sd + 8) = need; memcpy(sd + need, sys, 12); need += 12; }
        if (si & 0x18) { ctl |= 0x10; *(u32 *)(sd + 12) = need; memcpy(sd + need, acl, 8); need += 8; }
        if (si & 4) { ctl |= 0x4; *(u32 *)(sd + 16) = need; memcpy(sd + need, acl, 8); need += 8; }
        *(u16 *)(sd + 2) = ctl; if (A(4)) *(u32 *)A(4) = need;
        if (len < need) return 0xC0000023; memcpy((void *)A(2), sd, need); return ST_OK; }
    if (IS("NtSetSecurityObject")) return ST_OK;  /* not enforced */
    if (IS("NtAccessCheck")) {
        /* (SecurityDescriptor, ClientToken, DesiredAccess, GenericMapping, PrivilegeSet, PrivilegeSetLength, GrantedAccess, AccessStatus): security is not
           enforced, so everything asked for is granted (generic bits mapped, MAXIMUM_ALLOWED -> GenericAll). Battle.net's agent AccessChecks its install dir. */
        u32 want = (u32)A(2); u32 *gm = (u32 *)A(3), *psl = (u32 *)A(5);
        if (!A(0) || !A(6) || !A(7) || !psl) return 0xC000000D;
        if (*psl < 8) { *psl = 8; return 0xC0000023; }
        if (A(4)) { *(u32 *)A(4) = 0; *(u32 *)(A(4) + 4) = 0; } *psl = 8;
        if (want & 0x02000000) want = (want & ~0x02000000u) | 0x10000000u;
        u32 g = want & 0x00ffffffu | (want & 0x0f000000u);   /* standard/specific + ACCESS_SYSTEM_SECURITY etc */
        if (gm) { if (want & 0x80000000u) g |= gm[0]; if (want & 0x40000000u) g |= gm[1]; if (want & 0x20000000u) g |= gm[2]; if (want & 0x10000000u) g |= gm[3]; }
        else g |= want & 0xf0000000u;
        *(u32 *)A(6) = g ? g : want; *(u32 *)A(7) = 0; return ST_OK; }
    if (IS("NtQueryInformationToken")) {
        u32 cls = (u32)A(1), blen = (u32)A(3); u8 *b = (u8 *)A(2); u32 need = 0;
        int timp = 0; { i64 th = (i64)A(0); if (th == -5 || (th == -6 && self_imptoken)) timp = 1 + 2; else if (th > 0) { struct handle *t = h_get(A(0)); if (t && t->type == H_TOKEN) timp = t->imptoken; } }
        static const u8 sid[16] = {1,2,0,0,0,0,0,5, 32,0,0,0, 32,2,0,0}; /* S-1-5-32-544 */
        switch (cls) {
        case 1: need = 16 + 16; if (blen >= need) { memset(b, 0, need); *(u64 *)b = (u64)(b + 16); memcpy(b + 16, sid, 16); *(u64 *)(b+8)=0; } break; /* TokenUser: SID_AND_ATTRIBUTES is 16 bytes on x64, SID at b+16 -> 32 total (was 24: 8-byte heap overflow, FreeHintBitmap assert heap.c:594) */
        case 8: need = 4; if (blen >= need) *(u32 *)b = timp ? 2 : 1; break;    /* TokenType: TokenImpersonation for thread tokens and impersonation duplicates */
        case 9: need = 4; if (blen >= need) *(u32 *)b = timp ? timp - 1 : 0; break; /* impersonation level */
        case 20: need = 4; if (blen >= need) *(u32 *)b = 1; break;         /* TokenElevation */
        case 2: need = 40; if (blen >= need) { memset(b, 0, need); *(u32 *)b = 1; *(u64 *)(b + 8) = (u64)(b + 24); *(u32 *)(b + 16) = 0xF; memcpy(b + 24, sid, 16); } break;   /* TokenGroups: empty; >= offsetof(TOKEN_GROUPS, Groups) or wow64 NtQueryInformationToken computes a negative SID length */
        case 3: need = 16; if (blen >= need) { *(u32 *)b = 1; *(u32 *)(b + 4) = 23; *(u32 *)(b + 8) = 0; *(u32 *)(b + 12) = 3; } break; /* TokenPrivileges: SeChangeNotifyPrivilege (LUID 23) enabled, like every real token.
             Must be >= sizeof(TOKEN_PRIVILEGES): chromium AccessToken::RemoveAllPrivileges (Utility Generic / audio decoder sandbox) fails silently on a
             4-byte reply and SpawnTarget then reports the stale ERROR_INSUFFICIENT_BUFFER from the size probe. */
        case 4: case 5: need = 8 + 16; if (blen >= need) { *(u64 *)b = (u64)(b + 8); memcpy(b + 8, sid, 16); } break; /* Owner / PrimaryGroup */
        case 6: need = 16; if (blen >= need) { *(u64 *)b = (u64)(b + 8); memset(b + 8, 0, 8); b[8] = 2; *(u16 *)(b + 10) = 8; } break; /* TokenDefaultDacl: empty ACL (sandbox RestrictedToken) */
        case 28: need = 24 + 20; if (blen >= need) { memset(b, 0, need); *(u32 *)b = 1; *(u64 *)(b + 8) = (u64)(b + 24); *(u32 *)(b + 16) = 0xC0000007; u8 *q = b + 24; q[0] = 1; q[1] = 3; q[7] = 5; *(u32 *)(q + 8) = 5; *(u32 *)(q + 16) = 0x1234; } break; /* TokenLogonSid S-1-5-5-0-4660 */
        case 31: need = 8; if (blen >= need) *(u64 *)b = 0; break;        /* AppContainerSid none */
        case 29: need = 4; if (blen >= need) *(u32 *)b = 0; break;        /* IsAppContainer */
        case 18: need = 4; if (blen >= need) *(u32 *)b = 0; break;         /* TokenOrigin-ish/session */
        case 12: need = 4; if (blen >= need) *(u32 *)b = 1; break;         /* TokenSessionId */
        case 25: need = 16 + 12; if (blen >= need) { memset(b, 0, need); *(u64 *)b = (u64)(b + 16); u8 *q = b + 16; q[0]=1; q[1]=1; q[7]=16; *(u32 *)(q+8)=0x2000; *(u32 *)(b+8)=0x20; } break; /* integrity medium; 16-byte SID_AND_ATTRIBUTES + 12-byte SID (was 20: overflow) */
        default: return ST_NOTIMPL;
        }
        if (A(4)) *(u32 *)A(4) = need;
        return blen < need ? 0xC0000023 : ST_OK;  /* STATUS_BUFFER_TOO_SMALL like the real kernel (advapi32 CreateProcessAsUser and chromium's GetTokenInformation wrapper insist on it) */
    }
    if (IS("NtFlushVirtualMemory")) {   /* FlushViewOfFile: write a mapped file view's dirty pages back (SQLite calls it at every commit of a memory-mapped database) */
        u64 *pbase = (u64 *)A(1), *psize = (u64 *)A(2);
        if (!pbase || !psize) return ST_INVALID_PARAM;
        if (A(0) != (u64)-1 && A(0) != 0) { struct handle *ph = h_get(A(0)); if (!ph || ph->type != H_PROCESS) return ST_INVALID_HANDLE; }
        u64 b = *pbase & ~0xfffULL, e = *psize ? ((*pbase + *psize + 0xfff) & ~0xfffULL) : b + 0x1000;
        if (A(0) == (u64)-1 || A(0) == 0) {
            int rr = msync((void *)b, e - b, MS_SYNC);
            if (rr && errno == ENOMEM) return (NTSTATUS)0xC0000019;   /* STATUS_NOT_MAPPED_VIEW */
        }
        *pbase = b; *psize = e - b;
        if (A(3)) put_iosb(A(3), 0, 0);
        return ST_OK;
    }
    if (IS("NtFlushInstructionCache") || IS("NtYieldExecution") || IS("NtTestAlert") || IS("NtSetEaFile")) return ST_OK;

    if (IS("NtAddAtom") || IS("NtFindAtom")) {
        u16 *nm = (u16 *)A(0); u32 len = (u32)A(1); u16 *outatom = (u16 *)A(2); int add = IS("NtAddAtom");
        static struct { char name[256]; u16 atom; int refs; } atoms[2048]; static int natoms; static u16 nextatom = 0xC000;
        char key[256]; if (len / 2 >= sizeof key) return (NTSTATUS)0xC0000106; u16_to_ascii(nm, len / 2, key, sizeof key);
        if (len == 0) return ST_INVALID_PARAM;
        { u32 st; if (ntk_global_atom(nm, len / 2, add, outatom, &st)) return (NTSTATUS)st; }
        for (int i = 0; i < natoms; i++) if (!strcasecmp(atoms[i].name, key)) { if (add) atoms[i].refs++; if (outatom) *outatom = atoms[i].atom; return ST_OK; }
        if (!add) return ST_NOT_FOUND;
        if (natoms >= 2048) return ST_NO_MEMORY;
        snprintf(atoms[natoms].name, sizeof atoms[natoms].name, "%s", key); atoms[natoms].atom = nextatom++; atoms[natoms].refs = 1;
        if (outatom) *outatom = atoms[natoms].atom; natoms++; return ST_OK;
    }
    if (IS("NtDeleteAtom")) { u32 st; if (ntk_global_atom(NULL, 0, -1, (u16 *)&(u16){(u16)A(0)}, &st)) return (NTSTATUS)st; return ST_OK; }
    if (IS("NtQueryInformationAtom") && (u32)A(1) == 0) {
        u32 st; if (ntk_query_atom((u16)A(0), (void *)A(2), (u32)A(3), (u32 *)A(4), &st)) return (NTSTATUS)st;
    }
    if (IS("NtPowerInformation") && A(0) == 5 /* SystemBatteryState */ && A(3) && A(4) >= 0x20) {
        memset((void *)A(3), 0, 0x20); ((u8 *)A(3))[0] = 1; /* AcOnLine, no battery */ return ST_OK; }
    if (IS("NtQueryDefaultLocale")) { *(u32 *)A(1) = 0x409; return ST_OK; }
    if (IS("NtQueryDefaultUILanguage") || IS("NtQueryInstallUILanguage")) { *(u16 *)A(0) = 0x409; return ST_OK; }
    if (IS("NtSetValueKey") || IS("NtEnumerateKey") || IS("NtEnumerateValueKey")) return ST_NOT_FOUND;
    if (IS("NtQueryDirectoryFile")) {
        struct handle *h = h_get(A(0)); u64 iosb = A(4); u8 *buf = (u8 *)A(5); u32 len = (u32)A(6), cls = (u32)A(7); int single = (int)(A(8) & 0xff); struct ustr *fn = (struct ustr *)A(9); int restart = (int)(A(10) & 0xff);
        if (!h || h->type != H_DIR) return ST_INVALID_HANDLE;
        if (!h->dstarted || restart) {
            if (h->dnames) { for (int i = 0; i < h->dn; i++) free(h->dnames[i]); free(h->dnames); }
            h->dnames = NULL; h->dn = 0; h->dpos = 0; h->dstarted = 1;
            snprintf(h->dpat, sizeof h->dpat, "*");
            if (fn && fn->len) { char t[260]; u16_to_ascii(fn->buf, fn->len / 2, t, sizeof t); for (char *p = t; *p; p++) { if (*p == '<') *p = '*'; else if (*p == '>') *p = '?'; else if (*p == '"') *p = '.'; } snprintf(h->dpat, sizeof h->dpat, "%s", t); }
            char hp[1100]; if (nt_to_host(h->path, hp, sizeof hp)) return ST_NOT_FOUND;
            DIR *d = opendir(hp); if (!d) return ST_ACCESS_DENIED; struct dirent *e; int cap = 0;
            while ((e = readdir(d))) { if (fnmatch(h->dpat, e->d_name, FNM_CASEFOLD)) continue; if (h->dn == cap) { cap = cap ? cap * 2 : 32; h->dnames = realloc(h->dnames, cap * sizeof(char *)); } h->dnames[h->dn++] = strdup(e->d_name); }
            closedir(d);
            if (h->dn == 0) return (NTSTATUS)0xC000000F;
        }
        if (h->dpos >= h->dn) return (NTSTATUS)0x80000006;
        char hp[1100]; nt_to_host(h->path, hp, sizeof hp);
        u32 off = 0, last = 0, cnt = 0;
        while (h->dpos < h->dn) {
            char *nm = h->dnames[h->dpos]; int nl = strlen(nm);
            u32 hdr = cls == 1 ? 0x40 : cls == 2 ? 0x44 : cls == 3 ? 0x5e : cls == 12 ? 0xc : cls == 37 ? 0x68 : 0;
            if (!hdr) return ST_INVALID_PARAM;
            u32 need = (hdr + nl * 2 + 7) & ~7u;
            if (off + need > len) { if (!cnt) return (NTSTATUS)0x80000005; break; }
            u8 *p = buf + off; memset(p, 0, need);
            char full[1400]; snprintf(full, sizeof full, "%s/%s", hp, nm); struct stat st; if (stat(full, &st)) memset(&st, 0, sizeof st);
            u64 ft = ((u64)st.st_mtime + 11644473600ull) * 10000000ull; int isdir = S_ISDIR(st.st_mode);
            if (cls == 12) { *(u32 *)(p + 8) = nl * 2; }
            else {
                *(u64 *)(p + 8) = ft; *(u64 *)(p + 0x10) = ft; *(u64 *)(p + 0x18) = ft; *(u64 *)(p + 0x20) = ft;
                *(u64 *)(p + 0x28) = st.st_size; *(u64 *)(p + 0x30) = (st.st_size + 4095) & ~4095ull;
                *(u32 *)(p + 0x38) = nm[0] == '.' && strcmp(nm, ".") && strcmp(nm, "..") ? (isdir ? 0x12 : 0x2) : isdir ? 0x10 : 0x80;   /* host dotfiles are FILE_ATTRIBUTE_HIDDEN, like Wine */
                *(u32 *)(p + 0x3c) = nl * 2;
                if (cls == 37) *(u64 *)(p + 0x60) = st.st_ino;
            }
            u16 *w = (u16 *)(p + hdr); for (int i = 0; i < nl; i++) w[i] = (u8)nm[i];
            *(u32 *)(p + 4) = h->dpos; last = off; off += need; cnt++; h->dpos++;
            if (single) break;
        }
        for (u32 o = 0; o < off;) { u32 nx = (o == last) ? 0 : 0; (void)nx; break; }
        { u32 o = 0; while (o < last) { u8 *p = buf + o; char *nm; (void)nm; u32 nl2 = *(u32 *)(p + (cls == 12 ? 8 : 0x3c)); u32 hdr = cls == 1 ? 0x40 : cls == 2 ? 0x44 : cls == 3 ? 0x5e : cls == 12 ? 0xc : 0x68; u32 sz = (hdr + nl2 + 7) & ~7u; *(u32 *)p = sz; o += sz; } }
        put_iosb(iosb, 0, off); return ST_OK;
    }
    if (IS("NtQueryEvent")) return ST_NOTIMPL;
    if (IS("NtAllocateLocallyUniqueId")) { static u64 luid = 1000; *(u64 *)A(0) = luid++; return ST_OK; }
    if (IS("NtGetContextThread") || IS("NtSetContextThread")) return ST_OK;
    if (IS("NtRaiseException") && A(2) && !getenv("NT_RAISEFATAL")) {
        /* first chance: deliver to KiUserExceptionDispatcher like the kernel does (KiDispatchException) */
        static u64 disp; if (!disp) disp = (u64)find_export(ntdll_img, "KiUserExceptionDispatcher");
        u8 *uctx = (u8 *)A(1), *uer = (u8 *)A(0); static int nre;
        if (disp && uctx && uer && ++nre < 100000) {
            if (nre <= 4 && !getenv("NT_QUIET")) fprintf(stderr, "[seh] NtRaiseException %#x first chance -> KiUserExceptionDispatcher\n", *(u32 *)uer);
            u64 rsp0 = *(u64 *)(uctx + 0x98), fr = (rsp0 - 0x80 - 0x5c0) & ~0xfull; u8 *cx = (u8 *)fr, *er = cx + 0x4f0, *mf = cx + 0x590;
            if (alt_floor_hit(rsp0, fr, "NtRaiseException")) goto nre_fatal;
            u8 tmpc[0x4d0], tmpe[0x98]; memcpy(tmpc, uctx, 0x4d0); memcpy(tmpe, uer, 0x98);
            memset(cx, 0, 0x5c0); memcpy(cx, tmpc, 0x4d0); memcpy(er, tmpe, 0x98);
            *(u64 *)mf = *(u64 *)(cx + 0xf8); *(u64 *)(mf + 8) = 0x33; *(u64 *)(mf + 0x10) = *(u32 *)(cx + 0x44); *(u64 *)(mf + 0x18) = rsp0; *(u64 *)(mf + 0x20) = 0x2b;
            r[REG_RIP] = (greg_t)disp; r[REG_RSP] = (greg_t)fr; r[REG_RCX] = (greg_t)cx; r[REG_RDX] = (greg_t)er;
            return (NTSTATUS)0x7fffffff;
        }
    }
    if (IS("NtRaiseException")) nre_fatal: { u8 *er = (u8 *)A(0); { u8 *cx = (u8 *)A(1); if (cx && getenv("NT_CTXDUMP")) fprintf(stderr, "[fatal]   regs rax=%#lx rcx=%#lx rdx=%#lx rbx=%#lx rsp=%#lx rbp=%#lx rsi=%#lx rdi=%#lx r8=%#lx r9=%#lx r10=%#lx r11=%#lx r12=%#lx r13=%#lx r14=%#lx r15=%#lx exc.p1=%#lx p2=%#lx\n", *(u64 *)(cx + 0x78), *(u64 *)(cx + 0x80), *(u64 *)(cx + 0x88), *(u64 *)(cx + 0x90), *(u64 *)(cx + 0x98), *(u64 *)(cx + 0xa0), *(u64 *)(cx + 0xa8), *(u64 *)(cx + 0xb0), *(u64 *)(cx + 0xb8), *(u64 *)(cx + 0xc0), *(u64 *)(cx + 0xc8), *(u64 *)(cx + 0xd0), *(u64 *)(cx + 0xd8), *(u64 *)(cx + 0xe0), *(u64 *)(cx + 0xe8), *(u64 *)(cx + 0xf0), *(u64 *)(er + 0x20), *(u64 *)(er + 0x28)); } fprintf(stderr, "[fatal] NtRaiseException code=%#x flags=%#x addr=%#lx nparams=%u first=%d\n", *(u32 *)er, *(u32 *)(er + 4), *(u64 *)(er + 0x10), *(u32 *)(er + 0x18), (int)(u8)A(2)); { u64 sb = user_sb, sl = user_sl; u8 *cx = (u8 *)A(1); fprintf(stderr, "[fatal]   ctx rsp=%#llx rip=%#llx teb stack %#llx..%#llx\n", *(unsigned long long *)(cx + 0x98), *(unsigned long long *)(cx + 0xf8), (unsigned long long)sl, (unsigned long long)sb);
        { u64 ro = 0; const char *rm = mod_for(*(u64 *)(cx + 0xf8), &ro); u64 tg; __asm__ volatile("movq %%gs:0x48, %0" : "=r"(tg)); fprintf(stderr, "[fatal]   rip in %s+%#llx tid %u\n", rm, (unsigned long long)ro, (u32)tg); }
        if (wow64) { u8 *tb; __asm__ volatile("mov %%gs:0x30,%0" : "=r"(tb)); u8 *t32 = tb + 0x2000; u8 *cpu = *(u8 **)(tb + 0x1488);
            fprintf(stderr, "[fatal]   teb64=%p teb32 ExceptionList=%#x StackBase=%#x StackLimit=%#x DeallocationStack=%#x", tb, *(u32 *)t32, *(u32 *)(t32 + 4), *(u32 *)(t32 + 8), *(u32 *)(t32 + 0xe0c));
            if (cpu) fprintf(stderr, " ctx32 eip=%#x esp=%#x ebp=%#x", *(u32 *)(cpu + 4 + 0xb8), *(u32 *)(cpu + 4 + 0xc4), *(u32 *)(cpu + 4 + 0xb4));
            fprintf(stderr, " fiber=%#x\n", *(u32 *)(t32 + 0x10));
            for (u32 f = *(u32 *)t32, n = 0; f && f != 0xffffffffu && n < 12; n++) { fprintf(stderr, "    seh32 %#x handler %#x\n", f, mem_readable((void *)(u64)f, 8) ? *(u32 *)(u64)(f + 4) : 0); if (!mem_readable((void *)(u64)f, 8)) break; f = *(u32 *)(u64)f; } }
        u64 *sp = (u64 *)*(u64 *)(cx + 0x98); for (int k = 0; k < 400 && (u64)(sp + k) < sb; k++) { u64 v = sp[k]; u64 off = 0; const char *mn = mod_for(v, &off); if (strcmp(mn, "?")) fprintf(stderr, "    [%#llx] %s+%#llx\n", (unsigned long long)(u64)(sp + k), mn, (unsigned long long)off); } }
        if (ntk_reap_jb) { u64 rs = (u64)r[REG_RSP]; r[REG_RIP] = (greg_t)ntk_reap_abort; r[REG_RSP] = (greg_t)(((rs - 0x100) & ~0xfull) - 8); return (NTSTATUS)0x7fffffff; }
        jobs_on_exit(); _exit(99); }
    if (IS("NtRaiseHardError")) { fprintf(stderr, "[fatal] NtRaiseHardError status=%#x\n", (u32)A(0));
        for (u32 i = 0, np = (u32)A(1), mask = (u32)A(2); A(3) && i < np && i < 8; i++) { u64 p = ((u64 *)A(3))[i];   /* the strings (missing DLL, entry point) */
            if (mask >> i & 1 && p && mem_readable((void *)p, 16)) { char s[300]; struct ustr *us = (struct ustr *)p; s[0] = 0; if (us->buf && mem_readable(us->buf, us->len)) u16_to_ascii(us->buf, us->len / 2, s, sizeof s); fprintf(stderr, "[fatal]   param %u: \"%s\"\n", i, s); }
            else fprintf(stderr, "[fatal]   param %u: %#llx\n", i, (unsigned long long)p); }
        { const char *md = getenv("NT_MEMDUMP"); while (md && *md) { char *e; unsigned long a = strtoul(md, &e, 0), n = 0x100; if (*e == ':') n = strtoul(e + 1, &e, 0);
            for (unsigned long o = 0; o < n; o += 16) { fprintf(stderr, "[md] %08lx:", a + o); for (int k = 0; k < 16; k++) fprintf(stderr, " %02x", ((unsigned char *)a)[o + k]); fputc(' ', stderr); for (int k = 0; k < 16; k++) { unsigned char c = ((unsigned char *)a)[o + k]; fputc(c >= 32 && c < 127 ? c : '.', stderr); } fputc('\n', stderr); }
            md = *e == ',' ? e + 1 : 0; } } jobs_on_exit(); _exit(98); }

    if (IS("NtAlpcConnectPort")) {
        char pn[256]; struct ustr *us = (struct ustr *)A(1); pn[0] = 0;
        if (us) u16_to_ascii(us->buf, us->len / 2, pn, sizeof pn);
        if (trace) fprintf(stderr, "   alpc connect: %s\n", pn);
        if (!strstr(pn, "ApiPort")) return ST_NOT_FOUND;
        u8 *msg = (u8 *)A(6); if (!msg) return ST_INVALID_PARAM;
        static u8 *shared, *portview, *srvdata;
        if (!shared) {
            shared = mmap(0, 0x10000, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
            portview = mmap(0, 0x10000, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
            srvdata = mmap(0, 0x4000, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
            /* track them as reservations: ntdll does RtlCreateHeap(0, portview, ...) (CsrPortHeap), which sizes the heap from NtQueryVirtualMemory.
               Untracked, the query fell back to /proc/self/maps and merged with an adjacent anonymous mapping; when the kernel placed portview right
               below the 16MB NT main stack, the heap's segment covered the whole stack and its first decommit zeroed the live stack (child rip=0 crash). */
            resv_add((u64)shared, 0x10000); resv_add((u64)portview, 0x10000); resv_add((u64)srvdata, 0x4000);
            u64 *tbl = (u64 *)srvdata; u8 *b = srvdata + 0x100; tbl[1] = (u64)b;
            u16 *pool = (u16 *)(srvdata + 0x2800);
            const char *wd = "C:\\windows", *sd = "C:\\windows\\system32", *no = "\\BaseNamedObjects";
            const char *strs[3] = { wd, sd, no };
            for (int k = 0; k < 3; k++) { int n = strlen(strs[k]); for (int i = 0; i < n; i++) pool[i] = strs[k][i]; pool[n] = 0;
                *(u16 *)(b + 16 * k) = n * 2; *(u16 *)(b + 16 * k + 2) = n * 2 + 2; *(u64 *)(b + 16 * k + 8) = (u64)pool; pool += n + 1; }
            *(u16 *)(b + 0x30) = 10; *(u16 *)(b + 0x32) = 0; *(u16 *)(b + 0x34) = 0x4000;
            *(u32 *)(b + 0x148) = 4096; *(u32 *)(b + 0x144) = 156250; *(u32 *)(b + 0x14c) = (u32)sysconf(_SC_PHYS_PAGES);   /* SysInfo.NumberOfPhysicalPages: GlobalMemoryStatusEx */
            *(u32 *)(b + 0x158) = 0x10000; *(u64 *)(b + 0x160) = 0x10000; *(u64 *)(b + 0x168) = 0x7ffffffeffffull;
            *(u64 *)(b + 0x170) = topo_mask(); b[0x178] = (u8)topo_count();
        }
        u8 *ci = msg + 0x28;
        if (wow64 && *(u16 *)msg == 0x2c) {
            /* WoW64 client (32-bit ntdll via wow64.dll): CSR_API_CONNECTINFO32 (csrwow64.h) with addresses below 2GB, and
               SharedStaticServerData is a ULONG table whose [1] is a BASE_STATIC_SERVER_DATA32 (base.h), as csrsrv/basesrv do it. */
            static u8 *sh32, *pv32, *sd32;
            if (!sh32) {
                sh32 = wow_low(0x10000); pv32 = wow_low(0x10000); sd32 = wow_low(0x4000);
                u8 *b = sd32 + 0x100; ((u32 *)sd32)[1] = (u32)(u64)b;
                u16 *pool = (u16 *)(sd32 + 0x2800);
                const char *strs[3] = { "C:\\windows", "C:\\windows\\system32", "\\BaseNamedObjects" };
                for (int k = 0; k < 3; k++) { int n = strlen(strs[k]); for (int i = 0; i < n; i++) pool[i] = strs[k][i]; pool[n] = 0;
                    *(u16 *)(b + 8 * k) = n * 2; *(u16 *)(b + 8 * k + 2) = n * 2 + 2; *(u32 *)(b + 8 * k + 4) = (u32)(u64)pool; pool += n + 1; }
                *(u16 *)(b + 0x18) = 10; *(u16 *)(b + 0x1a) = 0; *(u16 *)(b + 0x1c) = 0x4000;
                *(u32 *)(b + 0x128) = 156250; *(u32 *)(b + 0x12c) = 4096; *(u32 *)(b + 0x130) = (u32)sysconf(_SC_PHYS_PAGES);   /* SysInfo.NumberOfPhysicalPages */
                *(u32 *)(b + 0x13c) = 0x10000; *(u32 *)(b + 0x140) = 0x10000; *(u32 *)(b + 0x144) = 0x7ffeffff;
                *(u32 *)(b + 0x148) = (u32)topo_mask(); b[0x14c] = (u8)(topo_count() > 32 ? 32 : topo_count());   /* a 32-bit process sees at most 32 */
            }
            *(u32 *)(ci + 0x04) = (u32)(u64)sh32; *(u32 *)(ci + 0x08) = (u32)(u64)sd32; *(u32 *)(ci + 0x0c) = (u32)(u64)sh32;
            *(u32 *)(ci + 0x20) = 0x100; *(u32 *)(ci + 0x24) = (u32)(u64)pv32; *(u32 *)(ci + 0x28) = (u32)(u64)pv32;
            int i = h_alloc(H_OTHER); htab[i].attrs = 0xC5A; *(u64 *)A(0) = I2H(i); return ST_OK;
        }
        *(u64 *)(ci + 0x08) = (u64)shared; *(u64 *)(ci + 0x10) = (u64)srvdata; *(u64 *)(ci + 0x18) = (u64)shared;
        *(u64 *)(ci + 0x30) = 0x100; *(u64 *)(ci + 0x38) = (u64)portview; *(u64 *)(ci + 0x40) = (u64)portview;
        int i = h_alloc(H_OTHER); htab[i].attrs = 0xC5A; *(u64 *)A(0) = I2H(i); return ST_OK;
    }
    if (IS("NtAlpcSendWaitReceivePort")) {
        struct handle *h = h_get(A(0)); u8 *msg = (u8 *)A(2);
        if (!h || h->attrs != 0xC5A || !msg) return ST_INVALID_HANDLE;
        u32 api = *(u32 *)(msg + 0x30); u32 srv = api >> 16, id = api & 0xffff;
        NTSTATUS rs = ST_OK;
        if (srv == 0 && id == 0) { if (trace) fprintf(stderr, "   csr: ClientConnect server=%u\n", *(u32 *)(msg + 0x40)); }
        else if (srv == 1 && id == 2) {   /* BasepGetTempFile: GetTempFileName(uUnique 0) retries 65535 times on UniqueID 0, then fails (msi: 1627) */
            static u16 tmpuniq; if (!tmpuniq) tmpuniq = (u16)(getpid() * 0x9e37u ^ time(NULL));
            if (!++tmpuniq) ++tmpuniq;
            *(u32 *)(msg + 0x40) = tmpuniq; rs = ST_OK;
        }
        else if (srv == 1) { if (trace) fprintf(stderr, "   csr: basesrv api %u (accepted)\n", id); rs = ST_OK; }
        else { if (trace) fprintf(stderr, "   csr: UNHANDLED api server=%u id=%u\n", srv, id); rs = ST_NOTIMPL; }
        *(i32p)(msg + 0x34) = rs; return ST_OK;
    }
    if (IS("NtRegisterThreadTerminatePort")) return ST_OK;
    (void)stk; (void)heap_hint;
    return ST_NOTIMPL;
}

extern char __executable_start, etext;
extern void nt_restorer(void);
extern void nt_sig_entry(void);
extern u64 nt_fs_base, nt_gs_base, nt_vdso_lo, nt_vdso_hi; extern u16 nt_wow_sel;
extern void *nt_handlers[65];
/* host tid -> {fs base, gs base} for nt_sig_entry. Open addressing on tid & 4095; a dead thread's key becomes a tombstone (~0) so probe chains of
   live entries never see an empty slot. Writers serialise on nt_tm_lk; the signal path only reads its own (already published) entry. */
extern u32 nt_tm_tid[4096]; extern u64 nt_tm_fs[4096], nt_tm_gs[4096];
#include <pthread.h>
static pthread_mutex_t nt_tm_lk = PTHREAD_MUTEX_INITIALIZER;
/* NT_NODIRECT=0 direct calls (see nt_direct): the glibc TLS bases (fs) of ntlayer threads, two-way hashed, so the trampoline can tell from rdfsbase
   alone whether %fs-relative TLS is safe to touch. nt_dtop: top of this thread's direct-call stack (the bottom 512 KB of its altstack, below where signal frames go; 0 = none: the sync services run the whole dispatcher on it). */
u64 nt_fsk[4096] __attribute__((aligned(64))); __thread u64 nt_mygs; __thread u64 nt_dnv[8]; static u64 nt_susp_vdso_lo; static int ut_k_enter(greg_t *r); static void ut_k_leave(int was); char nt_fsgs_ok; __thread u64 nt_dtop; __thread volatile char nt_dbusy; u64 nt_direct_fb, nt_direct_fb_rd; u32 nt_direct_rdid = ~0u; extern void nt_direct(void);
static inline u32 nt_fsk_hash(u64 fs) { return ((u32)(fs >> 12) * 0x9E3779B1u) >> 20; }
static void nt_tmap_set(u32 tid, u64 fs, u64 gs, int del)
{
    pthread_mutex_lock(&nt_tm_lk); u32 i = tid & 4095, ins = ~0u;
    if (fs) { u32 h = nt_fsk_hash(fs);
        if (del) { if (nt_fsk[h] == fs) __atomic_store_n(&nt_fsk[h], 0, __ATOMIC_RELEASE); else if (nt_fsk[h ^ 1] == fs) __atomic_store_n(&nt_fsk[h ^ 1], 0, __ATOMIC_RELEASE); }
        else if (nt_fsk[h] != fs && nt_fsk[h ^ 1] != fs) { if (!nt_fsk[h]) __atomic_store_n(&nt_fsk[h], fs, __ATOMIC_RELEASE); else if (!nt_fsk[h ^ 1]) __atomic_store_n(&nt_fsk[h ^ 1], fs, __ATOMIC_RELEASE); } }
    for (int k = 0; k < 4096; k++, i = (i + 1) & 4095) { u32 v = nt_tm_tid[i]; if (v == tid) { ins = i; break; } if (v == ~0u && ins == ~0u) ins = i; if (!v) { if (ins == ~0u) ins = i; break; } }
    if (ins != ~0u && del) { if (nt_tm_tid[ins] == tid) __atomic_store_n(&nt_tm_tid[ins], ~0u, __ATOMIC_RELEASE); }
    else if (ins != ~0u) { nt_tm_fs[ins] = fs; nt_tm_gs[ins] = gs; __atomic_store_n(&nt_tm_tid[ins], tid, __ATOMIC_RELEASE); }
    pthread_mutex_unlock(&nt_tm_lk);
}
static void nt_tmap_self(u64 gs, int del) { nt_mygs = del ? 0 : gs; u64 fs = 0; syscall(SYS_arch_prctl, ARCH_GET_FS, &fs); nt_tmap_set((u32)syscall(SYS_gettid), fs, gs, del); }
static int nt_baton_enter(void); static void nt_baton_leave(int took);
static NTSTATUS ntgpu_syscall(struct sc *c);   /* gpu.inc: private service 0xFEE (GPU bridge transport) */
extern char nt_stub_start[], nt_stub_end[];
__asm__(".data\n.globl nt_fs_base\nnt_fs_base: .quad 0\n.globl nt_gs_base\nnt_gs_base: .quad 0\n"
        ".globl nt_tm_tid\n.align 64\nnt_tm_tid: .fill 4096,4,0\n.globl nt_tm_fs\nnt_tm_fs: .fill 4096,8,0\n.globl nt_tm_gs\nnt_tm_gs: .fill 4096,8,0\n"
        ".globl nt_vdso_lo\nnt_vdso_lo: .quad 0\n.globl nt_vdso_hi\nnt_vdso_hi: .quad 0\n.globl nt_wow_sel\nnt_wow_sel: .quad 0\n"
        ".globl nt_handlers\n.align 8\nnt_handlers: .fill 65,8,0\n"
        ".text\n.globl nt_stub_start\nnt_stub_start:\n"
        /* WoW64: nt_sig_entry's ARCH_SET_FS zeroes the fs selector and sigreturn does not restore it. nt_sig_entry stores the interrupted fs
           selector in the sigcontext fs slot (uc+188, ignored by the kernel); the restorer (rsp = &ucontext) reloads it when it is the WoW64 TLS
           selector (base = that thread's TEB32), so NT code gets fs back and host code is never returned to with fs=0x63. */
        ".globl nt_restorer\n.type nt_restorer,@function\nnt_restorer:\n"
        "  cmpw $0, nt_wow_sel(%rip)\n  je 1f\n  movzwl 188(%rsp), %eax\n  cmpw nt_wow_sel(%rip), %ax\n  jne 1f\n"
        "  verr %ax\n  jnz 1f\n  movw %ax, %fs\n"
        "1:\n  movl $15, %eax\n  syscall\n.size nt_restorer, .-nt_restorer\n"
        /* fs (glibc TLS) and gs (TEB64) bases of the interrupted thread come from nt_tmap, keyed by host tid (several threads can be in guest
           code at once, so one global pair is not enough). Unregistered threads keep fs/gs as they are. */
        ".globl nt_sig_entry\n.type nt_sig_entry,@function\nnt_sig_entry:\n"
        "  movw %fs, %ax\n  movw %ax, 196(%rsp)\n  pushq %rdi\n  pushq %rsi\n  pushq %rdx\n  pushq %rcx\n  pushq %r11\n  pushq %r8\n"
        /* FSGSBASE fast path: fs already is a registered ntlayer TLS (any 64-bit thread: x64 NT code never touches fs) -> just wrgsbase that
           thread's TEB64 (nt_mygs). WoW64 (fs = TEB32), unregistered threads and NT_NOFSGS take the gettid + arch_prctl lookup below. */
        "  cmpb $0, nt_fsgs_ok(%rip)\n  je 5f\n  rdfsbase %rax\n  testq %rax, %rax\n  jz 5f\n  movq %rax, %rcx\n  shrq $12, %rcx\n"
        "  imull $-1640531535, %ecx, %ecx\n  shrl $20, %ecx\n  cmpq %rax, nt_fsk(,%rcx,8)\n  je 6f\n  xorl $1, %ecx\n  cmpq %rax, nt_fsk(,%rcx,8)\n  jne 5f\n"
        "6:\n  movq %fs:nt_mygs@tpoff, %rsi\n  testq %rsi, %rsi\n  jz 5f\n  wrgsbase %rsi\n  jmp 4f\n"
        "5:\n  movl $186, %eax\n  syscall\n  movl %eax, %edx\n  andl $4095, %edx\n  movl $4096, %r8d\n  leaq nt_tm_tid(%rip), %rcx\n"
        "2:\n  movl (%rcx,%rdx,4), %esi\n  cmpl %esi, %eax\n  je 3f\n  testl %esi, %esi\n  jz 4f\n  incl %edx\n  andl $4095, %edx\n  decl %r8d\n  jnz 2b\n  jmp 4f\n"
        "3:\n  movl %edx, %r8d\n  leaq nt_tm_fs(%rip), %rcx\n  movq (%rcx,%r8,8), %rsi\n  movl $158, %eax\n  movl $0x1002, %edi\n  syscall\n"
        "  leaq nt_tm_gs(%rip), %rcx\n  movq (%rcx,%r8,8), %rsi\n  movl $158, %eax\n  movl $0x1001, %edi\n  syscall\n"
        "4:\n  popq %r8\n  popq %r11\n  popq %rcx\n  popq %rdx\n  popq %rsi\n  popq %rdi\n"
        "  leaq nt_handlers(%rip), %rax\n  jmpq *(%rax,%rdi,8)\n"
        ".size nt_sig_entry, .-nt_sig_entry\n"
        ".globl nt_stub_end\nnt_stub_end:\n");
struct ksigaction { void *handler; unsigned long flags; void *restorer; u64 mask; };
static int nunimpl;

static NTSTATUS ntk_syscall(u32 id, u64 *a, u64 *ret);
static void ut_note_regs(greg_t *r);
static NTSTATUS ntk_load_gdi(u8 *info);
static NTSTATUS ntk_cb_return(u64 res, u64 len, NTSTATUS st);
/* NT_PROF=1: CPU sampler. A process-CPU-clock POSIX timer raises SIGPROF on whichever thread is burning CPU (baton holder or not). The handler is
   installed directly (not via nt_sig_entry, which would load the baton holder's fs into a non-holder), uses no TLS and no stack protector, and
   appends {tid, rip, up to 6 ntlayer-text words found on the stack} to an mmap'd ring that is rewritten to /tmp/ntprof.<pid>.bin every 1024
   samples. Resolve offline with addr2line -f -e ntlayer. */
static u64 *prof_buf; static volatile u64 prof_n; static int prof_fd = -1;
#define PROF_REC 8
#define PROF_MAX (1 << 19)
__attribute__((no_stack_protector, optimize("no-stack-protector")))
static void prof_handler(int sig, siginfo_t *si, void *ctx)
{
    (void)sig; (void)si; ucontext_t *uc = ctx; greg_t *r = uc->uc_mcontext.gregs;
    u64 i = __atomic_fetch_add(&prof_n, 1, __ATOMIC_RELAXED); if (i >= PROF_MAX) return;
    u64 *o = prof_buf + i * PROF_REC; o[0] = syscall(SYS_gettid); o[1] = r[REG_RIP];
    u64 stk[96]; struct iovec lv = { stk, sizeof stk }, rv = { (void *)r[REG_RSP], sizeof stk };
    long n = syscall(SYS_process_vm_readv, getpid(), &lv, 1, &rv, 1, 0); int k = 2;
    for (long j = 0; j < n / 8 && k < PROF_REC; j++) if (stk[j] >= (u64)&__executable_start && stk[j] < (u64)&etext) o[k++] = stk[j];
    if ((i & 1023) == 1023 && prof_fd >= 0) syscall(SYS_pwrite64, prof_fd, prof_buf, (i + 1) * PROF_REC * 8, 0);
}
static void prof_start(void)
{
    prof_buf = mmap(0, (size_t)PROF_MAX * PROF_REC * 8, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
    char fn[64]; snprintf(fn, sizeof fn, "/tmp/ntprof.%d.bin", (int)getpid()); prof_fd = open(fn, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);
    struct sigaction sa; memset(&sa, 0, sizeof sa); sa.sa_sigaction = prof_handler; sa.sa_flags = SA_SIGINFO | SA_RESTART; sigfillset(&sa.sa_mask); sigaction(SIGPROF, &sa, NULL);
    struct sigevent ev; memset(&ev, 0, sizeof ev); ev.sigev_notify = SIGEV_SIGNAL; ev.sigev_signo = SIGPROF; timer_t tm;
    if (timer_create(CLOCK_PROCESS_CPUTIME_ID, &ev, &tm) == 0) { struct itimerspec it = { { 0, 2000000 }, { 0, 2000000 } }; timer_settime(tm, 0, &it, NULL); write(2, "[prof] on\n", 10); }
}
/* NT_SCSTAT=1: cumulative per-service counts of the syscalls that took the baton, on stderr every 10 s (services seen more than 1500 times),
   then fast:N = the calls ut_fast served without it. Every id of both tables (win32k ids are 0x1000+; an unnamed one prints as w32k#id). */
static void nt_scstat(u32 id, int fast)
{
    static u32 cnt[8192], nfast; static time_t last; static int on = -1; if (on < 0) on = getenv("NT_SCSTAT") != NULL; if (!on) return;
    __atomic_add_fetch(fast ? &nfast : &cnt[id & 8191], 1, __ATOMIC_RELAXED); time_t t = time(0), l = __atomic_load_n(&last, __ATOMIC_RELAXED);
    if (t - l < 10 || !__atomic_compare_exchange_n(&last, &l, t, 0, __ATOMIC_RELAXED, __ATOMIC_RELAXED)) return;
    static char b[32768]; int n = 0;
    for (int i = 0; i < 8192 && n < (int)sizeof b - 128; i++) { u32 c = __atomic_load_n(&cnt[i], __ATOMIC_RELAXED); if (c <= 1500) continue;
        if (sysnames[i]) n += snprintf(b + n, sizeof b - n, "%s:%u ", sysnames[i], c); else n += snprintf(b + n, sizeof b - n, "%s#%x:%u ", i >= 0x1000 ? "w32k" : "nt", i, c); }
    n += snprintf(b + n, sizeof b - n, "fast:%u\n", __atomic_load_n(&nfast, __ATOMIC_RELAXED)); write(2, "[scstat] ", 9); write(2, b, n);
}
/* NT_SLOWCALL=<ms> (Session 8p): log every syscall whose baton wait or service time reaches <ms>, with the holder of the baton while it waited
   (tid, thread name, the service it was running), an argument summary and the file/key/object name involved; once per 10 s each thread that made
   syscalls prints its totals (calls, service time, baton-blocked time). Blocking services (waits, delays, message/port receives) are timed but only
   logged with NT_SLOWCALL_BLOCK=1. Baton re-acquisitions inside blocking waits count as baton-blocked time too (ntk_baton_acquire). */
static const char *ntk_my_name(void);
static int slow_ms = -1, slow_block; static u64 slow_ns;
static const char *volatile slow_holder_svc; static volatile u32 slow_holder_tid;
static __thread const char *slow_name; static __thread u32 slow_tid;
static __thread u64 slow_bw_ns, slow_bw_max, slow_bw_n, slow_run_ns, slow_calls, slow_fast_ns, slow_last;
static __thread u32 slow_last_holder; static __thread const char *slow_last_holder_svc; static __thread u64 slow_last_wait;
static int slow_on(void) { if (slow_ms < 0) { const char *e = getenv("NT_SLOWCALL"); slow_ms = e ? atoi(e) : 0; if (e && !slow_ms) slow_ms = 50; slow_ns = (u64)slow_ms * 1000000ull; slow_block = getenv("NT_SLOWCALL_BLOCK") != NULL; } return slow_ms > 0; }
static u64 slow_now(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return (u64)t.tv_sec * 1000000000ull + t.tv_nsec; }
static u32 slow_gettid(void) { if (!slow_tid) slow_tid = (u32)syscall(SYS_gettid); return slow_tid; }
static int slow_blocking(const char *n)
{
    return strstr(n, "Wait") || strstr(n, "Delay") || strstr(n, "Remove") || strstr(n, "KeyedEvent") || strstr(n, "Alert") || strstr(n, "ReplyWaitReceive")
        || strstr(n, "GetMessage") || strstr(n, "UserWaitMessage") || strstr(n, "MsgWait") || strstr(n, "UserMessageCall") || strstr(n, "CallbackReturn");
}
/* the OBJECT_ATTRIBUTES ObjectName of the services that take one (called after the service ran, so the pointer was readable) */
static int slow_oa_arg(const char *n)
{
    if (!strcmp(n, "NtQueryAttributesFile") || !strcmp(n, "NtQueryFullAttributesFile") || !strcmp(n, "NtDeleteFile")) return 0;
    if (!strcmp(n, "NtCreateFile") || !strcmp(n, "NtOpenFile") || !strcmp(n, "NtOpenKey") || !strcmp(n, "NtOpenKeyEx") || !strcmp(n, "NtCreateKey")
        || !strcmp(n, "NtCreateSection") || !strcmp(n, "NtOpenSection") || !strcmp(n, "NtCreateNamedPipeFile") || !strcmp(n, "NtCreateMailslotFile")
        || !strcmp(n, "NtOpenSymbolicLinkObject") || !strcmp(n, "NtOpenDirectoryObject") || !strcmp(n, "NtOpenEvent") || !strcmp(n, "NtOpenMutant")
        || !strcmp(n, "NtCreateEvent") || !strcmp(n, "NtCreateMutant") || !strcmp(n, "NtCreateSemaphore") || !strcmp(n, "NtOpenSemaphore")) return 2;
    return -1;
}
static void slow_oa_name(u64 oa, char *out, int max)
{
    out[0] = 0; if (oa < 0x10000 || *(u32 *)oa < 0x18) return; u64 us = *(u64 *)(oa + 0x10); if (us < 0x10000) return;
    u16 len = *(u16 *)us; u64 buf = *(u64 *)(us + 8); if (!buf || !len) return; int k = 0;
    for (int i = 0; i < len / 2 && k < max - 1; i++) { u16 ch = ((u16 *)buf)[i]; out[k++] = ch < 0x80 && ch >= 0x20 ? (char)ch : '?'; } out[k] = 0;
}
static void slow_summary(u64 now)
{
    if (now - slow_last < 10000000000ull) return;
    if (slow_last && slow_calls) { char b[256];
        int n = snprintf(b, sizeof b, "[slowsum %u %s] calls=%lu run=%.1fms baton-blocked=%.1fms (n=%lu max=%.1fms) fast=%.1fms /10s\n", slow_gettid(), ntk_my_name(),
                         (unsigned long)slow_calls, slow_run_ns / 1e6, slow_bw_ns / 1e6, (unsigned long)slow_bw_n, slow_bw_max / 1e6, slow_fast_ns / 1e6);
        write(2, b, n); }
    slow_last = now; slow_calls = slow_run_ns = slow_bw_ns = slow_bw_n = slow_bw_max = slow_fast_ns = 0;
}
static int ut_fast(u32 id, greg_t *r);   /* threads.inc: the hot synchronisation services, served without the baton */
static int rd_fast(u32 id, greg_t *r);   /* cached NtReadFile, below */
/* 64-bit stack growth, the TEB64 twin of the TEB32 widening in sigsys_handler: reservations are mapped RW up front, so no
   guard page ever lowers StackLimit. ut_create starts threads with the whole reservation, but SwitchToFiber reloads the
   fiber's committed limit (one page for CreateFiber(0, ...)), and RtlUnwindEx then rejects its own deeper Rsp
   (RtlpIsStackPointerValid) and returns: a __try/__except around Wow_loader's int3 handler (+0xaa2680 on its worker
   fibers) never reaches its target and the breakpoint ends up unhandled. Widen to DeallocationStack while rsp is in it. */
/* Guest exception frames built on the host altstack (guest code dispatched from a handler, or an exception loop unwinding host frames)
   must stop well above its bottom: below alt_lo lies the rest of .bss (and the direct-call stack sits in the lowest 64K), and a runaway
   nested dispatch there silently corrupts host state before it dies. Refuse instead, so the fault is reported where it starts. */
static int alt_floor_hit(u64 rsp, u64 fr, const char *what)
{
    if (!alt_hi || rsp < alt_lo || rsp >= alt_hi || fr >= alt_lo + 0x40000) return 0;
    static int nw; if (nw++ < 4) { char b[240]; u64 sb = teb ? *(u64 *)(teb + 8) : 0, sl = teb ? *(u64 *)(teb + 0x10) : 0;
        int n = snprintf(b, sizeof b, "[altfloor] %s frame at %#llx near the bottom of the host altstack %#lx..%#lx (teb stack %#llx..%#llx); not dispatched\n", what, (unsigned long long)fr, alt_lo, alt_hi, (unsigned long long)sl, (unsigned long long)sb); write(2, b, n); }
    return 1;
}
static inline void widen_sl64(u64 rsp)
{
    if (!teb) return; u64 sb = *(u64 *)(teb + 8), sl = *(u64 *)(teb + 0x10), ds = *(u64 *)(teb + 0x1478);
    if (ds && ds < sl && sl <= sb && sb - ds <= 0x40000000ull && rsp >= ds && rsp < sb) *(u64 *)(teb + 0x10) = ds;
    /* a mixed TEB (StackBase = guest top, StackLimit = host altstack, from a fiber switched out while guest code ran with the
       altstack limits) lets RtlDispatchException/RtlVirtualUnwind walk host frames; give the guest its own limit back */
    else if (alt_hi && sl >= alt_lo && sl < alt_hi && !(sb > alt_lo && sb <= alt_hi) && ds && ds < sb && sb - ds <= 0x40000000ull && rsp >= ds && rsp < sb) {
        *(u64 *)(teb + 0x10) = ds;   /* sl < alt_hi: a guest stack mapped right above the altstack has StackLimit == alt_hi and is not mixed */
        static int nw; if (sl != ds && nw++ < 4) { char b[200]; int n = snprintf(b, sizeof b, "[mixedteb] StackLimit %#llx was on the altstack (base %#llx, rsp %#llx); set to %#llx\n", (unsigned long long)sl, (unsigned long long)sb, (unsigned long long)rsp, (unsigned long long)ds); write(2, b, n); } }
}
    /* WoW64 stack growth: reservations are mapped RW up front, so no guard page ever lowers TEB32 StackLimit (the
       kernel's MiCheckForUserStackOverflow). Fibers (CreateFiber + SwitchToFiber) reload the committed limit, and 32-bit
       RtlDispatchException then rejects SEH frames below it (EXCEPTION_STACK_INVALID, e.g. OutputDebugString in Wow.exe).
       Widen StackLimit to the whole reservation at every syscall entry, as threads.inc does for 64-bit TEBs. */
    /* Leave the reserve that Windows always keeps below StackLimit: a guard page plus the thread's stack guarantee. kernel32
       SetThreadStackGuarantee fails with ERROR_INVALID_PARAMETER unless size + 0x1000 < StackLimit - DeallocationStack, and the
       .NET CLR (InitThreadManager -> CLRSetThreadStackGuarantee) turns that into E_INVALIDARG, EEStartup fails, ExitProcess(-1). */
static inline void widen_sl32(void)
{
    if (teb && *(u64 *)(teb + 0x1488)) { u8 *t32 = (u8 *)teb + 0x2000; u32 sb = *(u32 *)(t32 + 4), sl = *(u32 *)(t32 + 8), ds = *(u32 *)(t32 + 0xe0c);
        if (ds && ds <= sl && sl <= sb && sb - ds <= 0x10000000u) {
            u32 g = (sb - ds) / 16, gs = (*(u32 *)(t32 + 0xf78) + 0xfff) & ~0xfffu; if (g > 0x10000) g = 0x10000; g &= ~0xfffu; if (g < gs) g = gs;
            u32 nl = ds + 0x1000 + g; if (nl >= sb) nl = ds + 0x1000;
            if (nl < sb && sl != nl) *(u32 *)(t32 + 8) = nl; } }
}
static __thread u32 exc_code_override;   /* set by a caller that knows the NT status better than the signal does (int 0x2c, syscall TF) */
/* Vectored handlers never see kernel-mode exceptions on NT. Here a fault in win32k (deliver_nt_exception) or its ExRaiseStatus
   (ntdll!RtlRaiseStatus) is dispatched by the in-process RtlDispatchException, which calls the guest's vectored handlers first, on
   the host altstack with the altstack TEB limits. Wow_loader's handler then runs its int3/fiber machinery there: a fiber switched
   out records StackLimit = altstack, switching back gives StackBase = guest top / StackLimit = altstack, and int3 dispatches nest
   down the altstack to its floor (the [mixedteb]/[altfloor] crash at ntdll+0x6295b). RtlAddVectoredException/ContinueHandler are
   patched to register a per-handler thunk that returns EXCEPTION_CONTINUE_SEARCH when ExceptionAddress is in a kernel module
   (win32k's own __try handlers still get the exception) and otherwise jumps to the guest's handler untouched. No TLS: guest fs
   may be 0. NT_NOVEHFILTER=1 disables. */
u64 nt_kmod_rng[16][2]; int nt_kmod_nrng; u64 nt_vehadd_ret[2]; static u8 *veh_pool; static int veh_n;
extern void nt_veh_filter(void), nt_vehadd_hook0(void), nt_vehadd_hook1(void);
__attribute__((ms_abi, no_stack_protector, used)) void *nt_veh_wrap(void *h)
{
    if (!h || !veh_pool) return h;
    int i = __atomic_fetch_add(&veh_n, 1, __ATOMIC_RELAXED); if (i >= 0x1000 / 32) return h;
    u8 *p = veh_pool + i * 32;
    p[0] = 0x48; p[1] = 0xB8; *(u64 *)(p + 2) = (u64)h;                            /* movabs rax, handler */
    p[10] = 0x49; p[11] = 0xBB; *(u64 *)(p + 12) = (u64)nt_veh_filter;           /* movabs r11, nt_veh_filter */
    p[20] = 0x41; p[21] = 0xFF; p[22] = 0xE3;                                     /* jmp r11 */
    __atomic_thread_fence(__ATOMIC_RELEASE);
    return p;
}
__asm__(".text\n.globl nt_veh_filter\nnt_veh_filter:\n"            /* rcx = EXCEPTION_POINTERS, rax = the guest's handler */
        "  movq (%rcx), %r10\n  testq %r10, %r10\n  jz 3f\n  movq 0x10(%r10), %r10\n"
        "  leaq nt_kmod_rng(%rip), %r11\n  movl nt_kmod_nrng(%rip), %r9d\n"
        "1:\n  testl %r9d, %r9d\n  jz 3f\n  cmpq (%r11), %r10\n  jb 2f\n  cmpq 8(%r11), %r10\n  jae 2f\n"
        "  xorl %eax, %eax\n  ret\n"                                           /* EXCEPTION_CONTINUE_SEARCH */
        "2:\n  addq $16, %r11\n  decl %r9d\n  jmp 1b\n"
        "3:\n  jmp *%rax\n"
        /* entry of Rtl*Add*Handler(First = ecx, Handler = rdx): wrap the handler, then run the 12 prologue bytes the jump replaced */
        ".globl nt_vehadd_hook0\nnt_vehadd_hook0:\n  leaq nt_vehadd_ret(%rip), %rax\n  jmp 4f\n"
        ".globl nt_vehadd_hook1\nnt_vehadd_hook1:\n  leaq nt_vehadd_ret+8(%rip), %rax\n"
        "4:\n  pushq %rax\n  pushq %rcx\n  pushq %rdx\n  subq $0x20, %rsp\n  movq %rdx, %rcx\n  call nt_veh_wrap\n  addq $0x20, %rsp\n"
        "  popq %rdx\n  popq %rcx\n  movq %rax, %rdx\n  popq %rax\n"
        "  pushq %rsi\n  pushq %rdi\n  pushq %rbx\n  subq $0x20, %rsp\n  movq %rdx, %rbx\n  movl %ecx, %edi\n  jmp *(%rax)\n");
static void veh_filter_install(void)
{
    static const u8 pro[12] = { 0x56, 0x57, 0x53, 0x48, 0x83, 0xec, 0x20, 0x48, 0x89, 0xd3, 0x89, 0xcf };   /* push rsi/rdi/rbx; sub rsp,0x20; mov rbx,rdx; mov edi,ecx */
    static const char *nm[2] = { "RtlAddVectoredExceptionHandler", "RtlAddVectoredContinueHandler" };
    void (*hk[2])(void) = { nt_vehadd_hook0, nt_vehadd_hook1 };
    if (getenv("NT_NOVEHFILTER")) return;
    veh_pool = mmap(0, 0x1000, PROT_READ | PROT_WRITE | PROT_EXEC, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0); if (veh_pool == MAP_FAILED) { veh_pool = NULL; return; }
    for (int i = 0; i < 2; i++) {
        u8 *f = find_export(ntdll_img, nm[i]);
        if (!f || memcmp(f, pro, sizeof pro)) { fprintf(stderr, "[vehfilter] %s: unexpected prologue, kernel-mode exceptions reach its handlers\n", nm[i]); continue; }
        nt_vehadd_ret[i] = (u64)f + sizeof pro;
        f[0] = 0x48; f[1] = 0xB8; *(u64 *)(f + 2) = (u64)hk[i]; f[10] = 0xFF; f[11] = 0xE0;   /* movabs rax, hook; jmp rax */
    }
}
static int deliver_nt_exception(ucontext_t *uc, int sig, siginfo_t *si);
/* A syscall executed with TF set (pushfq; or [rsp],0x100; popfq; syscall; ret: Wow_loader's direct-syscall probe). Windows reports
   STATUS_SINGLE_STEP with Rip at the instruction after the syscall, before it runs; returning to Linux with TF still set traps one
   instruction later (after the ret), which the protection's handler does not recognise (unhandled 0x80000004). Raise it here. */
static void syscall_tf_trap(ucontext_t *uc, siginfo_t *si, int tf_in)
{
    greg_t *r = uc->uc_mcontext.gregs;
    if (!tf_in || !(r[REG_EFL] & 0x100) || (r[REG_CSGSFS] & 0xffff) == 0x23 || !mod_is_app((u64)r[REG_RIP])) return;
    exc_code_override = 0x80000004; sud_selector = ALLOW; if (!deliver_nt_exception(uc, SIGTRAP, si)) sud_selector = BLOCK; exc_code_override = 0;
}
/* Userspace signal return for the served-without-the-baton SIGSYS fast path (ut_fast: QPC ~28k/s and the alert/keyed-event waits in WoW).
   rt_sigreturn costs ~0.7 us on this host (SRSO "safe RET" on the kernel exit paths); restoring the interrupted context here is
   xrstor + register loads + one sigaltstack() to re-arm the SS_AUTODISARM altstack the delivery disarmed (~0.3 us). The result equals
   what rt_sigreturn would do: the signal mask is untouched by delivery (SA_NODEFER, empty sa_mask) and by the fast services, fs/gs bases
   are not restored by the kernel either, and the frame is simply abandoned. Only for a plain 64-bit context (CS 0x33, no TF, fs selector
   0 so nt_restorer has nothing to reload), an xsave-format frame, and no user shadow stack (whose sigreturn token a jmp would leave
   behind). AMX tile state (XCR0 bits 17-18, XFD-armed) is left out of the xrstor mask; ntlayer never touches it. NT_NOURET=1 disables. */
__thread u64 nt_uret_rip;
extern void nt_uret(ucontext_t *uc) __attribute__((noreturn));
__asm__(".text\n.globl nt_uret\n.type nt_uret,@function\nnt_uret:\n"
        "  movq %rdi, %rbx\n  movq 224(%rbx), %rcx\n  movl $0xfff9ffff, %eax\n  movl $-1, %edx\n  xrstor64 (%rcx)\n"
        "  movq 168(%rbx), %rax\n  movq %rax, %fs:nt_uret_rip@tpoff\n  pushq 176(%rbx)\n  popfq\n"
        "  movq 40(%rbx), %r8\n  movq 48(%rbx), %r9\n  movq 56(%rbx), %r10\n  movq 64(%rbx), %r11\n  movq 72(%rbx), %r12\n  movq 80(%rbx), %r13\n"
        "  movq 88(%rbx), %r14\n  movq 96(%rbx), %r15\n  movq 104(%rbx), %rdi\n  movq 112(%rbx), %rsi\n  movq 120(%rbx), %rbp\n  movq 136(%rbx), %rdx\n"
        "  movq 144(%rbx), %rax\n  movq 152(%rbx), %rcx\n  movq 160(%rbx), %rsp\n  movq 128(%rbx), %rbx\n  jmpq *%fs:nt_uret_rip@tpoff\n"
        ".size nt_uret, .-nt_uret\n");
_Static_assert(offsetof(ucontext_t, uc_mcontext.gregs[REG_R8]) == 40 && offsetof(ucontext_t, uc_mcontext.gregs[REG_RIP]) == 168 &&
               offsetof(ucontext_t, uc_mcontext.gregs[REG_EFL]) == 176 && offsetof(ucontext_t, uc_mcontext.fpregs) == 224, "ucontext layout");
static void nt_uret_try(ucontext_t *uc)
{
    static int on = -1; if (on < 0) { u64 f = 0; on = !getenv("NT_NOURET") && (syscall(SYS_arch_prctl, 0x5005 /* ARCH_SHSTK_STATUS */, &f) != 0 || !(f & 1)); }
    greg_t *r = uc->uc_mcontext.gregs; const u8 *fp = (const u8 *)uc->uc_mcontext.fpregs;
    if (!on || (r[REG_CSGSFS] & 0xffff) != 0x33 || *(u16 *)((u8 *)uc + 188) || (r[REG_EFL] & 0x100) || !fp || ((u64)fp & 63) || *(u32 *)(fp + 464) != 0x46505853u) return;
    /* from our own text, not through the C library: this runs with the selector back at BLOCK, and in ntlayer-direct the library lies outside
       the exempt range, so its syscall() was trapped itself: a second SIGSYS after every trapped system call */
    { long ret; __asm__ volatile("syscall" : "=a"(ret) : "a"((long)SYS_sigaltstack), "D"(&uc->uc_stack), "S"(0L) : "rcx", "r11", "memory"); if (ret) return; }
    nt_uret(uc);
}
#include "waitstat.inc"
#ifdef NT_VKD
#include "vkd_hostsys.inc"
#endif
static int ws_is_main_fwd(void);
static void sst_timer_trap(struct sst *s, const greg_t *r);
/* EnumDisplaySettings(NULL, ENUM_CURRENT_SETTINGS) without a trap (NT_NOEDCACHE=1: off). Wine answers it in-process from a cached mode
   (0.18 us); here every call trapped into win32k (2.7 us) - WoW asks about once a frame, launchers in loops. The first trapped call fills a
   copy of the DEVMODEW win32k returned and rewrites the win32u stub it came from, keeping its `syscall; ret` in place (a thread inside the
   call returns there): the padding after it gets `mov r10,rcx; mov eax,ID; mov r11,nt_direct; jmp r11`, then the stub's first two bytes
   become a jmp to it (one aligned 2-byte store). nt_direct serves a matching request from the copy; anything else, and any call while the
   mode may be changing, falls back to the trap. NtUserChangeDisplaySettings makes the generation odd for its duration and even after, so a
   copy filled across a change is never served. Per process: off in the shared session, where another process can change the mode. */
static u32 ed_id = ~0u, ed_cds_id = ~0u; static int ed_on = -1;
static volatile u32 ed_gen, ed_lock, ed_cgen = 1, ed_flags; static u8 ed_dm[220];   /* sizeof(DEVMODEW) */
static void ed_init(void)
{
    if (ed_on >= 0) return;
    ed_on = nt_direct_fb && kp_fd < 0 && !getenv("NT_NOEDCACHE");
    for (u32 i = 0x1000; i < 8192; i++) if (sysnames[i]) { if (!strcmp(sysnames[i], "NtUserEnumDisplaySettings")) ed_id = i; else if (!strcmp(sysnames[i], "NtUserChangeDisplaySettings")) ed_cds_id = i; }
    if (ed_id == ~0u || ed_cds_id == ~0u) ed_on = 0;
}
static void ed_lk(void) { while (__atomic_exchange_n(&ed_lock, 1, __ATOMIC_ACQUIRE)) __builtin_ia32_pause(); }
static void ed_ul(void) { __atomic_store_n(&ed_lock, 0, __ATOMIC_RELEASE); }
static int ed_want(u64 dev, u64 mode, u64 dm) { return !dev && (u32)mode == 0xFFFFFFFFu && dm >= 0x10000 && dm < 0x7fff00000000ull && *(u16 *)(dm + 68) == 220 && *(u16 *)(dm + 70) == 0; }   /* dmSize, dmDriverExtra */
/* nt_direct: 1 if served from the copy */
static int ed_fast(u64 dev, u64 mode, u64 dm, u64 flags)
{
    if (ed_on <= 0 || !ed_want(dev, mode, dm)) return 0;
    u8 tmp[220]; int ok = 0; ed_lk();
    if (ed_cgen == __atomic_load_n(&ed_gen, __ATOMIC_ACQUIRE) && !(ed_cgen & 1) && ed_flags == (u32)flags) { memcpy(tmp, ed_dm, sizeof tmp); ok = 1; }
    ed_ul(); if (ok) memcpy((void *)dm, tmp, sizeof tmp); return ok;
}
/* trap path, around a win32k call: before (g0 = generation) and after it */
static u32 ed_before(u32 id) { ed_init(); if (ed_on > 0 && id == ed_cds_id) return __atomic_add_fetch(&ed_gen, 1, __ATOMIC_SEQ_CST) | 0x80000000u; return __atomic_load_n(&ed_gen, __ATOMIC_ACQUIRE); }
static void ed_after(u32 id, u32 g0, u64 *a, int ok, greg_t *r)
{
    if (ed_on <= 0) return;
    if (id == ed_cds_id) { if (g0 & 0x80000000u) __atomic_add_fetch(&ed_gen, 1, __ATOMIC_SEQ_CST); return; }
    if (id != ed_id || !ok || (g0 & 1) || !ed_want(a[0], a[1], a[2])) return;
    ed_lk(); if (__atomic_load_n(&ed_gen, __ATOMIC_ACQUIRE) == g0) { memcpy(ed_dm, (void *)a[2], sizeof ed_dm); ed_flags = (u32)a[3]; ed_cgen = g0; } ed_ul();
    static volatile int patched; if (patched) return;
    u8 *st = (u8 *)r[REG_RIP] - 10;   /* the stub's `syscall` is at +8; rip is after it */
    if (((u64)st & 31) || st[0] != 0x4c || st[1] != 0x8b || st[2] != 0xd1 || st[3] != 0xb8 || *(u32 *)(st + 4) != id || st[8] != 0x0f || st[9] != 0x05 || st[10] != 0xc3) return;
    for (int i = 11; i < 32; i++) if (st[i] && !strchr("\x66\x2e\x0f\x1f\x84\x90\xcc", st[i])) return;
    if (__atomic_exchange_n(&patched, 1, __ATOMIC_SEQ_CST)) return;
    u8 *pg = (u8 *)((u64)st & ~0xfffull); if (mprotect(pg, 0x1000, PROT_READ | PROT_WRITE | PROT_EXEC)) return;
    u8 t[21] = { 0x4c, 0x8b, 0xd1, 0xb8 }; memcpy(t + 4, &id, 4); t[8] = 0x49; t[9] = 0xbb; u64 tgt = (u64)nt_direct; memcpy(t + 10, &tgt, 8); t[18] = 0x41; t[19] = 0xff; t[20] = 0xe3;
    memcpy(st + 11, t, sizeof t); __atomic_thread_fence(__ATOMIC_SEQ_CST);
    __atomic_store_n((u16 *)st, (u16)(0xeb | (9 << 8)), __ATOMIC_SEQ_CST);   /* jmp st+11 */
    mprotect(pg, 0x1000, PROT_READ | PROT_EXEC);
    if (trace || getenv("NT_DIRECTLOG")) fprintf(stderr, "[direct] NtUserEnumDisplaySettings stub at %p calls ntlayer directly\n", (void *)st);
}
static void sigsys_handler(int sig, siginfo_t *si, void *ctx)
{
    ucontext_t *uc = ctx; greg_t *r = uc->uc_mcontext.gregs;
#ifdef NT_VKD
    if (hostsys_has((u64)r[REG_RIP])) { sud_selector = ALLOW;
        if (sst_on()) { struct sst *ss = sst_get(); if (ss) { ss->host[(u32)r[REG_RAX] & 511][sst_lib((u64)r[REG_RIP])]++; ss->total++; sst_tick(ss, ws_is_main_fwd()); } }
        hostsys_forward(uc); sud_selector = BLOCK; return; }   /* a host library, not Windows */
#endif
    sud_selector = ALLOW; int tf_in = (r[REG_EFL] & 0x100) != 0;
    if (nt_cb_limit && (unsigned long)ctx >= nt_cb_limit && (unsigned long)ctx < alt_hi) { char b[200]; int n = snprintf(b, sizeof b, "[cbclobber] signal frame %p above callback limit %#lx (alt %#lx..%#lx) id=%#llx rip=%#llx ss=%p+%#lx\n", ctx, nt_cb_limit, alt_lo, alt_hi, (unsigned long long)r[REG_RAX], (unsigned long long)r[REG_RIP], uc->uc_stack.ss_sp, (unsigned long)uc->uc_stack.ss_size); write(2, b, n); }
    if (sst_on()) { struct sst *ss = sst_get(); if (ss) { u32 sid = (u32)r[REG_RAX] & 8191; ss->nt[sid]++; ss->total++;
        if (sysnames[sid] && !strcmp(sysnames[sid], "NtQueryPerformanceCounter")) sst_timer_trap(ss, r);
        sst_tick(ss, ws_is_main_fwd()); } }
    WS_SCOPE(r[REG_RAX], r[REG_RSP], r[REG_RDX]);
    int slow = slow_on(); u64 sl_t0 = 0, sl_t1 = 0, sl_w0 = 0; char sl_path[200]; sl_path[0] = 0;
    if (slow) { sl_t0 = slow_now(); u32 i0 = (u32)r[REG_RAX]; slow_name = i0 < 8192 && sysnames[i0] ? sysnames[i0] : "NtUnknown"; }
    int uk = ut_k_enter(r);
    { u32 id0 = (u32)r[REG_RAX]; if (ut_fast(id0, r) || rd_fast(id0, r)) { nt_scstat(id0, 1);
        if (slow) { u64 d = slow_now() - sl_t0; slow_fast_ns += d; slow_calls++;
            if (d >= slow_ns && (slow_block || !slow_blocking(slow_name))) { char b[200]; int n = snprintf(b, sizeof b, "[slow %u %s] %s [fast] run=%.1fms\n", slow_gettid(), ntk_my_name(), slow_name, d / 1e6); write(2, b, n); }
            slow_summary(sl_t0 + d); }
        ut_k_leave(uk); sud_selector = BLOCK; syscall_tf_trap(uc, si, tf_in); if (!tf_in) nt_uret_try(uc); return; } nt_scstat(id0, 0); }
    if (slow) { sl_w0 = slow_bw_ns; slow_last_wait = 0; }
    int took = nt_baton_enter();   /* guest user code runs without the baton; every syscall takes it (NtCallbackReturn longjmps out still holding it) */
    if (slow) { sl_t1 = slow_now(); slow_holder_svc = slow_name; slow_holder_tid = slow_gettid(); }
    if (ws_sc.t0 && ws_clock(CLOCK_MONOTONIC) - ws_sc.t0 >= 20000) ws_add(WS_BATON, ws_sc.t0, ws_sc.usp, 0);   /* also counted in the call's own total */
    ut_note_regs(r);
    ut_preempt();
    widen_sl64((u64)r[REG_RSP]);
    u64 save_sb = *(u64 *)(teb + 8), save_sl = *(u64 *)(teb + 0x10), save_usb = user_sb, save_usl = user_sl; user_sb = save_sb; user_sl = save_sl;   /* user_sb/sl are restored at exit: a nested call made from guest code on the altstack must not leave the altstack limits behind for the outer call's user-mode callbacks */ if (alt_hi) { *(u64 *)(teb + 8) = alt_hi; *(u64 *)(teb + 0x10) = alt_lo; }
    u64 save_ursp = sc_user_rsp, save_urip = sc_user_rip; sc_user_rsp = (u64)r[REG_RSP]; sc_user_rip = (u64)r[REG_RIP];
    if ((r[REG_CSGSFS] & 0xffff) == 0x23) sc_user_rsp = 0;   /* not a 64-bit guest stack */
    else if (alt_hi && sc_user_rsp >= alt_lo && sc_user_rsp < alt_hi) {
        /* guest code running on the altstack (a vectored handler or callback reached from kernel mode): its callbacks go below the
           enclosing call's user rsp with that call's guest limits, as NT would run them, not on the altstack with the altstack limits
           (a fiber switched there records StackLimit = altstack, the mixed TEB that unwinds into host frames). 0 if there is none. */
        sc_user_rsp = save_ursp; sc_user_rip = save_urip; if (save_ursp) { user_sb = save_usb; user_sl = save_usl; } }
    u32 id = (u32)r[REG_RAX];
    if (ENVC("NT_ENTRY")) { char b[80]; int n = snprintf(b, sizeof b, "ENTRY id=%#x rip=%#llx rsp=%#llx\n", id, (unsigned long long)r[REG_RIP], (unsigned long long)r[REG_RSP]); write(2, b, n); }
    { extern void wle_arm_ext(u64); static int wa = -1; if (wa < 0) wa = getenv("NT_WATCHLE32") != NULL; if (wa && teb && *(u64 *)(teb + 0x1488)) wle_arm_ext((u64)teb); }
    { extern void wrd_arm_ext(u64); if (teb && *(u64 *)(teb + 0x1488)) wrd_arm_ext((u64)teb); }
    { extern void b32_arm_ext(void); static int bo = -1; if (bo < 0) bo = getenv("NT_BP32") != NULL; if (bo && teb && *(u64 *)(teb + 0x1488)) b32_arm_ext(); }
    { extern void k32_fwdpatch_ext(u64); if (teb && *(u64 *)(teb + 0x1488)) k32_fwdpatch_ext((u64)teb); }
    widen_sl32();
    { static int tc = -1; static __thread u32 lt; if (tc < 0) tc = getenv("NT_TLSCHK") != NULL;   /* debug: per-thread TEB32 ThreadLocalStoragePointer */
      if (tc && teb && *(u64 *)(teb + 0x1488)) { u32 t = *(u32 *)((u8 *)teb + 0x2000 + 0x2c); if (t != lt) { lt = t; u32 *v = t ? (u32 *)(u64)t : 0;
          fprintf(stderr, "[tls] teb=%p tid=%u TlsPtr=%#x slot0=%#x slot1=%#x\n", (void *)teb, *(u32 *)((u8 *)teb + 0x2000 + 0x24), t, v ? v[0] : 0, v ? v[1] : 0); } } }
    { static int l32 = -1; static __thread u32 last32; if (l32 < 0) l32 = getenv("NT_LE32") != NULL;
      if (l32 && teb) { u32 le = *(u32 *)(teb + 0x2000 + 0x34); if (le != last32) { fprintf(stderr, "[le32] %u -> %u at entry of %s\n", last32, le, id < 8192 && sysnames[id] ? sysnames[id] : "?"); last32 = le;
          if (le == 127) { u32 lo = getenv("NT_LE32LO") ? strtoul(getenv("NT_LE32LO"),0,0) : 0x1fe000, hi = 0x200000;
            u32 peb32 = *(u32 *)(teb + 0x2000 + 0x30), ldr = *(u32 *)(u64)(peb32 + 0xc), head = ldr + 0xc; u32 mb[64], ms[64]; char mn[64][40]; int nm = 0;
            for (u32 e = *(u32 *)(u64)head; e != head && nm < 64; e = *(u32 *)(u64)e) { mb[nm] = *(u32 *)(u64)(e + 0x18); ms[nm] = *(u32 *)(u64)(e + 0x20); unsigned short l = *(unsigned short *)(u64)(e + 0x2c); u32 b = *(u32 *)(u64)(e + 0x30); int k; for (k = 0; k < l / 2 && k < 39; k++) mn[nm][k] = (char)((unsigned short *)(u64)b)[k]; mn[nm][k] = 0; nm++; }
            for (u32 a = lo; a < hi; a += 4) { u32 v = *(u32 *)(u64)a; for (int m = 0; m < nm; m++) if (v >= mb[m] + 0x1000 && v < mb[m] + ms[m] && strcmp(mn[m], "Wow.exe")) { fprintf(stderr, "  [stk %#x] %#x %s+%#x\n", a, v, mn[m], v - mb[m]); break; } }
            { u64 cpu = *(u64 *)(teb + 0x1488); if (cpu) { u8 *cx = (u8 *)(cpu + 4); u32 eip = *(u32 *)(cx + 0xb8), ebp = *(u32 *)(cx + 0xb4), esp = *(u32 *)(cx + 0xc4);
                fprintf(stderr, "  [ctx32] eip=%#x esp=%#x ebp=%#x\n", eip, esp, ebp);
                for (int f = 0; f < 24 && ebp > 0x10000 && ebp < 0x80000000u; f++) { u32 ra = *(u32 *)(u64)(ebp + 4); const char *mnm = "?"; u32 off = ra; for (int m = 0; m < nm; m++) if (ra >= mb[m] && ra < mb[m] + ms[m]) { mnm = mn[m]; off = ra - mb[m]; break; }
                  fprintf(stderr, "  [bt32 %d] ebp=%#x ret=%#x %s+%#x\n", f, ebp, ra, mnm, off); u32 nx = *(u32 *)(u64)ebp; if (nx <= ebp) break; ebp = nx; } } } } } } }
    { static int lw = -1; static __thread u32 lastle; if (lw < 0) { const char *e = getenv("NT_LETRACE"); lw = e ? atoi(e) : 0; }  /* NT_LETRACE=122: report where TEB LastErrorValue first became that value (rip + code return addresses) */
      if (lw && teb) { u32 le = *(u32 *)(teb + 0x68); if (le == (u32)lw && lastle != le) {
          char b[256]; int n = snprintf(b, sizeof b, "[letrace %d/%ld] lasterr=%u at entry of %s rip=%#llx\n", (int)getpid(), syscall(SYS_gettid), le, id < 8192 && sysnames[id] ? sysnames[id] : "?", (unsigned long long)r[REG_RIP]); write(2, b, n);
          u64 *s = (u64 *)r[REG_RSP]; FILE *mf = fopen("/proc/self/maps", "r"); char ln[512];
          for (int j = 0; j < 160 && mf; j++) { u64 v = s[j]; if (v < 0x10000) continue; rewind(mf);
              while (fgets(ln, sizeof ln, mf)) { unsigned long lo, hi, off; char perm[8]; if (sscanf(ln, "%lx-%lx %7s %lx", &lo, &hi, perm, &off) == 4 && v >= lo && v < hi) { if (perm[2] == 'x') { char *nl = strchr(ln, '\n'); if (nl) *nl = 0; fprintf(stderr, "  [%3d] %#lx lo=%#lx +%#lx %s\n", j, (unsigned long)v, lo, (unsigned long)(v - lo + off), ln + 49 < ln + strlen(ln) ? ln + 49 : ""); } break; } } }
          if (mf) fclose(mf); }
        lastle = le; } }
    if (hw_n) hw_arm();
    struct sc c; c.r = r;
    c.a[0] = r[REG_R10]; c.a[1] = r[REG_RDX]; c.a[2] = r[REG_R8]; c.a[3] = r[REG_R9];
    u64 *sp = (u64 *)r[REG_RSP];
    { u64 lim = 0x1000 - ((u64)sp & 0xfff); /* bytes left in sp's page */
      int ok_all = (lim >= 17*8); if (!ok_all) { unsigned char vec; u64 pg = ((u64)sp & ~0xfffULL) + 0x1000; ok_all = (mincore((void *)pg, 1, &vec) == 0); }
      for (int i = 4; i < 16; i++) c.a[i] = (ok_all || (u64)(i - 4 + 5) * 8 < lim) ? sp[i - 4 + 5] : 0; }
    const char *name = id < 8192 && sysnames[id] ? sysnames[id] : "NtUnknown";
    static __thread char unkname[32]; if (name[2] == 'U' && !strcmp(name, "NtUnknown")) { snprintf(unkname, sizeof unkname, "NtUnknown#%x", (unsigned)id); name = unkname; }
    NTSTATUS st; u64 kret = 0; int kdone = 0;
    if (id >= 0x1000) { if (!ENVC("NT_WIN32K")) st = (NTSTATUS)0xC000001C; else { u32 edg = ed_before(id); sud_selector = BLOCK; st = ntk_syscall(id, c.a, &kret); sud_selector = ALLOW; if (st == 0) { kdone = 1; } ed_after(id, edg, c.a, st == 0 && (u32)kret == 0, r); } }
    else if (id == 0xFEE) st = ntgpu_syscall(&c);
    else { if (slow) { struct handle *sh = c.a[0] ? h_get(c.a[0]) : NULL; if (sh && sh != &htab[MAXH-1] && sh->path[0]) snprintf(sl_path, sizeof sl_path, "%s", sh->path); }
           h_cursys = name; h_cursp = sp; h_allocfail = 0;
           apc_alertable = IS_ALERTABLE(name, c.a);
           if (apc_alertable && nuapc && apc_pending(apc_cur_tid())) st = !SCIS(name, "NtTestAlert") ? (NTSTATUS)0xC0 /* STATUS_USER_APC */ : 0;   /* pending: no wait at all */
           else st = do_syscall(name, &c, uc); if (h_allocfail && st == ST_OK) st = (NTSTATUS)0xC000009A; /* STATUS_INSUFFICIENT_RESOURCES */ }
    if ((u32)st >= 0xFFFFFF00u && getenv("NT_VMLOG")) fprintf(stderr, "[sys:%d] %s(%#lx,%#lx,%#lx,%#lx) returned errno-like status %#x\n", (int)syscall(SYS_gettid), name, c.a[0], c.a[1], c.a[2], c.a[3], (u32)st);
    { static int rg = -1; if (rg < 0) rg = getenv("NT_EXITTRACE") != NULL; if (rg && st != (NTSTATUS)0x7fffffff) { struct sring *e = &sring[sring_n++ & 127]; e->name = name; e->st = (u32)st; e->a0 = c.a[0]; e->a1 = c.a[1]; e->a2 = c.a[2]; e->a3 = c.a[3]; e->tid = (int)syscall(SYS_gettid); } }
    { static const char *ftr = (const char *)1; if (ftr == (const char *)1) ftr = getenv("NT_FILETRACE");   /* debug: file calls on handles whose path contains this */
      if (ftr && id < 0x1000 && name[2] != 'U' && (strstr(name, "File") || strstr(name, "Section") || SCIS(name, "NtClose"))) {
        struct handle *fh = NULL; char pth[600] = "";
        if (SCIS(name, "NtCreateFile") || SCIS(name, "NtOpenFile")) { u64 oa = c.a[2]; if (oa) { u64 us = *(u64 *)(oa + 16); if (us) { u16 *b = *(u16 **)(us + 8); int n = *(u16 *)us / 2; if (b) u16_to_ascii(b, n, pth, sizeof pth); } } }
        else if (c.a[0] && (fh = h_get(c.a[0])) && fh != &htab[MAXH-1]) snprintf(pth, sizeof pth, "%s", fh->path);
        if (pth[0] && strcasestr(pth, ftr)) {
          char extra[160] = "";
          if (SCIS(name, "NtReadFile") || SCIS(name, "NtWriteFile")) snprintf(extra, sizeof extra, " len=%lu off=%lld", (unsigned long)(u32)c.a[6], c.a[7] ? *(long long *)c.a[7] : -1LL);
          else if (SCIS(name, "NtLockFile")) snprintf(extra, sizeof extra, " off=%llu len=%llu excl=%lu wait=%lu", *(unsigned long long *)c.a[5], *(unsigned long long *)c.a[6], (unsigned long)(c.a[9] & 0xff), (unsigned long)(c.a[8] & 0xff));
          else if (SCIS(name, "NtUnlockFile")) snprintf(extra, sizeof extra, " off=%llu len=%llu", *(unsigned long long *)c.a[2], *(unsigned long long *)c.a[3]);
          else if (SCIS(name, "NtSetInformationFile") || SCIS(name, "NtQueryInformationFile")) snprintf(extra, sizeof extra, " class=%lu len=%lu%s", (unsigned long)(u32)c.a[4], (unsigned long)(u32)c.a[3], SCIS(name, "NtSetInformationFile") && (u32)c.a[4] == 20 ? "" : "");
          else if (SCIS(name, "NtCreateFile")) snprintf(extra, sizeof extra, " access=%#lx share=%#lx disp=%lu opts=%#lx", (unsigned long)(u32)c.a[1], (unsigned long)(u32)c.a[6], (unsigned long)(u32)c.a[7], (unsigned long)(u32)c.a[8]);
          if (SCIS(name, "NtSetInformationFile") && (u32)c.a[4] == 20 && c.a[2]) snprintf(extra + strlen(extra), sizeof extra - strlen(extra), " eof=%lld", *(long long *)c.a[2]);
          fprintf(stderr, "[ftr %d/%ld] %s %s = %#x%s\n", getpid(), (long)syscall(SYS_gettid), name, pth, (u32)st, extra);
        } } }
    if (st == (NTSTATUS)0x7fffffff) { if (trace) fprintf(stderr, "[sys] %s -> context switch rip=%#llx\n", name, (unsigned long long)r[REG_RIP]); }
    else {
        if (trace) {
            if (kdone) fprintf(stderr, "[sys] %s(%#lx,%#lx,%#lx,%#lx) = %#x ret=%#lx\n", name, c.a[0], c.a[1], c.a[2], c.a[3], (u32)st, (unsigned long)kret); else
            fprintf(stderr, "[sys:%d] %s(%#lx,%#lx,%#lx,%#lx) = %#x\n", (int)syscall(SYS_gettid), name, c.a[0], c.a[1], c.a[2], c.a[3], (u32)st);
        }
        { static int nl = -1; if (nl < 0) nl = getenv("NT_NANOLOG") != NULL;   /* debug: who reports on the protection's event 0xb4 */
          if (ns_depth) { ns_rec(r, 3); fprintf(stderr, "[nanostep] tid=%ld step=%llu sys %s(%#lx,%#lx,%#lx,%#lx) = %#x\n", (long)syscall(SYS_gettid), (unsigned long long)ns_steps, name, c.a[0], c.a[1], c.a[2], c.a[3], (u32)st); }
          if (nl && SCIS(name, "NtSetEvent") && c.a[0] == 0xb4) { if (ns_t0 == 0) ns_t0 = ns_now(); if (ns_depth && ns_sticky) ns_sb4 = 1; else if (ns_depth) { r[REG_EFL] &= ~0x100; ns_stop("setb4"); } }
          { static int tw = -1; static u64 tlast; if (tw < 0) tw = getenv("NT_TAILWATCH") != NULL;   /* debug: when does exe+0x3c71e60 (past .text VirtualSize) change */
            if (tw && exe_pe.base && exe_pe.size > 0x3c72000) { static int mf = -1; if (mf < 0) mf = open("/proc/self/mem", O_RDONLY); u64 v = 0;
              pread(mf, &v, 8, (off_t)(u64)(exe_pe.base + 0x3c71e60));
              if (v != tlast) { fprintf(stderr, "[tail] tid=%ld after %s(%#lx,%#lx,%#lx,%#lx)=%#x rip=%#llx: %#llx -> %#llx\n", (long)syscall(SYS_gettid), name, c.a[0], c.a[1], c.a[2], c.a[3], (u32)st,
                                    (unsigned long long)r[REG_RIP], (unsigned long long)tlast, (unsigned long long)v); tlast = v; } } }
          if (nl && getenv("NT_DUMPEXE") && SCIS(name, "NtSetEvent") && c.a[0] == 0xb4) { static int nd; if (nd < 3) {   /* debug: the exe's view as is (PROT_NONE pages too) */
              char fn[64]; snprintf(fn, sizeof fn, "/tmp/wowp/exe.%d.bin", nd++); int mf = open("/proc/self/mem", O_RDONLY), of = open(fn, O_WRONLY | O_CREAT | O_TRUNC, 0644);
              static u8 pg[65536]; for (u64 a = 0; mf >= 0 && of >= 0 && a < exe_pe.size; a += sizeof pg) { ssize_t k = pread(mf, pg, sizeof pg, (off_t)(u64)(exe_pe.base + a)); if (k <= 0) { memset(pg, 0xcc, sizeof pg); k = sizeof pg; } write(of, pg, k); }
              if (mf >= 0) close(mf); if (of >= 0) close(of); fprintf(stderr, "[nano] dumped exe %p+%#x to %s\n", exe_pe.base, exe_pe.size, fn); } }
          if (nl && getenv("NT_DUMPMOD") && SCIS(name, "NtSetEvent") && c.a[0] == 0xb4) { static int nd; if (nd < 2) {   /* debug: NT_DUMPMOD=comctl32.dll dumps that module's view */
              const char *want = getenv("NT_DUMPMOD"); for (int i = 0; i < nmods; i++) if (!strcasecmp(mods[i].name, want)) {
                char fn[96]; snprintf(fn, sizeof fn, "/tmp/wowp/mod.%s.%d.%llx.bin", want, nd, (unsigned long long)mods[i].base); int mf = open("/proc/self/mem", O_RDONLY), of = open(fn, O_WRONLY | O_CREAT | O_TRUNC, 0644);
                static u8 pg[4096]; for (u64 a = 0; mf >= 0 && of >= 0 && a < mods[i].size; a += sizeof pg) { ssize_t k = pread(mf, pg, sizeof pg, (off_t)(mods[i].base + a)); if (k <= 0) { memset(pg, 0xcc, sizeof pg); k = sizeof pg; } write(of, pg, k); }
                if (mf >= 0) close(mf); if (of >= 0) close(of); fprintf(stderr, "[nano] dumped %s %#llx+%#llx to %s\n", want, (unsigned long long)mods[i].base, (unsigned long long)mods[i].size, fn); } nd++; } }
          if (nl && SCIS(name, "NtSetEvent") && c.a[0] == 0xb4) { u64 o; const char *m = mod_for((u64)r[REG_RIP], &o);
            fprintf(stderr, "[nano] setb4 tid=%ld rip=%s+%#llx rsp=%p\n", (long)syscall(SYS_gettid), m, (unsigned long long)o, (void *)sp);
            for (int j = 0; j < 2048 && mem_readable(sp + j, 8); j++) { u64 v = sp[j]; m = mod_for(v, &o); if (strcmp(m, "?")) fprintf(stderr, "[nano]   [%4d] %#llx %s+%#llx\n", j, (unsigned long long)v, m, (unsigned long long)o); } } }
        { static int sto = -1; static u32 stv; if (sto < 0) { const char *e = getenv("NT_STTRACE"); sto = e != NULL; if (e) stv = (u32)strtoul(e, NULL, 16); }  /* NT_STTRACE=c0000023: log every syscall returning that status; NT_STTRACE=0: every non-success status */
          if (sto && (stv ? (u32)st == stv : ((u32)st >= 0x80000000u && (u32)st != 0xC0000034u))) fprintf(stderr, "[sttrace %d/%ld] %s(%#lx,%#lx,%#lx,%#lx,%#lx,%#lx) = %#x\n", (int)getpid(), syscall(SYS_gettid), name, c.a[0], c.a[1], c.a[2], c.a[3], c.a[4], c.a[5], (u32)st); }
        if (st == ST_NOTIMPL) miss_log("unimplemented %s(%#lx,%#lx)", name, c.a[0], c.a[1]);
        if (st == ST_NOTIMPL) {   /* tally by service; NT_UNIMPL=1 prints the table at exit. A runaway loop of unimplemented calls still aborts. */
            static struct { char n[40]; int c; } un[96]; static int nun; int k = 0; while (k < nun && strcmp(un[k].n, name)) k++;
            if (k == nun && nun < 96) { snprintf(un[nun].n, 40, "%s", name); nun++; if (getenv("NT_UNIMPL")) fprintf(stderr, "[unimpl] %s(%#lx,%#lx,%#lx,%#lx,%#lx,%#lx)\n", name, c.a[0], c.a[1], c.a[2], c.a[3], c.a[4], c.a[5]); } if (k < nun) un[k].c++;
            if (++nunimpl > 5000000) { fprintf(stderr, "too many unimplemented\n"); _exit(97); } }
        r[REG_RAX] = kdone ? (greg_t)kret : (greg_t)(u32)st; if (!kdone && st < 0) r[REG_RAX] = (greg_t)(int64_t)st & 0xffffffff;
        if (apc_alertable && (st == (NTSTATUS)0xC0 || SCIS(name, "NtTestAlert")) && nuapc) apc_deliver(r, uc);
    }
    apc_alertable = 0;
    *(u64 *)(teb + 8) = save_sb; *(u64 *)(teb + 0x10) = save_sl; sc_user_rsp = save_ursp; sc_user_rip = save_urip; user_sb = save_usb; user_sl = save_usl;
    if (slow) { u64 t2 = slow_now(), wait = slow_bw_ns - sl_w0, run = t2 - sl_t1; slow_run_ns += run; slow_calls++;
        if ((wait >= slow_ns || run >= slow_ns) && (slow_block || !slow_blocking(name))) {
            int oi = slow_oa_arg(name); if (oi >= 0 && st >= 0 && c.a[oi]) slow_oa_name(c.a[oi], sl_path, sizeof sl_path);
            char b[600]; int n = snprintf(b, sizeof b, "[slow %u %s] %s wait=%.1fms run=%.1fms st=%#x holder=%u:%s args=(%#lx,%#lx,%#lx,%#lx,%#lx,%#lx)%s%s\n", slow_gettid(), ntk_my_name(), name,
                                          wait / 1e6, run / 1e6, (u32)st, slow_last_holder, slow_last_holder_svc ? slow_last_holder_svc : "-", c.a[0], c.a[1], c.a[2], c.a[3], c.a[4], c.a[5], sl_path[0] ? " path=" : "", sl_path);
            write(2, b, n); }
        slow_summary(t2); slow_name = NULL; }
    nt_baton_leave(took);
    ut_k_leave(uk);
    sud_selector = BLOCK;
    if (st != (NTSTATUS)0x7fffffff) syscall_tf_trap(uc, si, tf_in);
}


/* rip lies in an anonymous executable mapping that is not ntlayer's own text: code the guest allocated and wrote (Wow.exe runs its
   unpacked code from a PAGE_EXECUTE_READWRITE region). Host libraries (libc, the Vulkan driver of ntlayer-direct) are file-backed. */
static int guest_anon_code(u64 rip)
{
    if (rip >= (u64)&__executable_start && rip < (u64)&etext) return 0;
    int fd = open("/proc/self/maps", O_RDONLY | O_CLOEXEC); if (fd < 0) return 0;
    static char buf[1 << 16]; static int busy; if (__atomic_exchange_n(&busy, 1, __ATOMIC_ACQUIRE)) { close(fd); return 0; }
    int found = 0, len = 0, n; char *ln, *nl;
    while ((n = read(fd, buf + len, sizeof buf - 1 - len)) > 0 || len) {
        if (n > 0) len += n; buf[len] = 0;
        for (ln = buf; (nl = strchr(ln, '\n')); ln = nl + 1) { *nl = 0; unsigned long lo, hi; char pr[8]; unsigned long fo; unsigned dmaj, dmin; unsigned long ino; int pos = 0;
            if (sscanf(ln, "%lx-%lx %7s %lx %x:%x %lu %n", &lo, &hi, pr, &fo, &dmaj, &dmin, &ino, &pos) >= 7 && rip >= lo && rip < hi) {
                found = pr[2] == 'x' && ino == 0 && (!pos || !ln[pos]); goto done; } }
        len = strlen(ln); memmove(buf, ln, len); if (n <= 0) break; }
done:
    __atomic_store_n(&busy, 0, __ATOMIC_RELEASE); close(fd); return found;
}

static int deliver_nt_exception(ucontext_t *uc, int sig, siginfo_t *si)
{
    greg_t *r = uc->uc_mcontext.gregs; u64 rip = r[REG_RIP];
    /* a rip in no known module is normally a host (ntlayer) fault, but 32-bit code is always guest: a call through a dead pointer
       (Wow's exit-time VEH calls 0x8950fce4) or into manually mapped code faults there, and Windows dispatches that AV like any other.
       So is 64-bit code in guest-allocated executable memory: Wow.exe's unpacked code read through a NULL pointer at 36 minutes, its own
       handler never saw it and the whole game died. */
    u64 off; const char *mn = mod_for(rip, &off);
    /* a call through a NULL (or tiny) pointer: rip is unmapped, the faulting code is the caller whose return address is at [rsp]. A WoW
       worker thread did this at 20 minutes in from its unpacked code and the host handler took the whole game down. */
    int null_call = 0;
    if (!strcmp(mn, "?") && teb && rip < 0x10000 && mem_readable((void *)r[REG_RSP], 8)) {
        u64 ret = *(u64 *)r[REG_RSP], roff; null_call = strcmp(mod_for(ret, &roff), "?") || guest_anon_code(ret); }
    if (!strcmp(mn, "?") && (r[REG_CSGSFS] & 0xffff) != 0x23 && !null_call && !(teb && guest_anon_code(rip))) return 0;
    static u64 disp; if (!disp) disp = (u64)find_export(ntdll_img, "KiUserExceptionDispatcher"); if (!disp) return 0;
    u32 code = sig == SIGSEGV || sig == SIGBUS ? 0xC0000005 : sig == SIGFPE ? (si->si_code == FPE_INTDIV ? 0xC0000094 : 0xC000008E) : sig == SIGILL ? 0xC000001D : sig == SIGTRAP ? (si->si_code == TRAP_TRACE ? 0x80000004 /* STATUS_SINGLE_STEP */ : 0x80000003) : 0xC0000005;
    if (exc_code_override) code = exc_code_override;
    if ((r[REG_CSGSFS] & 0xffff) != 0x23) widen_sl64((u64)r[REG_RSP]);
    u64 fr = ((u64)r[REG_RSP] - 0x80 - 0x5c0) & ~0xfull; u8 *cx = (u8 *)fr, *er = cx + 0x4f0, *mf = cx + 0x590;
    if (alt_floor_hit((u64)r[REG_RSP], fr, "exception")) return 0;
    if (!mem_readable(cx, 0x640)) {
        fprintf(stderr, "[seh] no room for exception %#x frame: rip=%s+%#llx rsp=%#llx teb sb=%#llx sl=%#llx ds=%#llx\n", code, mn, (unsigned long long)off,
                (unsigned long long)r[REG_RSP], teb ? *(unsigned long long *)(teb + 8) : 0ULL, teb ? *(unsigned long long *)(teb + 0x10) : 0ULL, teb ? *(unsigned long long *)(teb + 0x1478) : 0ULL);
        char ln[256]; FILE *mp = fopen("/proc/self/maps", "r"); while (mp && fgets(ln, sizeof ln, mp)) { unsigned long lo, hi; if (sscanf(ln, "%lx-%lx", &lo, &hi) == 2 && hi + 0x400000 > (u64)r[REG_RSP] && lo < (u64)r[REG_RSP] + 0x400000) fputs(ln, stderr); } if (mp) fclose(mp);
        return 0; }
    memset(cx, 0, 0x5c0);
    *(u32 *)(cx + 0x30) = 0x10000F; *(u32 *)(cx + 0x34) = 0x1f80;
    *(u16 *)(cx + 0x38) = 0x33; *(u16 *)(cx + 0x3a) = 0x2b; *(u16 *)(cx + 0x3c) = 0x2b; *(u16 *)(cx + 0x3e) = 0x53; *(u16 *)(cx + 0x40) = 0x2b; *(u16 *)(cx + 0x42) = 0x2b;
    *(u32 *)(cx + 0x44) = (u32)r[REG_EFL];
    *(u64 *)(cx + 0x78) = r[REG_RAX]; *(u64 *)(cx + 0x80) = r[REG_RCX]; *(u64 *)(cx + 0x88) = r[REG_RDX]; *(u64 *)(cx + 0x90) = r[REG_RBX];
    *(u64 *)(cx + 0x98) = r[REG_RSP]; *(u64 *)(cx + 0xa0) = r[REG_RBP]; *(u64 *)(cx + 0xa8) = r[REG_RSI]; *(u64 *)(cx + 0xb0) = r[REG_RDI];
    *(u64 *)(cx + 0xb8) = r[REG_R8]; *(u64 *)(cx + 0xc0) = r[REG_R9]; *(u64 *)(cx + 0xc8) = r[REG_R10]; *(u64 *)(cx + 0xd0) = r[REG_R11];
    *(u64 *)(cx + 0xd8) = r[REG_R12]; *(u64 *)(cx + 0xe0) = r[REG_R13]; *(u64 *)(cx + 0xe8) = r[REG_R14]; *(u64 *)(cx + 0xf0) = r[REG_R15];
    *(u64 *)(cx + 0xf8) = rip;
    if (uc->uc_mcontext.fpregs) for (int i = 0; i < 16; i++) memcpy(cx + 0x1a0 + i * 16, &uc->uc_mcontext.fpregs->_xmm[i], 16);
    *(u32 *)er = code; *(u64 *)(er + 0x10) = rip;
    if (code == 0xC0000005 || code == 0xC00000FD) { *(u32 *)(er + 0x18) = 2; *(u64 *)(er + 0x20) = (r[REG_ERR] & 0x10) ? 8 : (r[REG_ERR] & 2) ? 1 : 0; *(u64 *)(er + 0x28) = (u64)si->si_addr; }
    if (code == 0x80000003) { *(u64 *)(er + 0x10) = rip - 1; *(u64 *)(cx + 0xf8) = rip - 1; *(u32 *)(er + 0x18) = 1; }   /* KiBreakpointTrap: Rip back on the int3, Information[0] = BREAKPOINT_BREAK */
    { static int nl = -1; if (nl < 0) nl = getenv("NT_NANOLOG") != NULL;   /* debug: nanomite int3s in the exe (registers, stack, clocks) */
      if (nl && (code == 0x80000003 || code == 0xC0000005) && !strcmp(mn, "exe")) { u32 lo, hi; __asm__ volatile("rdtsc" : "=a"(lo), "=d"(hi)); struct timespec m; clock_gettime(CLOCK_MONOTONIC, &m);
        fprintf(stderr, "[nano] tid=%ld exe+%#llx efl=%#llx rax=%#llx rcx=%#llx rdx=%#llx rbx=%#llx rsp=%#llx rbp=%#llx rsi=%#llx rdi=%#llx r8=%#llx r9=%#llx r10=%#llx r11=%#llx r12=%#llx r13=%#llx r14=%#llx r15=%#llx it=%#llx tc=%#x tsc=%#llx mono=%ld.%09ld\n",
                (long)syscall(SYS_gettid), (unsigned long long)off - 1, (unsigned long long)r[REG_EFL], (unsigned long long)r[REG_RAX], (unsigned long long)r[REG_RCX], (unsigned long long)r[REG_RDX], (unsigned long long)r[REG_RBX],
                (unsigned long long)r[REG_RSP], (unsigned long long)r[REG_RBP], (unsigned long long)r[REG_RSI], (unsigned long long)r[REG_RDI], (unsigned long long)r[REG_R8], (unsigned long long)r[REG_R9],
                (unsigned long long)r[REG_R10], (unsigned long long)r[REG_R11], (unsigned long long)r[REG_R12], (unsigned long long)r[REG_R13], (unsigned long long)r[REG_R14], (unsigned long long)r[REG_R15],
                *(unsigned long long *)0x7ffe0008, *(u32 *)0x7ffe0320, ((unsigned long long)hi << 32) | lo, (long)m.tv_sec, m.tv_nsec);
        if (mem_readable((void *)r[REG_RSP], 64)) { u64 *q = (u64 *)r[REG_RSP]; fprintf(stderr, "[nano]  stk %#llx %#llx %#llx %#llx %#llx %#llx %#llx %#llx\n", q[0], q[1], q[2], q[3], q[4], q[5], q[6], q[7]); }
        if (mem_readable((void *)rip, 16)) { u8 *q = (u8 *)rip; fprintf(stderr, "[nano]  code"); for (int i = 0; i < 16; i++) fprintf(stderr, " %02x", q[i]); fputc('\n', stderr); } } }
    if (code == 0x80000004) *(u32 *)(cx + 0x44) &= ~0x100u;   /* KiDebugTrapOrFault clears TF in the trap frame */
    if (sig == SIGTRAP) r[REG_EFL] &= ~0x100;
    *(u64 *)mf = rip; *(u64 *)(mf + 8) = 0x33; *(u64 *)(mf + 0x10) = r[REG_EFL]; *(u64 *)(mf + 0x18) = r[REG_RSP]; *(u64 *)(mf + 0x20) = 0x2b;
    { static long ns_at = -2; static double ns_after; if (ns_at == -2) { const char *e = getenv("NT_NANOSTEP"); ns_at = e ? (!strcmp(e, "any") ? -3 : strtol(e, 0, 16)) : -1; ns_after = getenv("NT_NANOSTEP_T") ? atof(getenv("NT_NANOSTEP_T")) : 25; }
      if (ns_depth) { *(u32 *)(cx + 0x44) &= ~0x100u; *(u64 *)(mf + 0x10) &= ~0x100ull; ns_depth++; ns_rec(r, 1 | (u64)code << 32);
          fprintf(stderr, "[nanostep] tid=%ld step=%llu nested exception %#x at %s+%#llx depth=%d\n", (long)syscall(SYS_gettid), (unsigned long long)ns_steps, code, mn, (unsigned long long)off, ns_depth); }
      else if (ns_at != -1 && !strcmp(mn, "exe") && (ns_at == -3 ? (code == 0x80000003 || code == 0xC0000005) : code == 0x80000003 && off - 1 == (u64)ns_at) && ns_t0 > 0 && ns_now() - ns_t0 >= ns_after) ns_start(r, code);
      else { static long av_at = -2; if (av_at == -2) av_at = getenv("NT_NANOSTEP_AV") ? strtol(getenv("NT_NANOSTEP_AV"), 0, 16) : -1;
        if (av_at >= 0 && code == 0xC0000005 && !strcmp(mn, "exe") && off == (u64)av_at) { ns_sticky = 1; ns_start(r, code); }
        { static long wr_lo = -2, wr_hi; if (wr_lo == -2) { const char *e = getenv("NT_WLREGS"); wr_lo = e ? strtol(e, (char **)&e, 16) : -1; if (e && *e == '-') wr_hi = strtol(e + 1, 0, 16); }   /* NT_WLREGS=lo-hi: CONTEXT GPRs at every Wow_loader exception in [lo,hi] */
          if (wr_lo >= 0 && !strcmp(mn, "Wow_loader.dll") && off >= (u64)wr_lo && off <= (u64)wr_hi) { u64 *g = (u64 *)(cx + 0x78);
            fprintf(stderr, "[wlregs] tid=%ld %#x +%#llx rax=%llx rcx=%llx rdx=%llx rbx=%llx rsp=%llx rbp=%llx rsi=%llx rdi=%llx r8=%llx r9=%llx r10=%llx r11=%llx r12=%llx r13=%llx r14=%llx r15=%llx efl=%x\n",
              (long)syscall(SYS_gettid), code, (unsigned long long)off, g[0], g[1], g[2], g[3], g[4], g[5], g[6], g[7], g[8], g[9], g[10], g[11], g[12], g[13], g[14], g[15], *(u32 *)(cx + 0x44));
            u64 *q = (u64 *)g[4]; if (mem_readable(q, 128)) { fprintf(stderr, "[wlregs]  stk"); for (int i = 0; i < 16; i++) fprintf(stderr, " %llx", q[i]); fputc('\n', stderr); } } }
        /* NT_NANOSTEP_WL=<Wow_loader offset of an int3>: sticky trace from its first dispatch, no time gate */
        static long wl_at = -2; static int wl_done; if (wl_at == -2) wl_at = getenv("NT_NANOSTEP_WL") ? strtol(getenv("NT_NANOSTEP_WL"), 0, 16) : -1;
        if (wl_at >= 0 && !wl_done && code == 0x80000003 && !strcmp(mn, "Wow_loader.dll") && (off == (u64)wl_at || off - 1 == (u64)wl_at)) { wl_done = 1; ns_sticky = 1; ns_start(r, code); } } }
    /* fault in 32-bit (WoW64) code: like KiDispatchException for a compat-mode trap frame, the CONTEXT carries SegCs=0x23
       and the 32-bit registers, the frame stays on the 32-bit stack, and the 64-bit KiUserExceptionDispatcher runs in long
       mode; ntdll calls Wow64PrepareForException, which moves the frame to the 64-bit stack held in r14 (wow64cpu keeps it
       there while 32-bit code runs) and BTCpuResetToConsistentState stores the 32-bit state and reflects it to the guest. */
    if ((r[REG_CSGSFS] & 0xffff) == 0x23) {
        *(u16 *)(cx + 0x38) = 0x23; *(u16 *)(cx + 0x3a) = 0x2b; *(u16 *)(cx + 0x3c) = 0x2b; *(u16 *)(cx + 0x3e) = 0x63; *(u16 *)(cx + 0x40) = 0x2b; *(u16 *)(cx + 0x42) = 0x2b;
        *(u64 *)(mf + 8) = 0x23;
        r[REG_CSGSFS] = (r[REG_CSGSFS] & ~0xffffULL) | 0x33;
        static int n32; static int n32all = -1; if (n32all < 0) n32all = !!getenv("NT_EXC32ALL"); if (++n32 <= 6 || n32all) { u64 o32; const char *m32 = mod_for(rip, &o32); fprintf(stderr, "[seh] 32-bit exception %#x at eip %#llx %s+%#llx (r14=%#llx) -> wow64\n", code, (unsigned long long)rip, m32, (unsigned long long)o32, (unsigned long long)r[REG_R14]); }
        if (getenv("NT_EXCSTK") && (n32 <= 6 || n32all) && mem_readable((void *)(r[REG_RSP] & 0xffffffffULL), 0x100)) {   /* debug: 64 dwords of the 32-bit stack (return addresses) */
            u32 *sp = (u32 *)(r[REG_RSP] & 0xffffffffULL); fprintf(stderr, "[excstk] esp=%p eax=%#llx ecx=%#llx edx=%#llx esi=%#llx:", (void *)sp, r[REG_RAX], r[REG_RCX], r[REG_RDX], r[REG_RSI]);
            for (int k = 0; k < 64; k++) fprintf(stderr, "%s%08x", k % 8 ? " " : "\n[excstk] ", sp[k]); fputc('\n', stderr); }
        if (getenv("NT_EXCSCAN") && n32 == 1) {   /* debug: find every copy of a byte pattern below 4 GB (where did a heap-smashing string come from) */
            const char *pat = getenv("NT_EXCSCAN"); size_t pl = strlen(pat); FILE *mf2 = fopen("/proc/self/maps", "r"); char ln[512]; int hits = 0;
            while (mf2 && fgets(ln, sizeof ln, mf2) && hits < 60) { unsigned long lo, hi; char pr[8]; if (sscanf(ln, "%lx-%lx %7s", &lo, &hi, pr) != 3 || pr[0] != 'r' || hi > 0x100000000UL) continue;
                for (unsigned long a = lo; a + pl <= hi && hits < 60; a++) if (!memcmp((void *)a, pat, pl)) { unsigned long s = a; while (s > lo && s > a - 64 && ((u8 *)s)[-1] >= 0x20 && ((u8 *)s)[-1] < 0x7f) s--;
                    fprintf(stderr, "[excscan] %#lx (str@%#lx): ", a, s); for (unsigned long q = a - 32 < lo ? lo : a - 32; q < a + 64 && q < hi; q++) fprintf(stderr, "%c", ((u8 *)q)[0] >= 0x20 && ((u8 *)q)[0] < 0x7f ? ((u8 *)q)[0] : '.');
                    fprintf(stderr, "\n"); hits++; } }
            if (mf2) fclose(mf2); }
        if (getenv("NT_EXCDUMP") && n32 == 1) { unsigned long a = strtoul(getenv("NT_EXCDUMP"), 0, 16), l = strchr(getenv("NT_EXCDUMP"), ':') ? strtoul(strchr(getenv("NT_EXCDUMP"), ':') + 1, 0, 16) : 0x100;
            for (unsigned long q = a; q < a + l; q += 16) { if (!mem_readable((void *)q, 16)) { fprintf(stderr, "[excdump] %#lx unreadable\n", q); break; }
                fprintf(stderr, "[excdump] %08lx:", q); for (int k = 0; k < 16; k += 4) fprintf(stderr, " %08x", *(u32 *)(q + k)); fprintf(stderr, "  "); for (int k = 0; k < 16; k++) { u8 c = ((u8 *)q)[k]; fputc(c >= 0x20 && c < 0x7f ? c : '.', stderr); } fputc('\n', stderr); } }
        if (getenv("NT_EXCPEEK") && n32 <= 2) { u32 pv = 0; u64 pa = strtoull(getenv("NT_EXCPEEK"), 0, 16); struct iovec li = { &pv, 4 }, ri = { (void *)pa, 4 };
            syscall(SYS_process_vm_readv, getpid(), &li, 1, &ri, 1, 0); fprintf(stderr, "[excpeek] %#llx = %#x\n", (unsigned long long)pa, pv); }
        if (getenv("NT_EXCTLS") && n32 <= 2) {   /* debug: the faulting thread's TEB32 TLS vector and the first bytes of each TLS block */
            u64 t64; __asm__ volatile("movq %%gs:0x30, %0" : "=r"(t64)); u32 t32 = mem_readable((void *)(t64 + 0x2000), 0x40) ? *(u32 *)(t64 + 0x2000 + 0x18) : 0, vec = 0, ent[16];
            if (!t32 || !mem_readable((void *)(u64)t32, 0x40)) { fprintf(stderr, "[exctls] no teb32 (t64=%#llx)\n", (unsigned long long)t64); t32 = (u32)r[REG_RCX]; } struct iovec li = { &vec, 4 }, ri = { (void *)(u64)(t32 + 0x2c), 4 };
            syscall(SYS_process_vm_readv, getpid(), &li, 1, &ri, 1, 0); fprintf(stderr, "[exctls] teb32=%#x tid=%u vec=%#x\n", t32, *(u32 *)(u64)(t32 + 0x24), vec);
            struct iovec l2 = { ent, sizeof ent }, r2 = { (void *)(u64)vec, sizeof ent }; if (vec && syscall(SYS_process_vm_readv, getpid(), &l2, 1, &r2, 1, 0) == (ssize_t)sizeof ent)
                for (int k = 0; k < 16; k++) { u32 b[16]; struct iovec l3 = { b, sizeof b }, r3 = { (void *)(u64)ent[k], sizeof b }; if (ent[k] < 0x10000 || syscall(SYS_process_vm_readv, getpid(), &l3, 1, &r3, 1, 0) != (ssize_t)sizeof b) { fprintf(stderr, "  [%d] %#x\n", k, ent[k]); continue; }
                    fprintf(stderr, "  [%d] %#x:", k, ent[k]); for (int j = 0; j < 16; j++) fprintf(stderr, " %08x", b[j]); fprintf(stderr, "\n"); } }
        if (getenv("NT_EXCALL") && n32 <= 2) excall_dump();
        if (getenv("NT_EXCDUMP") && n32 <= 2) {   /* debug: hex+ascii around every 32-bit register that points at readable memory */
            static const int rg[] = { REG_RAX, REG_RBX, REG_RCX, REG_RDX, REG_RSI, REG_RDI, REG_RBP, REG_RSP }; static const char *rn[] = { "eax", "ebx", "ecx", "edx", "esi", "edi", "ebp", "esp" };
            for (int k = 0; k < 8; k++) { u32 v = (u32)r[rg[k]]; u64 base = (u64)(v & ~15u) - 0x80; u8 m[0x180];
                struct iovec li = { m, sizeof m }, ri = { (void *)base, sizeof m }; if (v < 0x10000 || syscall(SYS_process_vm_readv, getpid(), &li, 1, &ri, 1, 0) != (ssize_t)sizeof m) continue;
                fprintf(stderr, "[excdump] %s=%#x\n", rn[k], v);
                for (int o = 0; o < (int)sizeof m; o += 16) { char a[17]; for (int j = 0; j < 16; j++) a[j] = m[o + j] >= 32 && m[o + j] < 127 ? m[o + j] : '.'; a[16] = 0;
                    fprintf(stderr, "  %08llx: %08x %08x %08x %08x  %s\n", (unsigned long long)(base + o), *(u32 *)(m + o), *(u32 *)(m + o + 4), *(u32 *)(m + o + 8), *(u32 *)(m + o + 12), a); } } }
    }
    if (getenv("NT_SEHDBG")) { static void *rl; if (!rl) rl = find_export(ntdll_img, "RtlLookupFunctionEntry"); u64 ib = 0; void *fe = rl ? ((void *MS (*)(u64, u64 *, void *))rl)(rip, &ib, NULL) : NULL; fprintf(stderr, "[seh] RtlLookupFunctionEntry(%#llx) = %p imagebase=%#llx; stack limits %#llx..%#llx rsp=%#llx\n", (unsigned long long)rip, fe, (unsigned long long)ib, *(unsigned long long *)(teb + 0x10), *(unsigned long long *)(teb + 8), (unsigned long long)r[REG_RSP]); }

    if (getenv("NT_SEHDBG2")) { { FILE *mf = fopen("/proc/self/maps","r"); char ln[256]; unsigned long long fa = (unsigned long long)r[REG_RDI]; while (mf && fgets(ln, sizeof ln, mf)) { unsigned long long a, b; if (sscanf(ln, "%llx-%llx", &a, &b) == 2 && fa >= a - 0x2000000 && fa <= b + 0x2000000) fputs(ln, stderr); } if (mf) fclose(mf); } fprintf(stderr, "[seh2] rdi=%#llx rsi=%#llx rcx=%#llx rdx=%#llx r8=%#llx rax=%#llx\n", (unsigned long long)r[REG_RDI], (unsigned long long)r[REG_RSI], (unsigned long long)r[REG_RCX], (unsigned long long)r[REG_RDX], (unsigned long long)r[REG_R8], (unsigned long long)r[REG_RAX]);
        static void *rl, *vu; if (!rl) { rl = find_export(ntdll_img, "RtlLookupFunctionEntry"); vu = find_export(ntdll_img, "RtlVirtualUnwind"); }
        static u8 uctx[0x4f0] __attribute__((aligned(16))); memcpy(uctx, cx, 0x4d0);
        for (int step = 0; step < 6; step++) {
            u64 pc = *(u64 *)(uctx + 0xf8), ib = 0; void *fe = ((void *MS (*)(u64, u64 *, void *))rl)(pc, &ib, NULL);
            fprintf(stderr, "[seh2]  step %d: Rip=%#llx Rsp=%#llx fe=%p ib=%#llx\n", step, (unsigned long long)pc, (unsigned long long)*(u64 *)(uctx + 0x98), fe, (unsigned long long)ib);
            if (!fe) { *(u64 *)(uctx + 0xf8) = *(u64 *)*(u64 *)(uctx + 0x98); *(u64 *)(uctx + 0x98) += 8; continue; }
            void *hd = NULL; u64 est = 0;
            void *h = ((void *MS (*)(u32, u64, u64, void *, void *, void **, u64 *, void *))vu)(1, ib, pc, fe, uctx, &hd, &est, NULL);
            fprintf(stderr, "[seh2]    handler=%p handlerdata=%p establisher=%#llx -> Rip=%#llx\n", h, hd, (unsigned long long)est, (unsigned long long)*(u64 *)(uctx + 0xf8));
        }
    }
    if (getenv("NT_DUMPHT") && w32k_img_p && *w32k_img_p) { u8 *ht = *(u8 **)(*w32k_img_p + 0x27ad48); fprintf(stderr, "[ht] gHandleTable=%p handles=%p freelist=%p nb=%d alloc=%d\n", ht, ht ? *(void **)ht : 0, ht ? *(void **)(ht + 8) : 0, ht ? *(int *)(ht + 16) : -1, ht ? *(int *)(ht + 20) : -1); }
    if (getenv("NT_EXCAT") && off == strtoull(getenv("NT_EXCAT"), 0, 16)) {   /* debug: 64-bit stack qwords at one module offset */
        u64 *sp = (u64 *)r[REG_RSP]; fprintf(stderr, "[excat] %s+%#llx rsp=%p:", mn, (unsigned long long)off, (void *)sp);
        for (int k = 0; k < 48; k++) fprintf(stderr, "%s%016llx", k % 4 ? " " : "\n[excat] ", (unsigned long long)sp[k]); fputc('\n', stderr);
        u8 *cb = (u8 *)rip - 96; if (mem_readable(cb, 128)) { fprintf(stderr, "[excat] code rip-96:"); for (int k = 0; k < 128; k++) fprintf(stderr, " %02x", cb[k]); fputc('\n', stderr); }
        for (const char *md = getenv("NT_EXCATMEM"); md && *md; ) { char *e; u64 a = strtoull(md, &e, 0), n = 0x100; if (*e == ':') n = strtoull(e + 1, &e, 0);
            if (mem_readable((void *)a, n)) { fprintf(stderr, "[excatmem] %#llx:", (unsigned long long)a); for (u64 k = 0; k < n; k++) fprintf(stderr, " %02x", ((u8 *)a)[k]); fputc('\n', stderr); }
            md = *e == ',' ? e + 1 : 0; }
        for (const char *md = getenv("NT_EXCATPTR"); md && *md; ) { char *e; u64 a = strtoull(md, &e, 0); md = *e == ',' ? e + 1 : 0;
            if (!mem_readable((void *)a, 8)) continue; u64 v = *(u64 *)a, o = 0; const char *m2 = mod_for(v, &o); fprintf(stderr, "[excatptr] %#llx -> %#llx %s+%#llx\n", (unsigned long long)a, (unsigned long long)v, m2, (unsigned long long)o); } }
    /* a win32k fault that is not the known, survived UpdateLayeredWindow one has preceded the process dying: record what it was working on */
    static int nk; if (code == 0xc0000005 && !strcmp(mn, "win32k.sys") && off != 0x78450 && getenv("NT_PROCLOG") && ++nk <= 8) {
        fprintf(stderr, "[w32kfault] pid=%d tid=%ld win32k+%#llx rax=%#llx rbx=%#llx rcx=%#llx rdx=%#llx rsi=%#llx rdi=%#llx rbp=%#llx rsp=%#llx\n", (int)getpid(), (long)syscall(SYS_gettid), (unsigned long long)off,
                (unsigned long long)r[REG_RAX], (unsigned long long)r[REG_RBX], (unsigned long long)r[REG_RCX], (unsigned long long)r[REG_RDX], (unsigned long long)r[REG_RSI], (unsigned long long)r[REG_RDI], (unsigned long long)r[REG_RBP], (unsigned long long)r[REG_RSP]);
        u64 *q = (u64 *)r[REG_RSP]; for (int k = 0, n = 0; k < 1024 && n < 24 && mem_readable(q + k, 8); k++) { u64 o2; const char *m2 = q[k] >= 0x10000 ? mod_for(q[k], &o2) : "?"; if (strcmp(m2, "?")) { n++; fprintf(stderr, "[w32kfault]   sp+%#x %s+%#llx\n", k * 8, m2, (unsigned long long)o2); } }
        for (unsigned k = nt_cbring_n > 16 ? nt_cbring_n - 16 : 0; k < nt_cbring_n; k++) fprintf(stderr, "[w32kfault]   cb #%u api=%u depth=%u %s sp=%#lx\n", k, nt_cbring[k % 16].api, nt_cbring[k % 16].depth, nt_cbring[k % 16].ret ? "returned" : "entered", nt_cbring[k % 16].sp);
        const u8 *msg = (const u8 *)r[REG_RDI]; if (mem_readable(msg, 0x90)) { fprintf(stderr, "[w32kfault]   [rdi]:"); for (int k = 0; k < 18; k++) fprintf(stderr, "%s%016llx", k % 4 ? " " : "\n[w32kfault]     ", (unsigned long long)((u64 *)msg)[k]); fputc('\n', stderr); }
        const u8 *obj = (const u8 *)r[REG_RSI]; if (mem_readable(obj, 0x100)) { fprintf(stderr, "[w32kfault]   [rsi]:"); for (int k = 0; k < 32; k++) fprintf(stderr, "%s%016llx", k % 4 ? " " : "\n[w32kfault]     ", (unsigned long long)((u64 *)obj)[k]); fputc('\n', stderr); } }
    static int nexc; if (++nexc <= 6 || getenv("NT_EXCALLLOG")) fprintf(stderr, "[seh] dispatching exception %#x at %s+%#llx addr=%p to KiUserExceptionDispatcher tid=%ld\n", code, mn, (unsigned long long)off, si->si_addr, (long)syscall(SYS_gettid));
    if (getenv("NT_EXCSTKLIM") && teb) fprintf(stderr, "[seh]   tid %u rsp=%#llx teb sb=%#llx sl=%#llx ds=%#llx rcx=%#llx\n", *(u32 *)(teb + 0x48), (unsigned long long)r[REG_RSP], *(unsigned long long *)(teb + 8), *(unsigned long long *)(teb + 0x10), *(unsigned long long *)(teb + 0x1478), (unsigned long long)r[REG_RCX]);
    if (getenv("NT_EXCSTKLIM") && code == 0x80000004) { u8 *a = (u8 *)rip - 24, *b = (u8 *)r[REG_RCX] - 24; u64 *sp = (u64 *)r[REG_RSP];
        if (mem_readable(a, 48)) { fprintf(stderr, "[ss] rip-24:"); for (int k = 0; k < 48; k++) fprintf(stderr, " %02x", a[k]); fputc('\n', stderr); }
        if (mem_readable(b, 48)) { fprintf(stderr, "[ss] rcx-24:"); for (int k = 0; k < 48; k++) fprintf(stderr, " %02x", b[k]); fputc('\n', stderr); }
        fprintf(stderr, "[ss] stk:"); for (int k = -4; k < 8; k++) fprintf(stderr, " %llx", (unsigned long long)sp[k]); fputc('\n', stderr); }
    r[REG_RIP] = (greg_t)disp; r[REG_RSP] = (greg_t)fr; r[REG_RCX] = (greg_t)cx; r[REG_RDX] = (greg_t)er;
    if (ns_depth) r[REG_EFL] |= 0x100;
    sud_selector = BLOCK; return 1;
}

static int ntk_bp_trap(greg_t *r, int si_code);
/* NT_WATCHLE32=<err>: hardware write-watchpoint (perf_event sigtrap) on TEB32 LastErrorValue; reports the 32-bit
   eip/stack whenever the value written equals <err> (0 = any change). Diagnostic only. */
static u64 wle_teb; static u32 wle_want, wle_last; static int wle_n, wle_mp, wle_step; static u32 wle_eip, wle_esp, wle_ebp;
static const char *res32(u32 a, u32 *off) { u32 peb32 = *(u32 *)(wle_teb + 0x2000 + 0x30), ldr = *(u32 *)(u64)(peb32 + 0xc), head = ldr + 0xc; static char nm[40];
    for (u32 e = *(u32 *)(u64)head; e != head; e = *(u32 *)(u64)e) { u32 b = *(u32 *)(u64)(e + 0x18), s = *(u32 *)(u64)(e + 0x20);
        if (a >= b && a < b + s) { unsigned short l = *(unsigned short *)(u64)(e + 0x2c); u32 p = *(u32 *)(u64)(e + 0x30); int k; for (k = 0; k < l / 2 && k < 39; k++) nm[k] = (char)((unsigned short *)(u64)p)[k]; nm[k] = 0; *off = a - b; return nm; } }
    *off = a; return "?"; }
static void wle_arm(u64 teb) {
    if (wle_teb || !getenv("NT_WATCHLE32")) return; wle_teb = teb; wle_want = atoi(getenv("NT_WATCHLE32"));
    struct { u32 type, size; u64 config, period, sample_type, read_format, flags; u32 wakeup, bp_type; u64 bp_addr, bp_len, branch, regs_user; u32 stack_user; int clock; u64 regs_intr; u32 aux_wm; unsigned short max_stack, r0; u32 aux_ss, r1; u64 sig_data, config3; } a;
    memset(&a, 0, sizeof a); a.type = 5 /* PERF_TYPE_BREAKPOINT */; a.size = sizeof a; a.period = 1; a.bp_type = 2 /* W */; a.bp_addr = teb + 0x2034; a.bp_len = 4;
    a.flags = (1ULL << 5) /* exclude_kernel */ | (1ULL << 6) /* exclude_hv */ | (1ULL << 36) /* remove_on_exec */ | (1ULL << 37) /* sigtrap */;
    long fd = syscall(SYS_perf_event_open, &a, 0, -1, -1, 8 /* CLOEXEC */); fprintf(stderr, "[wle] watch %#llx fd=%ld errno=%d\n", (unsigned long long)(teb + 0x2034), fd, fd < 0 ? errno : 0);
    if (fd < 0) { wle_mp = 1; wle_last = *(u32 *)(teb + 0x2034); mprotect((void *)((teb + 0x2000) & ~0xfffULL), 0x1000, PROT_READ); fprintf(stderr, "[wle] fallback: write-protecting TEB32 page + single-step\n"); } }
void wle_arm_ext(u64 t) { wle_arm(t); }
/* NT_WATCH64=addr[:len]: hardware write-watchpoint on a 64-bit address, armed in the main thread before ntdll runs and inherited
   by every thread created afterwards; logs tid, rip (module+offset), new value and return-address candidates. Diagnostic only. */
static u64 w64_addr; static int w64_n;
static void w64_arm(void) {
    const char *e = getenv("NT_WATCH64"); if (!e || w64_addr) return; w64_addr = strtoull(e, 0, 16); u64 len = strchr(e, ':') ? strtoull(strchr(e, ':') + 1, 0, 16) : 8;
    struct { u32 type, size; u64 config, period, sample_type, read_format, flags; u32 wakeup, bp_type; u64 bp_addr, bp_len, branch, regs_user; u32 stack_user; int clock; u64 regs_intr; u32 aux_wm; unsigned short max_stack, r0; u32 aux_ss, r1; u64 sig_data, config3; } a;
    memset(&a, 0, sizeof a); a.type = 5; a.size = sizeof a; a.period = 1; a.bp_type = 2; a.bp_addr = w64_addr; a.bp_len = len;
    a.flags = (1ULL << 1) /* inherit */ | (1ULL << 5) | (1ULL << 6) | (1ULL << 36) | (1ULL << 37);
    long fd = syscall(SYS_perf_event_open, &a, 0, -1, -1, 8); fprintf(stderr, "[w64] watch %#llx len %llu fd=%ld errno=%d\n", (unsigned long long)w64_addr, (unsigned long long)len, fd, fd < 0 ? errno : 0); }
static int w64_trap(greg_t *r, siginfo_t *si) {
    if (!w64_addr || si->si_code != 6 /* TRAP_PERF */) return 0;
    if (++w64_n > (getenv("NT_WATCHN") ? atoi(getenv("NT_WATCHN")) : 40)) return 1;
    u64 o; const char *m = mod_for(r[REG_RIP], &o); u64 v = mem_readable((void *)w64_addr, 8) ? *(u64 *)w64_addr : 0;
    fprintf(stderr, "[w64] tid %ld write %#llx = %#llx at rip %#llx %s+%#llx\n", (long)syscall(SYS_gettid), (unsigned long long)w64_addr, (unsigned long long)v, (unsigned long long)r[REG_RIP], m, (unsigned long long)o);
    u64 sp = r[REG_RSP]; for (int i = 0, k = 0; i < 256 && k < 12 && mem_readable((void *)(sp + 8 * i), 8); i++) { u64 w = *(u64 *)(sp + 8 * i); const char *mm = mod_for(w, &o); if (*mm != '?') { fprintf(stderr, "  [rsp+%#x] %s+%#llx\n", 8 * i, mm, (unsigned long long)o); k++; } }
    return 1; }
static int wle_segv(greg_t *r, siginfo_t *si) {
    u64 pg = (wle_teb + 0x2000) & ~0xfffULL, a = (u64)si->si_addr;
    if (!wle_mp || a < pg || a >= pg + 0x1000) return 0;
    mprotect((void *)pg, 0x1000, PROT_READ | PROT_WRITE); r[REG_EFL] |= 0x100; wle_step = 1; wle_eip = (u32)r[REG_RIP]; wle_esp = (u32)r[REG_RSP]; wle_ebp = (u32)r[REG_RBP]; return 1; }
static int wle_trap(greg_t *r, siginfo_t *si) {
    u32 eip, esp, ebp, o;
    if (wle_mp && wle_step) { wle_step = 0; r[REG_EFL] &= ~0x100ULL; mprotect((void *)((wle_teb + 0x2000) & ~0xfffULL), 0x1000, PROT_READ); eip = wle_eip; esp = wle_esp; ebp = wle_ebp; }
    else if (wle_teb && !wle_mp && si->si_code == 6 /* TRAP_PERF */) { eip = (u32)r[REG_RIP]; esp = (u32)r[REG_RSP]; ebp = (u32)r[REG_RBP]; }
    else return 0;
    u32 v = *(u32 *)(wle_teb + 0x2034); if (v == wle_last) return 1; wle_last = v; if (wle_want && v != wle_want) return 1; if (++wle_n > (getenv("NT_WATCHN") ? atoi(getenv("NT_WATCHN")) : 40)) return 1; const char *m = res32(eip, &o);
    fprintf(stderr, "[wle] lasterr=%u eip=%#x %s+%#x esp=%#x ebp=%#x\n", v, eip, m, o, esp, ebp);
    if (esp > 0x10000 && esp < 0x80000000u) for (int i = 0; i < 48; i++) { u32 w = *(u32 *)(u64)(esp + 4 * i); m = res32(w, &o); if (getenv("NT_WATCHRAW") && !(w >= 0x10000 && (*m != '?' || mem_readable((void *)(u64)w, 4)))) fprintf(stderr, "  [esp+%#x] %#x raw\n", 4 * i, w); if (w >= 0x10000 && (*m != '?' || mem_readable((void *)(u64)w, 4))) { const unsigned char *q = (const unsigned char *)(u64)w; int k = 0; if (mem_readable((void *)q, 48)) while (k < 40 && q[k] >= 0x20 && q[k] < 0x7f) k++;
          if (k >= 4 && q[k] == 0) fprintf(stderr, "  [esp+%#x] %#x %s+%#x \"%.*s\"\n", 4 * i, w, m, o, k, q); else fprintf(stderr, "  [esp+%#x] %#x %s+%#x\n", 4 * i, w, m, o); } }
    for (int f = 0; f < 16 && ebp > 0x10000 && ebp < 0x80000000u && mem_readable((void *)(u64)ebp, 8); f++) { u32 ra = *(u32 *)(u64)(ebp + 4); m = res32(ra, &o); fprintf(stderr, "  [bt %d] %#x %s+%#x\n", f, ra, m, o); u32 nx = *(u32 *)(u64)ebp; if (nx <= ebp) break; ebp = nx; }
    return 1; }
/* WoW64: rewrite PE forwarders in the 32-bit kernel32 export table (kernelbase.X / ntdll.X) into direct RVAs once the
   targets are loaded. Real kernel32 exports these as code stubs; hand-rolled export walkers (Wow.exe's MSLU/CRT resolver)
   treat an RVA inside the export directory as "not found" and SetLastError(127). RVAs may wrap mod 2^32 -- 32-bit
   base+rva arithmetic lands on the target. NT_NOFWDPATCH=1 disables. */
static u32 pe32_exp(u32 base, u32 *dirva, u32 *dsz) { u32 nt = base + *(u32 *)(u64)(base + 0x3c); *dirva = *(u32 *)(u64)(nt + 0x78); *dsz = *(u32 *)(u64)(nt + 0x7c); return *dirva ? base + *dirva : 0; }
static u32 pe32_find(u32 base, const char *nm) { u32 dv, ds, ed = pe32_exp(base, &dv, &ds); if (!ed) return 0;
    u32 nn = *(u32 *)(u64)(ed + 0x18), af = base + *(u32 *)(u64)(ed + 0x1c), an = base + *(u32 *)(u64)(ed + 0x20), ao = base + *(u32 *)(u64)(ed + 0x24);
    for (u32 i = 0; i < nn; i++) if (!strcmp((const char *)(u64)(base + *(u32 *)(u64)(an + 4 * i)), nm)) { u32 r = *(u32 *)(u64)(af + 4 * *(unsigned short *)(u64)(ao + 2 * i)); return (r >= dv && r < dv + ds) ? 0 : base + r; }
    return 0; }
static u32 ldr32_base(u64 teb, const char *nm) { u32 peb32 = *(u32 *)(teb + 0x2030); if (!peb32) return 0; u32 ldr = *(u32 *)(u64)(peb32 + 0xc); if (!ldr) return 0; u32 head = ldr + 0xc;
    for (u32 e = *(u32 *)(u64)head; e && e != head; e = *(u32 *)(u64)e) { unsigned short l = *(unsigned short *)(u64)(e + 0x2c); u32 p = *(u32 *)(u64)(e + 0x30); int k = 0;
        if (!p || l / 2 != (int)strlen(nm)) continue; for (; k < l / 2; k++) { int c = ((unsigned short *)(u64)p)[k]; if (tolower(c) != tolower((unsigned char)nm[k])) break; } if (k == l / 2) return *(u32 *)(u64)(e + 0x18); }
    return 0; }
static void k32_fwdpatch(u64 teb) {
    static int done = -1; if (done < 0) done = getenv("NT_NOFWDPATCH") != NULL; if (done) return;
    u32 k32 = ldr32_base(teb, "kernel32.dll"), kb = ldr32_base(teb, "kernelbase.dll"), nd = ldr32_base(teb, "ntdll.dll"); if (!k32 || !kb || !nd) return; done = 1;
    u32 dv, ds, ed = pe32_exp(k32, &dv, &ds); if (!ed) return; u32 nf = *(u32 *)(u64)(ed + 0x14), af = k32 + *(u32 *)(u64)(ed + 0x1c); int n = 0, miss = 0;
    u64 pg = af & ~0xfffULL, pe = (af + 4 * nf + 0xfff) & ~0xfffULL; if (mprotect((void *)pg, pe - pg, PROT_READ | PROT_WRITE)) return;
    for (u32 i = 0; i < nf; i++) { u32 r = *(u32 *)(u64)(af + 4 * i); if (r < dv || r >= dv + ds) continue; const char *f = (const char *)(u64)(k32 + r), *dot = strchr(f, '.'); if (!dot || dot[1] == '#') continue;
        u32 tb = !strncasecmp(f, "kernelbase.", 11) ? kb : !strncasecmp(f, "ntdll.", 6) ? nd : 0; u32 t = tb ? pe32_find(tb, dot + 1) : 0;
        if (t) { *(u32 *)(u64)(af + 4 * i) = t - k32; n++; } else miss++; }
    mprotect((void *)pg, pe - pg, PROT_READ); if (!getenv("NT_QUIET") || getenv("NT_FWDLOG")) fprintf(stderr, "[wow64] kernel32 forwarders patched to direct RVAs: %d (unresolved %d)\n", n, miss); }
void k32_fwdpatch_ext(u64 t) { k32_fwdpatch(t); }
/* NT_WATCHRD=addr:len -- diagnostic: PROT_NONE a range, log every access to it made from Wow.exe/the main exe (fault, single-step, reprotect) */
static u64 wrd_lo, wrd_hi, wrd2_lo, wrd2_hi; static int wrd_on = -1, wrd_step, wrd_n;
static void wrd_arm(u64 teb) {
    if (wrd_on == 0 || wrd_lo) return; const char *e = getenv("NT_WATCHRD"); if (!e) { wrd_on = 0; return; } wrd_on = 1;
    u64 a = strtoull(e, 0, 16), l = strtoull(strchr(e, ':') ? strchr(e, ':') + 1 : "1000", 0, 16);
    if (!mem_readable((void *)a, 4)) return; if (!wle_teb) wle_teb = teb;
    wrd_lo = a & ~0xfffULL; wrd_hi = (a + l + 0xfff) & ~0xfffULL; mprotect((void *)wrd_lo, wrd_hi - wrd_lo, PROT_NONE);
    fprintf(stderr, "[wrd] watching %#llx..%#llx\n", (unsigned long long)wrd_lo, (unsigned long long)wrd_hi); }
void wrd_arm_ext(u64 t) { wrd_arm(t); }
static int wrd_segv(greg_t *r, siginfo_t *si) {
    u64 a = (u64)si->si_addr; int in2 = wrd2_lo && a >= wrd2_lo && a < wrd2_hi; if (!wrd_lo || ((a < wrd_lo || a >= wrd_hi) && !in2)) return 0;
    mprotect((void *)wrd_lo, wrd_hi - wrd_lo, PROT_READ); if (wrd2_lo) mprotect((void *)wrd2_lo, wrd2_hi - wrd2_lo, PROT_READ); r[REG_EFL] |= 0x100; wrd_step = 1;
    u32 o, eip = (u32)r[REG_RIP]; const char *m = res32(eip, &o);
    if ((getenv("NT_WATCHALL") || (r[REG_RIP] < 0x100000000ULL && strcmp(m, "ntdll.dll") && strcmp(m, "kernel32.dll") && strcmp(m, "kernelbase.dll"))) && wrd_n < (getenv("NT_WATCHN") ? atoi(getenv("NT_WATCHN")) : 400)) {
        wrd_n++; if (!wrd2_lo && getenv("NT_WATCHRD2")) { const char *e = getenv("NT_WATCHRD2"); u64 a2 = strtoull(e, 0, 16), l2 = strtoull(strchr(e, ':') ? strchr(e, ':') + 1 : "1000", 0, 16);
            wrd2_lo = a2 & ~0xfffULL; wrd2_hi = (a2 + l2 + 0xfff) & ~0xfffULL; fprintf(stderr, "[wrd] arming second range %#llx..%#llx\n", (unsigned long long)wrd2_lo, (unsigned long long)wrd2_hi); }
        const unsigned char *q = (const unsigned char *)a; int b = 0, k = 0; while (b < 64 && a - b - 1 >= wrd_lo && q[-b - 1] >= 0x20 && q[-b - 1] < 0x7f) b++; while (k < 64 && q[k] >= 0x20 && q[k] < 0x7f) k++;
        fprintf(stderr, "[wrd] read %#llx by %s+%#x", (unsigned long long)a, m, o); if (b + k >= 3) fprintf(stderr, " \"%.*s\"", b + k, (const char *)q - b); fprintf(stderr, "\n"); }
    return 1; }
static int wrd_trap(greg_t *r) { if (!wrd_step) return 0; wrd_step = 0; r[REG_EFL] &= ~0x100ULL; mprotect((void *)wrd_lo, wrd_hi - wrd_lo, PROT_NONE); if (wrd2_lo) mprotect((void *)wrd2_lo, wrd2_hi - wrd2_lo, PROT_NONE); return 1; }
/* debug: scan readable memory below 4GB for a hex byte pattern (NT_MEMSCAN), print the hits with context */
static void memscan_dump(const char *hex)
{
    u8 pat[64]; int pl = 0; for (; hex[0] && hex[1] && pl < 64; hex += 2) { unsigned v; sscanf(hex, "%2x", &v); pat[pl++] = (u8)v; }
    FILE *mf = fopen("/proc/self/maps", "r"); char ml[400]; int hits = 0;
    while (mf && fgets(ml, sizeof ml, mf)) { u64 st, en; char pr[8]; if (sscanf(ml, "%lx-%lx %7s", &st, &en, pr) != 3 || pr[0] != 'r' || st >= 0x100000000ull) continue; if (en > 0x100000000ull) en = 0x100000000ull;
        for (u8 *p = (u8 *)st; p + pl <= (u8 *)en && hits < 20; ) { u8 *q = memmem(p, (u8 *)en - p, pat, pl); if (!q) break; hits++; fprintf(stderr, "[memscan] hit %p map %.60s", q, ml); u8 *c0 = q - 32 >= (u8 *)st ? q - 32 : q; for (u8 *c = c0; c < q + 64 && c < (u8 *)en; c++) fprintf(stderr, "%s%02x", c == q ? "|" : "", *c); fprintf(stderr, "\n"); p = q + 1; } }
    if (mf) fclose(mf); fprintf(stderr, "[memscan] %d hits\n", hits);
}
/* NT_BP32=addr[,addr...] (hex, absolute 32-bit VAs, e.g. in the WoW64 main exe): int3 tracer; each hit logs the 32-bit registers
   plus 8 dwords at ebx/esi/esp, then single-steps the original byte and re-arms. NT_BP32N caps hits (default 200). Diagnostic only. */
static u32 b32_a[16]; static u8 b32_o[16]; static int b32_n, b32_on = -1, b32_hits; static __thread u32 b32_pend;
static void b32_arm(void) {
    if (b32_on >= 0) return; const char *e = getenv("NT_BP32"); if (!e) { b32_on = 0; return; }
    const char *im = getenv("NT_BP32IMG");   /* only arm in processes whose cmdline contains this (other exes share the VAs) */
    if (im) { char b[2048]; int fd = open("/proc/self/cmdline", O_RDONLY | O_CLOEXEC); ssize_t n = fd >= 0 ? read(fd, b, sizeof b - 1) : 0; if (fd >= 0) close(fd); if (n < 0) n = 0;
        for (ssize_t i = 0; i < n; i++) if (!b[i]) b[i] = ' '; b[n] = 0; if (!strstr(b, im)) { b32_on = 0; return; } }
    if (!mem_readable((void *)(u64)(u32)strtoul(e, NULL, 16), 1)) return;   /* image not mapped yet: retry on a later syscall */
    b32_on = 1;
    for (const char *p = e; *p && b32_n < 16; ) { u32 a = (u32)strtoul(p, (char **)&p, 16); if (*p == ',') p++;
        if (!a || !mem_readable((void *)(u64)a, 1) || mprotect((void *)(u64)(a & ~0xfffu), 0x1000, PROT_READ | PROT_WRITE | PROT_EXEC)) { fprintf(stderr, "[bp32] cannot arm %#x\n", a); continue; }
        b32_a[b32_n] = a; b32_o[b32_n] = *(u8 *)(u64)a; *(u8 *)(u64)a = 0xCC; b32_n++; fprintf(stderr, "[bp32] armed %#x\n", a); } }
void b32_arm_ext(void) { b32_arm(); }
void b32_mapped_ext(u64 base, u64 size) { if (b32_n && b32_a[0] >= base && b32_a[0] < base + size) { b32_n = 0; b32_on = -1; } }   /* an image (re)mapped over the armed VAs: re-arm on the next syscall */
static void b32_dump(const char *nm, u32 p) { if (p < 0x10000 || !mem_readable((void *)(u64)p, 32)) return; fprintf(stderr, "  [%s]", nm); for (int i = 0; i < 8; i++) fprintf(stderr, " %08x", ((u32 *)(u64)p)[i]); fprintf(stderr, "\n"); }
static int b32_trap(greg_t *r, int si_code) {
    if (b32_pend && si_code == 2 /* TRAP_TRACE */) { *(u8 *)(u64)b32_pend = 0xCC; b32_pend = 0; r[REG_EFL] &= ~0x100ULL; return 1; }
    if (!b32_n || (u64)r[REG_RIP] >= 0x100000000ULL) return 0; u32 pc = (u32)r[REG_RIP] - 1;
    for (int i = 0; i < b32_n; i++) if (b32_a[i] == pc) {
        if (b32_hits++ < (getenv("NT_BP32N") ? atoi(getenv("NT_BP32N")) : 200)) {
            fprintf(stderr, "[bp32] pid=%d tid=%ld %#x eax=%#x ebx=%#x ecx=%#x edx=%#x esi=%#x edi=%#x ebp=%#x esp=%#x\n", getpid(), (long)syscall(SYS_gettid), pc, (u32)r[REG_RAX], (u32)r[REG_RBX], (u32)r[REG_RCX], (u32)r[REG_RDX], (u32)r[REG_RSI], (u32)r[REG_RDI], (u32)r[REG_RBP], (u32)r[REG_RSP]);
            b32_dump("ebx", (u32)r[REG_RBX]); b32_dump("esi", (u32)r[REG_RSI]); b32_dump("esp", (u32)r[REG_RSP]); }
        *(u8 *)(u64)pc = b32_o[i]; r[REG_RIP] = pc; r[REG_EFL] |= 0x100ULL; b32_pend = pc; return 1; }
    return 0; }
static void sigsegv_handler_inner(int sig, siginfo_t *si, void *ctx);
/* While win32k cleans up after a dead process it still reads and writes that process's user memory
 * (GDI attribute pools, CLIENTINFO), which is not mapped here: back it with zero pages for the duration. */
static __thread int ntk_reaping;
static void *ntk_reap_pages[512];
static int ntk_reap_npages;
static int ntk_reap_fault(u64 a)
{
    if (!ntk_reaping || a < 0x10000 || a >= 0x7ff000000000ull || ntk_reap_npages >= 512) return 0;
    void *p = (void *)(a & ~0xfffull);
    if (mmap(p, 0x1000, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED_NOREPLACE, -1, 0) != p) return 0;
    ntk_reap_pages[ntk_reap_npages++] = p; return 1;
}
#ifdef NT_VKD
static int vkd_faulting(u64 rip); static __attribute__((noreturn)) void vkd_crash(int sig, siginfo_t *si, u64 rip);
#endif
/* guest faults reaching NT exception delivery, counted per rip (was one "<SEGV>" line each: millions in a WoW session). A line for the first faults
   at each rip and when its count doubles; the SIGUSR2 dump lists the table. */
static struct { u64 rip; u32 n; u32 sig; } segv_tab[256]; static u64 segv_total;
static void segv_count(int sig, u64 rip, u64 addr, int code)
{
    u64 t = __atomic_add_fetch(&segv_total, 1, __ATOMIC_RELAXED); u32 c = 0; int i;
    for (i = 0; i < 256; i++) { u64 e = __atomic_load_n(&segv_tab[i].rip, __ATOMIC_ACQUIRE);
        if (e == rip) { c = __atomic_add_fetch(&segv_tab[i].n, 1, __ATOMIC_RELAXED); break; }
        if (!e) { u64 z = 0; if (__atomic_compare_exchange_n(&segv_tab[i].rip, &z, rip, 0, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) { segv_tab[i].sig = sig; c = __atomic_add_fetch(&segv_tab[i].n, 1, __ATOMIC_RELAXED); break; }
                  if (z == rip) { c = __atomic_add_fetch(&segv_tab[i].n, 1, __ATOMIC_RELAXED); break; } } }
    if (c > 2 && (c & (c - 1))) return;
    if (!c && t > 2 && (t & (t - 1))) return;   /* table full: thin out by the total instead (x0 = untracked rip) */
    u64 o; const char *m = mod_for(rip, &o); char b[200];
    int n = snprintf(b, sizeof b, "[segv] #%llu sig=%d rip=%s+%#llx addr=%#llx code=%d (x%u at this rip)\n", (unsigned long long)t, sig, m, (unsigned long long)o, (unsigned long long)addr, code, c); write(2, b, n);
}
static void segv_dump(void)
{
    char b[200]; int n = snprintf(b, sizeof b, "[DUMP] guest faults: %llu\n", (unsigned long long)segv_total); write(2, b, n);
    for (int i = 0; i < 256 && segv_tab[i].rip; i++) if (segv_tab[i].n > 16) { u64 o; const char *m = mod_for(segv_tab[i].rip, &o);
        n = snprintf(b, sizeof b, "[DUMP]   x%u sig=%u %s+%#llx\n", segv_tab[i].n, segv_tab[i].sig, m, (unsigned long long)o); write(2, b, n); }
}
static void sigsegv_handler(int sig, siginfo_t *si, void *ctx)
{
#ifdef NT_VKD
    if (sig != SIGTRAP && vkd_faulting((u64)((ucontext_t *)ctx)->uc_mcontext.gregs[REG_RIP])) vkd_crash(sig, si, (u64)((ucontext_t *)ctx)->uc_mcontext.gregs[REG_RIP]);
#endif
    WS_SCOPE(WS_FAULT, ((ucontext_t *)ctx)->uc_mcontext.gregs[REG_RSP], 0);
    sud_selector = ALLOW; int uk = ut_k_enter(((ucontext_t *)ctx)->uc_mcontext.gregs); int took = nt_baton_enter(); char sel;
    sigsegv_handler_inner(sig, si, ctx);
    sel = sud_selector; sud_selector = ALLOW; nt_baton_leave(took); ut_k_leave(uk); sud_selector = sel;
}
static void sigsegv_handler_inner(int sig, siginfo_t *si, void *ctx)
{
    sud_selector = ALLOW;
    /* a single-stepped jmp from a direct-call stub (nt_direct) lands in host text: step on into the stub's own syscall instead */
    if (sig == SIGTRAP && nt_direct_fb && (u64)((ucontext_t *)ctx)->uc_mcontext.gregs[REG_RIP] == (u64)nt_direct) { ((ucontext_t *)ctx)->uc_mcontext.gregs[REG_RIP] = (greg_t)((u32)((ucontext_t *)ctx)->uc_mcontext.gregs[REG_RAX] == nt_direct_rdid ? nt_direct_fb_rd : nt_direct_fb); sud_selector = BLOCK; return; }
    if (sig == SIGTRAP && hw_hit(((ucontext_t *)ctx)->uc_mcontext.gregs, si)) { sud_selector = BLOCK; return; }
    if (sig == SIGTRAP && si->si_code == TRAP_TRACE && ns_depth) { ns_step(((ucontext_t *)ctx)->uc_mcontext.gregs); sud_selector = BLOCK; return; }
    if (sig == SIGTRAP && b32_trap(((ucontext_t *)ctx)->uc_mcontext.gregs, si->si_code)) { sud_selector = BLOCK; return; }
    if (sig == SIGTRAP && wrd_trap(((ucontext_t *)ctx)->uc_mcontext.gregs)) { sud_selector = BLOCK; return; }
    if (sig == SIGSEGV && ntk_reap_fault((u64)si->si_addr)) { sud_selector = BLOCK; return; }
    if (sig == SIGSEGV && wrd_segv(((ucontext_t *)ctx)->uc_mcontext.gregs, si)) { sud_selector = BLOCK; return; }
    if (sig == SIGTRAP && wle_trap(((ucontext_t *)ctx)->uc_mcontext.gregs, si)) { sud_selector = BLOCK; return; }
    if (sig == SIGTRAP && w64_trap(((ucontext_t *)ctx)->uc_mcontext.gregs, si)) { sud_selector = BLOCK; return; }
    if (sig == SIGSEGV && wle_segv(((ucontext_t *)ctx)->uc_mcontext.gregs, si)) { sud_selector = BLOCK; return; }
    if (sig == SIGSEGV && nstkz && stkz_hit((u64)si->si_addr) == 1) {   /* stack overflow zone: STATUS_STACK_OVERFLOW to guest code, a plain retry for host code */
        ucontext_t *uz = ctx; static int nso; u64 oz; const char *mz = mod_for(uz->uc_mcontext.gregs[REG_RIP], &oz);
        if (++nso <= 5) fprintf(stderr, "[seh] stack overflow at %s+%#llx addr=%p rsp=%#llx -> STATUS_STACK_OVERFLOW\n", mz, (unsigned long long)oz, si->si_addr, (unsigned long long)uz->uc_mcontext.gregs[REG_RSP]);
        if (nso == 1 && getenv("NT_STKOVFDUMP")) {   /* recursion or a too-small stack? the most frequent code addresses on the overflowed stack, and the outermost frames */
            u64 *s = (u64 *)(uz->uc_mcontext.gregs[REG_RSP] & ~7ull), *e = s; while ((u8 *)e - (u8 *)s < (8 << 20) && mem_readable((u8 *)e, 0x1000 - ((u64)e & 0xfff))) e = (u64 *)(((u64)e | 0xfff) + 1);
            static u64 hv[64]; static int hc[64]; int nh = 0; u64 outer[24]; int no = 0;
            for (u64 *q = s; q < e; q++) { u64 o2; if (*q < 0x10000 || !mod_for(*q, &o2) || !strcmp(mod_for(*q, &o2), "?")) continue; int k; for (k = 0; k < nh && hv[k] != *q; k++) ; if (k < nh) hc[k]++; else if (nh < 64) { hv[nh] = *q; hc[nh++] = 1; } }
            for (u64 *q = e - 1; q >= s && no < 24; q--) { u64 o2; const char *m2 = *q >= 0x10000 ? mod_for(*q, &o2) : NULL; if (m2 && strcmp(m2, "?")) outer[no++] = *q; }
            fprintf(stderr, "[stkovf] stack %p..%p (%#llx bytes)\n", (void *)s, (void *)e, (unsigned long long)((u8 *)e - (u8 *)s));
            for (int round = 0; round < 12; round++) { int bi = -1; for (int k = 0; k < nh; k++) if (hc[k] > 0 && (bi < 0 || hc[k] > hc[bi])) bi = k; if (bi < 0) break; u64 o2; const char *m2 = mod_for(hv[bi], &o2);
                { const u8 *bp = (const u8 *)hv[bi]; fprintf(stderr, "[stkovf]   x%d %s+%#llx  [%02x %02x %02x %02x]\n", hc[bi], m2, (unsigned long long)o2, bp[0], bp[1], bp[2], bp[3]); } hc[bi] = -hc[bi]; }
            for (int k = 0; k < 96; k++) { u64 v = s[k], o2; const char *m2 = v >= 0x10000 ? mod_for(v, &o2) : NULL; fprintf(stderr, "[stkovf]   sp+%#x %#llx %s\n", k * 8, (unsigned long long)v, m2 && strcmp(m2, "?") ? m2 : ""); }
            for (int k = 0; k < no; k++) { u64 o2; const char *m2 = mod_for(outer[k], &o2); fprintf(stderr, "[stkovf]   outer[%d] %s+%#llx\n", k, m2, (unsigned long long)o2); } }
        exc_code_override = 0xC00000FD; int ok = deliver_nt_exception(uz, sig, si); exc_code_override = 0;
        if (ok) return; sud_selector = BLOCK; return; }
    ucontext_t *uc = ctx; greg_t *r = uc->uc_mcontext.gregs;
    u64 rip = r[REG_RIP];
    segv_count(sig, rip, (u64)si->si_addr, si->si_code);
    if (getenv("NT_EXC32ALL")) { u64 os; const char *ms = mod_for(rip, &os); fprintf(stderr, "[segvat] sig=%d code=%d addr=%p rip=%#llx %s+%#llx cs=%#llx rsp=%#llx\n", sig, si->si_code, si->si_addr, (unsigned long long)rip, ms, (unsigned long long)os, (unsigned long long)(r[REG_CSGSFS] & 0xffff), (unsigned long long)r[REG_RSP]);
      if ((r[REG_CSGSFS] & 0xffff) == 0x23 && mem_readable((void *)(r[REG_RSP] & 0xffffffffULL), 0x2000)) { u32 *s32 = (u32 *)(r[REG_RSP] & 0xffffffffULL);
        for (int i = 0; i < 2048; i++) { u64 o2; const char *m2 = s32[i] >= 0x10000 ? mod_for(s32[i], &o2) : "?"; if (strcmp(m2, "?")) fprintf(stderr, "[segvat]   [%#llx] %#x %s+%#llx\n", (unsigned long long)(u64)&s32[i], s32[i], m2, (unsigned long long)o2); } } }
    /* readability probe: /dev/null's write never touches the buffer, so it reported rip=0 as readable and the
       decode below faulted inside this handler; process_vm_readv on ourselves really reads */
    int rip_ok = mem_readable((void *)rip, 2);
    /* an instruction can straddle into an unreadable page (Wow.exe faults fetching at exe+0x838ffe, next page not mapped readable):
       every decode below must only touch bytes it has probed */
    int rip_ok4 = rip_ok && mem_readable((void *)rip, 4), rip_ok16 = rip_ok4 && mem_readable((void *)rip, 16);
    if (sig == SIGTRAP && ntk_bp_trap(r, si->si_code)) { sud_selector = BLOCK; return; }
    /* a guest int3 / single step is an exception like any other: Wow_loader's protection layer executes int3 and expects its own handler to
       fix the context (ignoring it ran on into garbage: AV at the next instruction). ntdll's DbgBreakPoint (LiberNT ASSERTs) stays ignored,
       as does everything with NT_INT3IGNORE=1. */
    if (sig == SIGTRAP && (si->si_code == SI_KERNEL || si->si_code == TRAP_TRACE) && !getenv("NT_INT3IGNORE")) { u64 o3; const char *m3 = mod_for(rip, &o3);
        if (strcmp(m3, "ntdll.dll") && strcmp(m3, "ntdll32.dll") && deliver_nt_exception(uc, sig, si)) return; }
    if (sig == SIGTRAP) { static int ntrap; if (++ntrap <= 5) fprintf(stderr, "[ntk] int3 breakpoint trap ignored at %#llx\n", (unsigned long long)rip); sud_selector = BLOCK; return; }
    if (sig == SIGSEGV && rip_ok4) {
        u8 *ib = (u8 *)rip; int o = 0, rex = 0; if ((ib[0] & 0xf0) == 0x40) { rex = ib[0]; o = 1; }
        if (ib[o] == 0x0f && (ib[o + 1] == 0x20 || ib[o + 1] == 0x22) && (ib[o + 2] & 0xc0) == 0xc0) {
            static const int regmap[16] = { REG_RAX, REG_RCX, REG_RDX, REG_RBX, REG_RSP, REG_RBP, REG_RSI, REG_RDI, REG_R8, REG_R9, REG_R10, REG_R11, REG_R12, REG_R13, REG_R14, REG_R15 };
            int rm = (ib[o + 2] & 7) | ((rex & 1) << 3);
            if (ib[o + 1] == 0x20) r[regmap[rm]] = 0;
            r[REG_RIP] = rip + o + 3; sud_selector = BLOCK; return;
        }
    }
    if (sig == SIGSEGV && rip_ok4 && (u64)si->si_addr < 0x10000 && (si->si_code == 1 || si->si_code == 128)) { u8 *ib = (u8 *)rip; for (int k = 0; k < 4; k++) if (ib[k] == 0x65) { sud_selector = BLOCK; return; } }
    /* int 0x2c: Windows raises STATUS_ASSERTION_FAILURE with Rip on the int (KiRaiseAssertion). Wow_loader's protection uses it as an
       anti-debug probe (a debugger swallows the trap, so "no exception" means "debugged"), so the game's own code gets the real
       exception; LiberNT's NT_ASSERTs in the system DLLs and drivers keep being stepped over. */
    if (sig == SIGSEGV && rip_ok && *(u16 *)rip == 0x2ccd) { static int n2c; u64 o2; const char *m2 = mod_for(rip, &o2); int app = mod_is_app(rip);
        if (++n2c <= 5) fprintf(stderr, "[ntk] kernel assertion trap (int 0x2c) at %#llx (%s+%#llx)%s\n", (unsigned long long)rip, m2, (unsigned long long)o2, app ? " -> STATUS_ASSERTION_FAILURE" : "");
        if (app) { exc_code_override = 0xC0000420; int ok = deliver_nt_exception(uc, sig, si); exc_code_override = 0; if (ok) return; }
        r[REG_RIP] = rip + 2; sud_selector = BLOCK; return; }
    if (sig == SIGSEGV && rip_ok && *(u16 *)rip == 0x2dcd) {
        u32 svc = (u32)r[REG_RAX];
        u32 dl = (u32)r[REG_RDX]; char *dp = (char *)r[REG_RCX];
        if ((svc == 1 || svc == 2) && dl < 4096 && mem_readable(dp, dl)) { fprintf(stderr, "[dbg] %.*s", (int)dl, dp); fflush(stderr);
            if (getenv("NT_DBGSTACK") && memmem(dp, dl, getenv("NT_DBGSTACK"), strlen(getenv("NT_DBGSTACK")))) { u64 *sp2 = (u64 *)r[REG_RSP]; fprintf(stderr, "[dbgstack] tid=%ld\n", (long)syscall(SYS_gettid));
                for (int k = 0; k < 600 && mem_readable(sp2 + k, 8); k++) { u64 o2; const char *m2 = sp2[k] >= 0x10000 ? mod_for(sp2[k], &o2) : NULL; if (m2 && strcmp(m2, "?")) fprintf(stderr, "  [%d] %s+%#llx\n", k, m2, (unsigned long long)o2); } }
            const char *ms = getenv("NT_MEMSCAN"), *ma = getenv("NT_MEMSCAN_AT"); if (ms && ma && memmem(dp, dl, ma, strlen(ma))) memscan_dump(ms); }
        else { fprintf(stderr, "[dbg-svc %u len=%u ptr=%p]\n", svc, dl, dp); }
        r[REG_RAX] = 0; r[REG_RIP] = rip + 3; sud_selector = BLOCK; return;
    }
    const char *mod = "?"; u64 off = rip;
    if ((sig == SIGSEGV || sig == SIGBUS || sig == SIGFPE || sig == SIGILL) && deliver_nt_exception(uc, sig, si)) return;
    mod = mod_for(rip, &off);
    fprintf(stderr, "[SEGV pid=%d child=%d] sig=%d addr=%p rip=%#llx (%s+%#llx) rsp=%#llx rax=%#llx rcx=%#llx rdx=%#llx\n", (int)getpid(), child_mode, sig, si->si_addr, (unsigned long long)rip, mod, (unsigned long long)off, (unsigned long long)r[REG_RSP], (unsigned long long)r[REG_RAX], (unsigned long long)r[REG_RCX], (unsigned long long)r[REG_RDX]);
    { u64 gt; __asm__ volatile("movq %%gs:0x48, %0" : "=r"(gt)); fprintf(stderr, "   thread linux_tid=%ld nt_tid=%u main_tid=%d\n", (long)syscall(SYS_gettid), (u32)gt, (int)getpid());
      FILE *mf = fopen("/proc/self/maps", "r"); char ml[400]; u64 sp = (u64)r[REG_RSP]; while (mf && fgets(ml, sizeof ml, mf)) { u64 st, en; if (sscanf(ml, "%lx-%lx", &st, &en) == 2 && sp >= st && sp < en) fprintf(stderr, "   STACKMAP %s", ml); else if (sscanf(ml, "%lx-%lx", &st, &en) == 2 && ((u64)rip >= st && (u64)rip < en)) fprintf(stderr, "   RIPMAP %s", ml); } if (mf) fclose(mf); }
    if (sig == SIGBUS) { FILE *mf = fopen("/proc/self/maps", "r"); char ml[400]; u64 fa = (u64)si->si_addr; u64 hb = (u64)r[REG_RBX]; while (mf && fgets(ml, sizeof ml, mf)) { u64 st, en; if (sscanf(ml, "%lx-%lx", &st, &en) == 2 && ((fa + 0x20000 >= st && fa <= en + 0x20000) || (hb >= st && hb < en))) fprintf(stderr, "   MAP %s", ml); } if (mf) fclose(mf); fprintf(stderr, "   si_code=%d\n", si->si_code); }
    if (rip_ok16) { u8 *ib = (u8 *)rip; fprintf(stderr, "   code@rip:"); for (int k = 0; k < 16; k++) fprintf(stderr, " %02x", ib[k]); fprintf(stderr, "\n   regs: rbx=%#llx rsi=%#llx rdi=%#llx rbp=%#llx r8=%#llx r9=%#llx\n", (unsigned long long)r[REG_RBX], (unsigned long long)r[REG_RSI], (unsigned long long)r[REG_RDI], (unsigned long long)r[REG_RBP], (unsigned long long)r[REG_R8], (unsigned long long)r[REG_R9]); }
    u64 *sp = (u64 *)r[REG_RSP]; if (getenv("NT_SEGVSCAN") && getenv("NT_SEGVSCAN")[0] == 'd' && teb) { /* downward from StackBase: first occurrence of each module pointer */
        static u64 seen[600]; int ns = 0; u64 *top = (u64 *)*(u64 *)(teb + 8), *bot = (u64 *)(((u64)sp + 0xfff) & ~0xfffull);
        for (u64 *q = top - 1; q >= bot && ns < 600; q--) { if (!mem_readable(q, 8)) { fprintf(stderr, "  [scand] unreadable at %p\n", (void *)q); q = (u64 *)(((u64)q & ~0xfffull)) ; continue; } u64 v = *q, o2 = 0; const char *m2 = mod_for(v, &o2); if (!strcmp(m2, "?")) continue; int k; for (k = 0; k < ns && seen[k] != v; k++); if (k < ns) continue; seen[ns++] = v; fprintf(stderr, "  [scand %#llx]=%#llx (%s+%#llx)\n", (unsigned long long)(u64)q, (unsigned long long)v, m2, (unsigned long long)o2); } }
    if (getenv("NT_SEGVSCAN")) { u64 *q = (u64 *)(((u64)sp + 0xfff) & ~0xfffull); if (getenv("NT_SEGVSCAN")[0] == 't' && teb) q = (u64 *)(*(u64 *)(teb + 8) - 0x6000); int nh = 0; for (int i = 0; i < 0x40000 && nh < 3000 && mem_readable(q + i, 8); i++) { u64 o2 = 0; const char *m2 = mod_for(q[i], &o2); if (strcmp(m2, "?")) { nh++; fprintf(stderr, "  [scan %#llx]=%#llx (%s+%#llx)\n", (unsigned long long)(u64)(q + i), (unsigned long long)q[i], m2, (unsigned long long)o2); } } }
    sp = (u64 *)r[REG_RSP]; if (!mem_readable(sp, 64)) { jobs_on_exit(); _exit(139); } for (int i = 0; i < 4; i++) { u64 o2 = 0; const char *m2 = mod_for(sp[i], &o2); fprintf(stderr, "  [rsp+%d]=%#llx (%s+%#llx)\n", i*8, (unsigned long long)sp[i], m2, (unsigned long long)o2); } if (getenv("NT_SEGVSCAN")) for (int i = 4; i < 0x4000 && mem_readable(sp + i, 8); i++) { u64 o2 = 0; const char *m2 = mod_for(sp[i], &o2); if (strcmp(m2, "?")) fprintf(stderr, "  [rsp+%#x]=%#llx (%s+%#llx)\n", i*8, (unsigned long long)sp[i], m2, (unsigned long long)o2); }
    if (wow64) { u8 *c = wow_cpu_of(teb); fprintf(stderr, "  cs=%#llx", (unsigned long long)(r[REG_CSGSFS] & 0xffff)); if (c) fprintf(stderr, " cpu flags=%#x Eip=%#x Esp=%#x Ebp=%#x Eax=%#x Cs=%#x Ss=%#x Fs=%#x", *(u16 *)c, *(u32 *)(c + 4 + 0xb8), *(u32 *)(c + 4 + 0xc4), *(u32 *)(c + 4 + 0xb4), *(u32 *)(c + 4 + 0xb0), *(u32 *)(c + 4 + 0xbc), *(u32 *)(c + 4 + 0xc8), *(u32 *)(c + 4 + 0x90)); fprintf(stderr, "\n"); }
    if (wow64 && (r[REG_CSGSFS] & 0xffff) == 0x23 && mem_readable(sp, 256)) { u32 *s32 = (u32 *)sp; fprintf(stderr, "  32-bit stack:"); for (int i = 0; i < 64; i++) { u64 o2; const char *m2 = mod_for(s32[i], &o2); if (strcmp(m2, "?")) fprintf(stderr, " [esp+%#x]=%s+%#llx", i * 4, m2, (unsigned long long)o2); } fprintf(stderr, "\n"); if (mem_readable((u8 *)sp - 0x40, 0x140)) { u32 *w = (u32 *)((u8 *)sp - 0x40); for (int i = 0; i < 80; i++) fprintf(stderr, "%s%08x", i % 8 ? " " : i ? "\n  raw " : "  raw ", w[i]); fprintf(stderr, "  (from esp-0x40)\n"); } for (int i = 0; i < nmods; i++) if (mods[i].base < 0x100000000ull) fprintf(stderr, "  mod %s %#llx\n", mods[i].name, (unsigned long long)mods[i].base); }
    if (0) { char *cp = (char *)sp; for (int i = 0; i < 0x300; i++) { if (cp[i] >= 32 && cp[i] < 127) fputc(cp[i], stderr); else if (cp[i] == 10) fputc(10, stderr); } fputc(10, stderr); }
    jobs_on_exit(); _exit(139);
}
#include "ntk.inc"

/* ---- sharing on request ----
   DuplicateHandle(otherProcess, h, ..) can pull an unnamed event, semaphore or mutant whose owner never shared it: its state is private memory there.
   Every process serves an abstract AF_UNIX socket named after its pid; the puller asks it to move htab[idx] into a memfd page and then reads the entry
   again. The server holds the baton while it moves the state, which keeps syscalls (every signal and wait) out, and wakes the sleepers so that they
   watch the new address. */
static socklen_t share_addr(struct sockaddr_un *a, int pid)
{
    memset(a, 0, sizeof *a); a->sun_family = AF_UNIX; int n = snprintf(a->sun_path + 1, sizeof a->sun_path - 1, "nekont-share-%u-%d", (unsigned)getuid(), pid);
    return (socklen_t)(offsetof(struct sockaddr_un, sun_path) + 1 + n);
}
struct share_reply { int ok; struct handle h; };
struct share_req { int idx, op; };
/* Who may ask. Only a process running this same runtime is answered. Files, sections and close requests also need a family tie: our descendant
   (Yama stops it from reading us, so we answer for it) or our ancestor (which Linux already lets read and write us). Events, semaphores and
   mutexes can be asked for by any nekoNT process of this user, e.g. a sibling holding a PROCESS_DUP_HANDLE. */
static int share_same_runtime(int pid)
{
    char p[64]; snprintf(p, sizeof p, "/proc/%d/exe", pid); struct stat a, b;
    if (!stat(p, &a) && !stat("/proc/self/exe", &b) && a.st_dev == b.st_dev && a.st_ino == b.st_ino) return 1;
    /* the direct build (ntlayer-direct) is the same runtime in a sibling binary: same directory, both named ntlayer* */
    char x[PATH_MAX], y[PATH_MAX]; ssize_t lx = readlink(p, x, sizeof x - 1), ly = readlink("/proc/self/exe", y, sizeof y - 1); if (lx <= 0 || ly <= 0) return 0; x[lx] = y[ly] = 0;
    char *dx = strrchr(x, '/'), *dy = strrchr(y, '/');
    return dx && dy && dx - x == dy - y && !strncmp(x, y, (size_t)(dx - x)) && !strncmp(dx + 1, "ntlayer", 7) && !strncmp(dy + 1, "ntlayer", 7);
}
static int share_descends(int pid, int anc)
{
    for (int n = 0; n < 64 && pid > 1; n++) {
        char p[64], b[512]; snprintf(p, sizeof p, "/proc/%d/stat", pid); int fd = open(p, O_RDONLY | O_CLOEXEC); if (fd < 0) return 0;
        ssize_t r = read(fd, b, sizeof b - 1); close(fd); if (r <= 0) return 0; b[r] = 0;
        char *q = strrchr(b, ')'); int pp = 0; if (!q || sscanf(q + 1, " %*c %d", &pp) != 1) return 0;
        if (pp == anc) return 1; pid = pp; }
    return 0;
}
static void *share_server(void *arg)
{
    int ls = (int)(long)arg; static struct share_reply rp;   /* one server thread per process */
    for (;;) {
        int c = accept4(ls, NULL, NULL, SOCK_CLOEXEC); if (c < 0) { if (errno == EINTR || errno == ECONNABORTED) continue; return NULL; }
        struct ucred cr; socklen_t cl = sizeof cr; struct share_req q = { 0, 0 }; int pass = -1; struct pollfd pf = { c, POLLIN, 0 }; rp.ok = 0;
        if (!getsockopt(c, SOL_SOCKET, SO_PEERCRED, &cr, &cl) && cr.uid == getuid() && share_same_runtime(cr.pid) && poll(&pf, 1, 1000) == 1 && recv(c, &q, sizeof q, 0) == sizeof q && q.idx > 0 && q.idx < MAXH - 2) {
            int child = share_descends(cr.pid, (int)getpid()), family = child || share_descends((int)getpid(), cr.pid), idx = q.idx;
            struct timespec dl; clock_gettime(CLOCK_REALTIME, &dl); dl.tv_sec += 2;
            if (!pthread_mutex_timedlock(&ntk_baton, &dl)) {
                struct handle *h = &htab[idx]; int t = h->type;
                if (q.op == SHARE_GET) {
                    h_share(h);
                    int sync = sync_type(t); if (sync) sync_share(h);
                    if ((sync || (child && (t == H_FILE || t == H_DIR || t == H_SECTION))) && h->fd >= 0 && (pass = fcntl(h->fd, F_DUPFD_CLOEXEC, 3)) >= 0) { rp.h = *h; rp.ok = 1; }
                    if (sync) ntk_kick_all(); }
                else if (family && t != H_NONE && t != H_RESV && t != H_OTHER) {
                    /* the asker has taken its own hold on a named object before SHARE_CLOSE_COPIED, so dropping ours cannot destroy it */
                    if (q.op == SHARE_CLOSE) dpend_on_close(h);
                    h_unarm(h); if (h->fd >= 0) close(h->fd); ns_drop(h); h->type = H_NONE; h_closed[h - htab].tid = 0; h_closed[h - htab].how = 'R' /* another process: DUPLICATE_CLOSE_SOURCE */; rp.ok = 1; }
                pthread_mutex_unlock(&ntk_baton); } }
        struct iovec iv = { &rp, sizeof rp }; union { char b[CMSG_SPACE(sizeof(int))]; struct cmsghdr align; } u; struct msghdr mh = { 0 }; mh.msg_iov = &iv; mh.msg_iovlen = 1;
        if (pass >= 0) { mh.msg_control = u.b; mh.msg_controllen = sizeof u.b; struct cmsghdr *cm = CMSG_FIRSTHDR(&mh); cm->cmsg_level = SOL_SOCKET; cm->cmsg_type = SCM_RIGHTS; cm->cmsg_len = CMSG_LEN(sizeof(int)); memcpy(CMSG_DATA(cm), &pass, sizeof pass); }
        sendmsg(c, &mh, MSG_NOSIGNAL); if (pass >= 0) close(pass); close(c);
    }
}
static void share_server_start(void)
{
    int ls = socket(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0); if (ls < 0) return;
    if (ls < 200) { int hi = fcntl(ls, F_DUPFD_CLOEXEC, 200); if (hi >= 0) { close(ls); ls = hi; } }
    struct sockaddr_un a; socklen_t al = share_addr(&a, (int)getpid());
    if (bind(ls, (struct sockaddr *)&a, al) || listen(ls, 16)) { close(ls); return; }
    sigset_t all, old; sigfillset(&all); pthread_sigmask(SIG_BLOCK, &all, &old);   /* the thread starts with every signal blocked */
    pthread_t th; pthread_attr_t at; pthread_attr_init(&at); pthread_attr_setstacksize(&at, 256 << 10);
    if (!pthread_create(&th, &at, share_server, (void *)(long)ls)) pthread_detach(th); else close(ls);
    pthread_attr_destroy(&at); pthread_sigmask(SIG_SETMASK, &old, NULL);
}
/* SHARE_GET returns 1 with a copy of process pid's entry idx and an fd for it (events, semaphores and mutants are moved to shared memory first);
   the SHARE_CLOSE ops return 1 once the owner has closed the entry. The caller's baton is
   released while waiting, so two processes pulling from each other do not deadlock. */
static int share_request(int pid, int idx, int op, struct handle *rep, int *repfd)
{
    struct share_req q = { idx, op };
    int c = socket(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC | SOCK_NONBLOCK, 0); if (c < 0) return 0;
    struct sockaddr_un a; socklen_t al = share_addr(&a, pid); struct share_reply r; int ok = 0, fd = -1;
    struct nthread *me = ntk_tls_me; int rel = me && ntk_held; if (rel) ntk_baton_release(me);
    struct ucred cr; socklen_t cl = sizeof cr;
    if (!connect(c, (struct sockaddr *)&a, al) && !getsockopt(c, SOL_SOCKET, SO_PEERCRED, &cr, &cl) && cr.uid == getuid() && send(c, &q, sizeof q, MSG_NOSIGNAL) == sizeof q) {
        struct pollfd pf = { c, POLLIN, 0 }; int n; while ((n = poll(&pf, 1, 3000)) < 0 && errno == EINTR) ;
        if (n == 1) {
            struct iovec iv = { &r, sizeof r }; union { char b[CMSG_SPACE(sizeof(int))]; struct cmsghdr align; } u; struct msghdr mh = { 0 }; mh.msg_iov = &iv; mh.msg_iovlen = 1; mh.msg_control = u.b; mh.msg_controllen = sizeof u.b;
            ssize_t got = recvmsg(c, &mh, MSG_CMSG_CLOEXEC); struct cmsghdr *cm = got >= 0 ? CMSG_FIRSTHDR(&mh) : NULL;
            if (cm && cm->cmsg_level == SOL_SOCKET && cm->cmsg_type == SCM_RIGHTS && cm->cmsg_len == CMSG_LEN(sizeof(int))) memcpy(&fd, CMSG_DATA(cm), sizeof fd);
            if (got == (ssize_t)sizeof r && r.ok && op == SHARE_GET && fd >= 0) { *rep = r.h; *repfd = fd; ok = 1; } else { if (fd >= 0) close(fd); ok = got == (ssize_t)sizeof r && r.ok && op != SHARE_GET; } } }
    if (rel) ntk_baton_acquire(me);
    close(c); return ok;
}
/* a process with a single thread blocks while holding the baton: let the share server run meanwhile */
static int ntk_share_window_open(void) { if (!ntk_held || ntk_nthreads > 1) return 0; pthread_mutex_unlock(&ntk_baton); if (ntk_npw) ntk_wake_flush(); return 1; }
static void ntk_share_window_close(int opened) { if (opened) pthread_mutex_lock(&ntk_baton); }
#ifdef NT_VKD
#include "gpu/vkd_wire.h"
static void vkd_thread_init(void); static void vkd_thread_exit(void); static NTSTATUS vkd_open(struct vkd_open *o);
#endif
#include "gpu.inc"      /* GPU bridge transport: guest Vulkan ICD (gpu/nekovk.dll) <-> host replayer (gpu/ntgpu.c) */
#include "threads.inc"
static int ws_is_main_fwd(void) { return ws_is_main(); }
#ifdef NT_VKD
#include "gpu/vkd_host.inc"
#include "vkd_gate.inc"
#endif
/* NtReadFile from the page cache, without the baton: a synchronous read of at most 64 KB from an armed slot (h_io) that preadv2(RWF_NOWAIT)
   can satisfy in full. Anything else returns 0 and takes the ordinary path, which repeats the read from the same position. */
static u32 rd_fid;
static int rd_fast_on(void)
{
    static int on = -1;
    if (__builtin_expect(on < 0, 0)) { int v = ntk_par() && !getenv("NT_NOFAST") && !getenv("NT_NOFASTREAD") && !getenv("NT_RDTRACE") && !getenv("NT_ENTRY") && !getenv("NT_IOLOCK");
        if (v) { v = 0; for (u32 i = 0; i < 0x1000; i++) if (sysnames[i] && !strcmp(sysnames[i], "NtReadFile")) { rd_fid = i; v = 1; break; } }
        on = v; }
    return on;
}
static int rd_fast(u32 id, greg_t *r)
{
    if (!rd_fast_on() || id != rd_fid || ntk_held) return 0;
    static __thread struct uthread *me; if (!me) me = ut_cur();
    if (me) { ut_kill_check(me); if (__atomic_load_n(&me->suspended, __ATOMIC_ACQUIRE)) return 0; }
    else if (__atomic_load_n(&nuthreads, __ATOMIC_ACQUIRE)) return 0;
    static __thread u32 turn; if (!(++turn & 63)) return 0;   /* the baton path now and then: time slicing, timers, pending I/O */
    if (r[REG_RDX] || r[REG_R8]) return 0;                    /* event or APC */
    u64 *sp = (u64 *)r[REG_RSP]; u64 hv = (u64)r[REG_R10];
    u64 i = hv >> 2; if (!i || i >= INJ_BASE || (hv & 3)) return 0;
    u64 iosb = sp[5]; u8 *buf = (u8 *)sp[6]; u32 len = (u32)sp[7]; u64 *off = (u64 *)sp[8];
    if (!len || len > 0x10000 || !iosb || !(__atomic_load_n(&h_io[i], __ATOMIC_RELAXED) & H_IO_ARMED)) return 0;
    int64_t at = off ? (int64_t)*off : -1; if (at < 0) at = -1;
    u32 w = __atomic_load_n(&h_io[i], __ATOMIC_RELAXED), nw;
    do {
        if (at >= 0) { if (!(w & H_IO_ARMED) || (w & (H_IO_EXCL | H_IO_SLOWS))) return 0; nw = w + 1; }
        else { if (w != H_IO_ARMED) return 0; nw = H_IO_ARMED | H_IO_EXCL; }   /* the position is ours alone: a short read is rewound */
    } while (!__atomic_compare_exchange_n(&h_io[i], &w, nw, 1, __ATOMIC_ACQ_REL, __ATOMIC_RELAXED));
    int fd = htab[i].fd; struct iovec iv = { buf, len };
    ssize_t n = preadv2(fd, &iv, 1, at, RWF_NOWAIT);
    if (at >= 0) { if (n == (ssize_t)len) lseek(fd, (off_t)at + n, SEEK_SET); __atomic_fetch_sub(&h_io[i], 1, __ATOMIC_RELEASE); }
    else { if (n > 0 && n != (ssize_t)len) lseek(fd, -(off_t)n, SEEK_CUR); __atomic_fetch_and(&h_io[i], ~H_IO_EXCL, __ATOMIC_RELEASE); }
    if (n != (ssize_t)len) return 0;
    widen_sl64((u64)r[REG_RSP]); widen_sl32();
    put_iosb(iosb, 0, n); r[REG_RAX] = 0; return 1;
}
/* Direct calls (NT_NODIRECT=1: off). The ut_fast services (QPC, alert-by-thread-id, keyed events: every contended SRW lock / critical section)
   cost ~3.5 us each as a SUD SIGSYS round trip on this kernel (signal delivery + sigreturn + nt_sig_entry's three syscalls), for ~0.1 us of work.
   nt_direct_patch rewrites those five ntdll stubs to `mov r10,rcx; mov eax,ID; mov r11,nt_direct; jmp r11; syscall; ret`. nt_direct runs the
   same ut_fast code as a plain call: only when rdfsbase is a registered ntlayer TLS (not WoW64's TEB32, not a foreign thread), the thread has a
   direct stack and is not already inside one; it switches to that stack, keeps rdi/rsi/rdx/r8-r10/xmm0-15, and returns the status like the
   syscall would. Anything else (baton held, NT_SERIAL, no uthread, ...) restores rax/args and jumps to a patched stub's `syscall; ret`. */
/* The sync services nt_direct also takes (NT_NODIRECTSYNC=1: off): the NT waits, NtReleaseSemaphore, NtReleaseMutant, NtYieldExecution and the event calls, which sigsys_handler serves
   with the baton and the ordinary dispatcher. Here the same dispatcher runs as a plain call (no SIGSYS round trip), baton and all, so a wait still
   blocks exactly as it does there. Not for an alertable wait (a queued APC is delivered by rewriting the interrupted context, which only the trap has),
   nor with the baton already held. */
#define NT_DSYNC_N 9
static u32 nt_dsync_id[NT_DSYNC_N] = { ~0u, ~0u, ~0u, ~0u, ~0u, ~0u, ~0u, ~0u, ~0u };
static const char *const nt_dsync_nm[NT_DSYNC_N] = { "NtWaitForSingleObject", "NtWaitForMultipleObjects", "NtReleaseSemaphore", "NtSetEvent", "NtResetEvent", "NtClearEvent",
                                                     "NtReleaseMutant", "NtYieldExecution", "NtQueryDebugFilterState" };   /* Wow's main thread releases a mutex and (in an empty PeekMessage) yields about once a frame;
                                                        every DbgPrint asks for its filter (WoW's main thread: >1000 a second while loading) */
static int nt_dsync_k(u32 id) { for (int k = 0; k < NT_DSYNC_N; k++) if (nt_dsync_id[k] == id) return k; return -1; }
static u64 nt_dsync(int k, u32 id, u64 a0, u64 a1, u64 a2, u64 a3, u64 usp)
{
    if (k == 8) return ST_OK;   /* NtQueryDebugFilterState: the filter is off, as do_syscall answers; no state, so no thread or baton needed */
    struct nthread *nme = ntk_tls_me; struct uthread *me = ut_me;
    if (!nme || !me || ntk_held) return ~0ull;
    const char *name = sysnames[id];   /* SCIS compares these interned pointers */
    struct sc c; ucontext_t fk; c.r = fk.uc_mcontext.gregs; for (int i = 0; i < 16; i++) c.a[i] = 0;
    c.a[0] = a0; c.a[1] = a1; c.a[2] = a2; c.a[3] = a3;
    if (k == 1) c.a[4] = ((u64 *)usp)[5];   /* NtWaitForMultipleObjects: the timeout is the fifth argument, above the return address and the shadow space */
    if (IS_ALERTABLE(name, c.a)) return ~0ull;
    ut_kill_check(me);
    if (k == 7) { sched_yield(); return ST_OK; }   /* NtYieldExecution: really give up the CPU, as Windows does (the dispatcher only returns ST_OK; the trap's
                                                      own cost used to stand in for a yield), and without the baton so nobody waits on it meanwhile */
    int took = nt_baton_enter();
    h_cursys = name; h_cursp = (const u64 *)usp; h_allocfail = 0; apc_alertable = 0;
    ut_preempt();
    NTSTATUS st;
    switch (k) {   /* straight to the service, as do_syscall would reach it (ut_syscall serves the waits once there are threads) */
    case 0: case 1: st = ut_multi() ? ut_wait(k ? (u32)c.a[0] : 1, k ? (u64 *)c.a[1] : &c.a[0], k ? (u32)c.a[2] == 1 : 1, (i64p)(k ? c.a[4] : c.a[2])) : do_syscall(name, &c, &fk); break;
    case 2: st = nt_sem_release(&c); break;
    case 3: case 4: case 5: st = nt_event_op(name, &c); break;
    default: st = do_syscall(name, &c, &fk); break;
    }
    if (h_allocfail && st == ST_OK) st = (NTSTATUS)0xC000009A;
    nt_baton_leave(took);
    (void)id; return (u32)st;
}
u64 nt_direct_c(u32 id, u64 a0, u64 a1, u64 a3, u64 a2, u64 usp)
{
    char sel = sud_selector; sud_selector = ALLOW;
    greg_t r[NGREG]; r[REG_R10] = (greg_t)a0; r[REG_RDX] = (greg_t)a1; r[REG_R9] = (greg_t)a3; u64 res = ~0ull;
    int served;
    struct uthread *me = ut_me;
    if (me && me->suspended) { sud_selector = sel; return res; }   /* the real syscall parks with a complete context */
    int uk = ut_k_enter(NULL);
    if (uk == 1) { greg_t *d = me->dregs; static const int nv[8] = { REG_RBX, REG_RBP, REG_R12, REG_R13, REG_R14, REG_R15, REG_RSI, REG_RDI };   /* as after the stub's ret */
        for (int i = 0; i < 8; i++) d[nv[i]] = (greg_t)nt_dnv[i]; d[REG_RIP] = (greg_t)*(u64 *)usp; d[REG_RSP] = (greg_t)(usp + 8); d[REG_CSGSFS] = 0x33; d[REG_EFL] = 0x202; me->regs = d; }
    u64 ws_t0 = 0; if (ws_on()) { ws_waker_clear(); ws_t0 = ws_clock(CLOCK_MONOTONIC); }
    int sk = nt_dsync_k(id);
    if (sk >= 0) { u64 v = nt_dsync(sk, id, a0, a1, a2, a3, usp); served = v != ~0ull; if (served) r[REG_RAX] = (greg_t)v; }
    else if (id == nt_direct_rdid) { r[REG_R8] = (greg_t)a2; r[REG_RSP] = (greg_t)usp; served = rd_fast(id, r); }
    else if (id == ed_id) { served = ed_fast(a0, a1, a2, a3); if (served) r[REG_RAX] = 0; }   /* args 5..9 are on the guest stack */
    else served = ut_fast(id, r);
    if (served) { if (ws_t0) ws_add(id, ws_t0, usp, a1); nt_scstat(id, 1); res = (u32)r[REG_RAX]; if (uk == 1) me->dregs[REG_RAX] = (greg_t)res; }
    ut_k_leave(uk);
    sud_selector = sel; return res;
}
__asm__(".text\n.globl nt_direct\n.type nt_direct,@function\n.align 16\nnt_direct:\n"
        "  rdfsbase %r11\n  testq %r11, %r11\n  jz 9f\n  movq %r11, %rcx\n  shrq $12, %rcx\n  imull $-1640531535, %ecx, %ecx\n  shrl $20, %ecx\n"
        "  cmpq %r11, nt_fsk(,%rcx,8)\n  je 1f\n  xorl $1, %ecx\n  cmpq %r11, nt_fsk(,%rcx,8)\n  jne 9f\n"
        "1:\n  cmpb $0, %fs:nt_dbusy@tpoff\n  jne 9f\n  movq %fs:nt_dtop@tpoff, %rcx\n  testq %rcx, %rcx\n  jz 9f\n"
        "  cmpq %fs:alt_hi@tpoff, %rsp\n  jae 3f\n  cmpq %fs:alt_lo@tpoff, %rsp\n  jae 9f\n3:\n"   /* guest code running on the altstack (a callback from a handler) */
        "  movq %rbx, %fs:nt_dnv@tpoff\n  movq %rbp, %fs:nt_dnv@tpoff+8\n  movq %r12, %fs:nt_dnv@tpoff+16\n  movq %r13, %fs:nt_dnv@tpoff+24\n"
        "  movq %r14, %fs:nt_dnv@tpoff+32\n  movq %r15, %fs:nt_dnv@tpoff+40\n  movq %rsi, %fs:nt_dnv@tpoff+48\n  movq %rdi, %fs:nt_dnv@tpoff+56\n"
        "  movb $1, %fs:nt_dbusy@tpoff\n  movq %rsp, -8(%rcx)\n  leaq -8(%rcx), %rsp\n"
        "  pushq %rax\n  pushq %rdx\n  pushq %r8\n  pushq %r9\n  pushq %r10\n  pushq %rdi\n  pushq %rsi\n  subq $256, %rsp\n"
        "  movaps %xmm0, 0(%rsp)\n  movaps %xmm1, 16(%rsp)\n  movaps %xmm2, 32(%rsp)\n  movaps %xmm3, 48(%rsp)\n  movaps %xmm4, 64(%rsp)\n  movaps %xmm5, 80(%rsp)\n"
        "  movaps %xmm6, 96(%rsp)\n  movaps %xmm7, 112(%rsp)\n  movaps %xmm8, 128(%rsp)\n  movaps %xmm9, 144(%rsp)\n  movaps %xmm10, 160(%rsp)\n  movaps %xmm11, 176(%rsp)\n"
        "  movaps %xmm12, 192(%rsp)\n  movaps %xmm13, 208(%rsp)\n  movaps %xmm14, 224(%rsp)\n  movaps %xmm15, 240(%rsp)\n"
        "  movl %eax, %edi\n  movq %r10, %rsi\n  movq %r9, %rcx\n  movq 312(%rsp), %r9\n  cld\n  call nt_direct_c\n"
        "  movaps 0(%rsp), %xmm0\n  movaps 16(%rsp), %xmm1\n  movaps 32(%rsp), %xmm2\n  movaps 48(%rsp), %xmm3\n  movaps 64(%rsp), %xmm4\n  movaps 80(%rsp), %xmm5\n"
        "  movaps 96(%rsp), %xmm6\n  movaps 112(%rsp), %xmm7\n  movaps 128(%rsp), %xmm8\n  movaps 144(%rsp), %xmm9\n  movaps 160(%rsp), %xmm10\n  movaps 176(%rsp), %xmm11\n"
        "  movaps 192(%rsp), %xmm12\n  movaps 208(%rsp), %xmm13\n  movaps 224(%rsp), %xmm14\n  movaps 240(%rsp), %xmm15\n"
        "  addq $256, %rsp\n  popq %rsi\n  popq %rdi\n  popq %r10\n  popq %r9\n  popq %r8\n  popq %rdx\n"
        "  cmpq $-1, %rax\n  je 2f\n  addq $8, %rsp\n  popq %rsp\n  movb $0, %fs:nt_dbusy@tpoff\n  ret\n"
        "2:\n  popq %rax\n  popq %rsp\n  movb $0, %fs:nt_dbusy@tpoff\n"
        "9:\n  cmpl nt_direct_rdid(%rip), %eax\n  je 8f\n  jmpq *nt_direct_fb(%rip)\n"
        "8:\n  jmpq *nt_direct_fb_rd(%rip)\n.size nt_direct, .-nt_direct\n");
static const char *sst_module(u64 rip) { u64 o; return mod_for(rip, &o); }
static const char *sst_module_at(u64 rip, u64 *off) { return mod_for(rip, off); }
/* NT_SYSSTAT: the checks of nt_direct's entry, in its order, for a call that arrived as a trap */
static void sst_timer_trap(struct sst *s, const greg_t *r)
{
    u64 at = (u64)r[REG_RIP], rsp = (u64)r[REG_RSP]; int why;
    if (!nt_direct_fb || at != nt_direct_fb + 2) why = 1;                    /* not the patched stub's own fallback: another copy of the instruction */
    else if (ut_me && ut_me->suspended) why = 2;
    else if (!ut_me) why = 3;
    else if (nt_dbusy) why = 4;
    else if (!nt_dtop) why = 5;
    else if (rsp < alt_hi && rsp >= alt_lo) why = 6;
    else why = 7;
    sst_why(s, why, at);
    sst_caller(s, *(const u64 *)rsp);                                        /* the stub was called: its return address is on top */
}
static void nt_direct_patch(u8 *nt)
{
    if (getenv("NT_NODIRECT") || !ntk_par() || getenv("NT_NOFAST") || !(getauxval(AT_HWCAP2) & 2)) return;   /* HWCAP2_FSGSBASE: rdfsbase */
    static const char *nm[6 + NT_DSYNC_N] = { "NtQueryPerformanceCounter", "NtAlertThreadByThreadId", "NtWaitForAlertByThreadId", "NtWaitForKeyedEvent", "NtReleaseKeyedEvent", "NtReadFile",
                                  "NtWaitForSingleObject", "NtWaitForMultipleObjects", "NtReleaseSemaphore", "NtSetEvent", "NtResetEvent", "NtClearEvent", "NtReleaseMutant", "NtYieldExecution",
                                  "NtQueryDebugFilterState" };
    ut_fast_init(); int n = 0;
    int rd = !getenv("NT_NODIRECTREAD") && rd_fast_on();   /* NtReadFile: only the cached-read case rd_fast serves; the rest takes its own syscall */
    int sy = !getenv("NT_NODIRECTSYNC");
    { const char *mk = getenv("NT_DIRECTSYNC"); unsigned mask = mk ? (unsigned)strtoul(mk, NULL, 16) : 0x1ff;   /* NT_DIRECTSYNC=<hex>: which of the nine (diagnostic) */
      if (sy) for (int k = 0; k < NT_DSYNC_N; k++) if (mask >> k & 1) for (u32 i = 0; i < 0x1000; i++) if (sysnames[i] && !strcmp(sysnames[i], nt_dsync_nm[k])) nt_dsync_id[k] = i; }
    for (int k = 0; k < 6 + NT_DSYNC_N; k++) {
        u32 id = k < 5 ? ut_fid[k] : k == 5 ? (rd ? rd_fid : ~0u) : (sy ? nt_dsync_id[k - 6] : ~0u);
        u8 *s = find_export(nt, nm[k]); if (!s || ((u64)s & 31) || id == ~0u) continue;
        if (s[0] != 0x4c || s[1] != 0x8b || s[2] != 0xd1 || s[3] != 0xb8 || *(u32 *)(s + 4) != id || s[8] != 0x0f || s[9] != 0x05 || s[10] != 0xc3) continue;
        int pad = 1; for (int i = 11; i < 32; i++) if (!strchr("\x66\x2e\x0f\x1f\x84\x90\xcc", s[i]) && s[i]) pad = 0; if (!pad) continue;
        u8 p[16] = { 0x49, 0xbb }; u64 tgt = (u64)nt_direct; memcpy(p + 2, &tgt, 8); p[10] = 0x41; p[11] = 0xff; p[12] = 0xe3; p[13] = 0x0f; p[14] = 0x05; p[15] = 0xc3;
        memcpy(s + 8, p, 16); if (!nt_direct_fb) nt_direct_fb = (u64)(s + 21); if (k == 5) { nt_direct_fb_rd = (u64)(s + 21); nt_direct_rdid = id; } n++;
    }
    if (trace || getenv("NT_DIRECTLOG")) fprintf(stderr, "[direct] %d ntdll stubs call ntlayer directly\n", n);
}
static void excall_dump(void)
{
      /* debug: every other thread's 32-bit Eip/Esp, its last syscall, and exe/dll return addresses on its 32-bit stack */
            for (int i = 0; i < nuthreads; i++) { struct uthread *u = uthreads[i]; if (u->exited) { fprintf(stderr, "[excall] tid %u exited %#x\n", u->tid, u->status); continue; }
                u8 *c = wow_cpu_of(u->teb); if (!c) continue; u32 eip = *(u32 *)(c + 4 + 0xb8), esp = *(u32 *)(c + 4 + 0xc4); u32 id = u->regs ? (u32)u->regs[REG_RAX] : ~0u;
                fprintf(stderr, "[excall] tid %u%s teb32=%#llx eip=%#x esp=%#x sys=%s\n", u->tid, u->is_main ? " (main)" : "", (unsigned long long)(u64)(u->teb + 0x2000), eip, esp, id < 8192 && sysnames[id] ? sysnames[id] : "?");
                int hits = 0; for (int k = 0; k < 2048 && hits < 24; k++) { u32 w; struct iovec l4 = { &w, 4 }, r4 = { (void *)(u64)(esp + 4 * k), 4 }; if (syscall(SYS_process_vm_readv, getpid(), &l4, 1, &r4, 1, 0) != 4) break;
                    if ((w >= 0x401000 && w < 0xa00000) || (w >= 0xf00000 && w < 0x1000000) || (w >= 0x10000000 && w < 0x10100000)) { fprintf(stderr, " %#x", w); hits++; } } fprintf(stderr, "\n"); }
}
#include "afd.inc"

/* SIGTERM: graceful close (see nt_term_req in ntk.inc). Via nt_sig_entry so a WoW64 thread's fs is swapped back to glibc's. The first SIGTERM
   in a process with top-level windows only flags the main thread and arms nt_term_timer (which raises SIGTERM again after the grace period);
   otherwise, or on the second one, kill the job's KILL_ON_JOB_CLOSE children as every exit path does and die of SIGTERM as before. */
static timer_t nt_term_timer; static int nt_term_timer_ok;
static void nt_term_handler(int sig, siginfo_t *si, void *ctx)
{
    static const char m1[] = "[ntlayer] SIGTERM: asking the app to close\n", m2[] = "[ntlayer] SIGTERM: exiting\n";
    char who[96]; int wl = si && si->si_code <= 0 && si->si_code != SI_TIMER ? snprintf(who, sizeof who, "[ntlayer] SIGTERM from pid %d (pid %d)\n", (int)si->si_pid, (int)getpid())
        : snprintf(who, sizeof who, "[ntlayer] SIGTERM, code %d (pid %d)\n", si ? si->si_code : 0, (int)getpid());
    write(2, who, wl);
    if (!nt_term_req && nt_term_timer_ok && ntk_term_windows()) {
        const char *g = getenv("NT_TERM_GRACE"); int sec = g ? atoi(g) : 8;
        if (sec > 0) { struct itimerspec its = { { 0, 0 }, { sec, 0 } }; nt_term_req = 1; timer_settime(nt_term_timer, 0, &its, NULL); write(2, m1, sizeof m1 - 1); ntk_kick_poller(); return; }
    }
    write(2, m2, sizeof m2 - 1); sud_selector = ALLOW; jobs_on_exit();
    struct ksigaction kd = { SIG_DFL, 0, NULL, 0 }; syscall(SYS_rt_sigaction, SIGTERM, &kd, NULL, 8);
    u64 un = 1ull << (SIGTERM - 1); syscall(SYS_rt_sigprocmask, SIG_UNBLOCK, &un, NULL, 8); kill(getpid(), SIGTERM); _exit(143);
}

/* ---------------- process setup ---------------- */
static void put_ustr(u8 *at, u8 *strpool, u32 *pooloff, const char *ascii)
{
    int n = strlen(ascii); u16 *w = (u16 *)(strpool + *pooloff);
    for (int i = 0; i < n; i++) w[i] = (u8)ascii[i]; w[n] = 0;
    *(u16 *)at = n * 2; *(u16 *)(at + 2) = n * 2 + 2; *(u64 *)(at + 8) = (u64)w; *pooloff += (n + 1) * 2 + 2;
}

static void *load_file(const char *path, u64 *sz)
{
    int fd = open(path, O_RDONLY); if (fd < 0) { perror(path); exit(1); }
    struct stat st; fstat(fd, &st); *sz = st.st_size;
    void *m = mmap(0, st.st_size + 4096, PROT_READ | PROT_WRITE, MAP_PRIVATE, fd, 0); resv_add((u64)m, (st.st_size + 4096 + 0xfff) & ~0xfffull); return m;
}

/* KUSER_SHARED_DATA clocks (TickCount, InterruptTime, SystemTime) advance continuously on NT; GetTickCount, GetSystemTime and win32k's
   EngGetTickCount/timers read them directly. A plain host thread keeps them current (it never enters NT code, so no SUD needed). */
static void *kusd_clock_thread(void *arg)
{
    u8 *k = arg;
    { sigset_t all; sigfillset(&all); pthread_sigmask(SIG_BLOCK, &all, NULL); }   /* qpc_publish: no handler may run on the writer of its block */
    for (;;) {
        qpc_tick();
        struct timespec m, r; clock_gettime(CLOCK_MONOTONIC, &m); clock_gettime(CLOCK_REALTIME, &r);
        u64 it = (u64)m.tv_sec * 10000000ull + m.tv_nsec / 100 + 0x1000000ull;           /* 100 ns units, never 0 */
        u64 st = ((u64)r.tv_sec + 11644473600ull) * 10000000ull + r.tv_nsec / 100;       /* FILETIME */
        u64 tc = it / 156250ull;                                                          /* 15.625 ms ticks (TickCountMultiplier 0x0fa00000) */
        *(u32 *)(k + 0x10) = (u32)(it >> 32); *(u32 *)(k + 0x8) = (u32)it; *(u32 *)(k + 0xc) = (u32)(it >> 32);
        *(u32 *)(k + 0x1c) = (u32)(st >> 32); *(u32 *)(k + 0x14) = (u32)st; *(u32 *)(k + 0x18) = (u32)(st >> 32);
        *(u32 *)(k + 0x328) = (u32)(tc >> 32); *(u32 *)(k + 0x320) = (u32)tc; *(u32 *)(k + 0x324) = (u32)(tc >> 32);
        *(u32 *)(k + 0x0) = (u32)tc;
        usleep(4000);
    }
    return NULL;
}
/* WoW64 process creation, i.e. what PspCreateWow64CpuArea / MmCreatePeb32 do in the LiberNT kernel (psuserprocess.c:1116, 1593): PEB32,
   PARAMS32, TEB32, the 32-bit stack, the CPU area and the 32-bit fs. The 64-bit ntdll then takes its IsWow64 path (ldrinit.c:2672). */
static void wow_ustr(u8 *pp, u32 o64, u8 *p32, u32 o32, u8 *pool, u32 *poff)
{
    u16 len = *(u16 *)(pp + o64), max = *(u16 *)(pp + o64 + 2); u8 *src = *(u8 **)(pp + o64 + 8);
    if (!src) { max = 0; len = 0; }
    if (max < len + 2) max = len + 2;
    u8 *dst = pool + *poff; if (src) memcpy(dst, src, len); *(u16 *)(dst + len) = 0; *poff = (*poff + max + 3) & ~3u;
    *(u16 *)(p32 + o32) = len; *(u16 *)(p32 + o32 + 2) = max; *(u32 *)(p32 + o32 + 4) = (u32)(u64)dst;
}
static void *wow_low_copy(const void *src, u64 sz) { if (!src) return NULL; void *d = wow_low(sz + 0x1000); memcpy(d, src, sz); return d; }
static void wow_main_setup(u8 *ctx)
{
    char p[1100];
    if (resolve_ci(sysroot, "c/windows/syswow64/ntdll.dll", p, sizeof p)) { fprintf(stderr, "[wow64] no SysWOW64\\ntdll.dll in sysroot\n"); _exit(1); }
    struct pe n32; int fd = open(p, O_RDONLY); ntdll32_img = map_image(fd, &n32, 0); close(fd);
    if (!ntdll32_img || (u64)ntdll32_img + n32.size > 0x80000000ull) { fprintf(stderr, "[wow64] SysWOW64 ntdll map failed\n"); _exit(1); }
    img_secprot(ntdll32_img); mod_note((u64)ntdll32_img, n32.size, "ntdll32.dll");
    u8 *ib = find_export(ntdll_img, "LdrSystemDllInitBlock"); if (!ib) { fprintf(stderr, "[wow64] ntdll has no LdrSystemDllInitBlock\n"); _exit(1); }
    *(u64 *)(ib + 72) = (u64)ntdll32_img;   /* ntdll_handle: LdrpMapWow64Ntdll (ldrinit.c:173) uses this view instead of mapping its own */
    u32 rus32 = (u32)(u64)find_export(ntdll32_img, "RtlUserThreadStart");

    /* PEB32 (one page; WOW64INFO follows it at +0x488 and the ProcessHeaps array after that) */
    if (!peb32) peb32 = wow_low(0x1000);   /* a child preallocates it before its hello (PebAddressWow64 for the parent) */
    *(u32 *)(peb32 + 0x4) = 0xffffffff; *(u32 *)(peb32 + 0x8) = (u32)(u64)exe_pe.base;
    *(u32 *)(peb32 + 0x64) = *(u32 *)(peb + 0xb8); *(i64 *)(peb32 + 0x70) = *(i64 *)(peb + 0xc0);
    *(u32 *)(peb32 + 0x78) = 0x100000; *(u32 *)(peb32 + 0x7c) = 0x2000; *(u32 *)(peb32 + 0x80) = 0x10000; *(u32 *)(peb32 + 0x84) = 0x1000;
    *(u32 *)(peb32 + 0x8c) = (0x1000 - 0x488 - 40) / 4; *(u32 *)(peb32 + 0x90) = (u32)(u64)(peb32 + 0x488 + 40);
    *(u32 *)(peb32 + 0xa4) = 10; *(u32 *)(peb32 + 0xa8) = 0; *(u16 *)(peb32 + 0xac) = (u16)os_build(); *(u32 *)(peb32 + 0xb0) = 2;
    *(u32 *)(peb32 + 0xb4) = exe_pe.subsys; *(u32 *)(peb32 + 0xb8) = exe_pe.submaj; *(u32 *)(peb32 + 0xbc) = exe_pe.submin;
    if (getenv("NT_GFLAG32")) *(u32 *)(peb32 + 0x68) = strtoul(getenv("NT_GFLAG32"), 0, 16);   /* debug: PEB32 NtGlobalFlag, e.g. 20 = heap free checking (also turns the LFH front end off) */
    { u64 sz; char f[1100];   /* NLS tables: 32-bit ntdll reads them through 32-bit pointers */
      static const char *nls[] = { "c/windows/system32/c_1252.nls", "c/windows/system32/c_437.nls", "c/windows/system32/l_intl.nls" };
      for (int i = 0; i < 3; i++) { resolve_ci(sysroot, nls[i], f, sizeof f); void *m = load_file(f, &sz); *(u32 *)(peb32 + 0x58 + 4 * i) = (u32)(u64)wow_low_copy(m, sz); } }

    /* PARAMS32 from the native parameters (RTL_USER_PROCESS_PARAMETERS32, normalized; wow64 builds the 32-bit environment itself, process.c:112) */
    u8 *pp = *(u8 **)(peb + 0x20), *p32 = wow_low(0x10000), *pool = p32 + 0x400; u32 poff = 0;
    *(u32 *)(p32 + 0) = 0x10000; *(u32 *)(p32 + 4) = 0x2a4; *(u32 *)(p32 + 8) = *(u32 *)(pp + 8) | 1; *(u32 *)(p32 + 0xc) = *(u32 *)(pp + 0xc);
    *(u32 *)(p32 + 0x10) = (u32)*(u64 *)(pp + 0x10); *(u32 *)(p32 + 0x14) = *(u32 *)(pp + 0x18);
    *(u32 *)(p32 + 0x18) = (u32)*(u64 *)(pp + 0x20); *(u32 *)(p32 + 0x1c) = (u32)*(u64 *)(pp + 0x28); *(u32 *)(p32 + 0x20) = (u32)*(u64 *)(pp + 0x30);
    wow_ustr(pp, 0x38, p32, 0x24, pool, &poff); *(u32 *)(p32 + 0x2c) = (u32)*(u64 *)(pp + 0x48);
    wow_ustr(pp, 0x50, p32, 0x30, pool, &poff); wow_ustr(pp, 0x60, p32, 0x38, pool, &poff); wow_ustr(pp, 0x70, p32, 0x40, pool, &poff);
    for (int i = 0; i < 9; i++) *(u32 *)(p32 + 0x4c + 4 * i) = *(u32 *)(pp + 0x88 + 4 * i);
    wow_ustr(pp, 0xb0, p32, 0x70, pool, &poff); wow_ustr(pp, 0xc0, p32, 0x78, pool, &poff); wow_ustr(pp, 0xd0, p32, 0x80, pool, &poff); wow_ustr(pp, 0xe0, p32, 0x88, pool, &poff);
    *(u32 *)(p32 + 0x10) = (u32)*(u64 *)(pp + 0x10);
    /* The environment (Environment +0x48, EnvironmentSize +0x290; native size at +0x3f0): a copy of the native one below 4 GB. Older
       wow64.dll builds only edit the one they find here (without it msvcrt faults in _env_init); builds from LiberNT 25b26debdda on
       clear both fields and make their own from the native one. */
    { u64 envsz = *(u64 *)(pp + 0x3f0); u8 *envp = (u8 *)*(u64 *)(pp + 0x80);
      if (envp && envsz) { *(u32 *)(p32 + 0x48) = (u32)(u64)wow_low_copy(envp, envsz); *(u32 *)(p32 + 0x290) = (u32)envsz; } }
    if (!*(u32 *)(peb32 + 0x10)) *(u32 *)(peb32 + 0x10) = (u32)(u64)p32;   /* keep the parameters a 32-bit parent already pushed (NtCreateProcessEx path) */

    /* 32-bit stack, TEB32, CPU area (main thread: 32-bit RtlUserThreadStart(eax = exe entry, ebx = PEB32)) */
    u64 ssz = exe_pe.stack_res > 0x100000 ? (exe_pe.stack_res + 0xffff) & ~0xffffull : 0x100000;
    u8 *s32 = wow_low(ssz);
    wow_init_teb32(teb, s32, s32 + ssz, (u32)NTID(getpid()), (u32)NTID(syscall(SYS_gettid)));
    u64 top64 = *(u64 *)(teb + 0x08);
    wow_init_cpu(teb, &top64, rus32, (u32)(u64)(exe_pe.base + exe_pe.entry), (u32)(u64)peb32, (u32)(u64)(s32 + ssz - 12));
    *(u64 *)(teb + 0x08) = top64;
    u64 usp = (top64 - 0x1000) & ~0xfull; usp -= 0x28; *(u64 *)(ctx + 0x98) = usp; *(u64 *)usp = 0;

    /* fs: GDT TLS entry -> selector 0x63; nt_sig_entry saves the interrupted selector, nt_restorer reloads it. */
    wow_set_fs32(teb + 0x2000); nt_wow_sel = 0x63;
    { FILE *mf = fopen("/proc/self/maps", "r"); char ln[512];
      while (mf && fgets(ln, sizeof ln, mf)) if (strstr(ln, "[vdso]") || strstr(ln, "[vvar")) { u64 a = strtoull(ln, NULL, 16), b = strtoull(strchr(ln, '-') + 1, NULL, 16); if (!nt_vdso_lo || a < nt_vdso_lo) nt_vdso_lo = a; if (b > nt_vdso_hi) nt_vdso_hi = b; }
      if (mf) fclose(mf); }
    fprintf(stderr, "[wow64] ntdll32 %p peb32 %p params32 %p teb32 %p stack32 %p..%p cpu %#lx eip %#x\n", ntdll32_img, peb32, p32, teb + 0x2000, s32, s32 + ssz, top64, rus32);
}
/* A WoW64 child made by NtCreateProcess(Ex) from a 32-bit parent: 32-bit kernel32 (BasePushProcessParameters) writes only an
   RTL_USER_PROCESS_PARAMETERS32 and stores it in PEB32.ProcessParameters; the native block this child received is empty. The 64-bit
   ntdll initializes first (LdrpInitializeProcess on PEB64.ProcessParameters) and failed with "No valid DllPath was given!" before the
   32-bit loader ever ran. Build the native parameters from the 32-bit ones, as wow64's NtCreateUserProcess thunk would
   (wow64/process.c), including its native environment (get_native_environment: ProgramW6432 etc.). */
/* A CEF browser process (libcef.dll in the exe's directory or one level below it, as in Battle.net\Battle.net.<build>\; no --type=)
   gets --in-process-gpu --disable-gpu appended. Every ntlayer process runs its own win32k, so an out-of-process GPU/viz process cannot
   present into the browser's HWND: Battle.net's login page laid out in Blink but its window stayed empty (black with software GL).
   In-process software compositing draws through the browser's own GDI. NT_CEF_GPU=1 leaves the command line alone. Works on the
   native parameters; dst holds up to 0x1000 bytes. Returns 1 if it appended. */
static int cef_browser_flags(u8 *params, u16 *dst)
{
    u16 cl = *(u16 *)(params + 0x70); u16 *cw = *(u16 **)(params + 0x78); u16 il = *(u16 *)(params + 0x60); u16 *iw = *(u16 **)(params + 0x68);
    static const char add[] = " --in-process-gpu --disable-gpu";
    if (getenv("NT_CEF_GPU") || !cw || !iw || !il || (u32)cl + 2 * sizeof add > 0x1000) return 0;
    char cs[2100], ip[600], hp[1100]; u16_to_ascii(cw, cl / 2, cs, sizeof cs); u16_to_ascii(iw, il / 2, ip, sizeof ip);
    char *bs = strrchr(ip, '\\'); if (bs) *bs = 0;
    char stem[300] = ""; if (bs) { snprintf(stem, sizeof stem, "%s", bs + 1); size_t sl = strlen(stem); if (sl > 4 && !strcasecmp(stem + sl - 4, ".exe")) stem[sl - 4] = 0; }
    if (!bs || strstr(cs, "--type=") || strstr(cs, "--in-process-gpu") || nt_to_host(ip, hp, sizeof hp) || !cef_dir_has_libcef(hp, stem)) return 0;
    memmove(dst, cw, cl); for (unsigned i = 0; i < sizeof add - 1; i++) dst[cl / 2 + i] = (u8)add[i]; dst[cl / 2 + sizeof add - 1] = 0;
    *(u16 *)(params + 0x70) = cl + 2 * (sizeof add - 1); *(u16 *)(params + 0x72) = cl + 2 * sizeof add; *(u16 **)(params + 0x78) = dst;
    if (trace || getenv("NT_CEFLOG")) fprintf(stderr, "[cef %d] browser process %s: appended%s\n", (int)getpid(), ip, add);
    return 1;
}
static size_t u16len(const u16 *s) { size_t n = 0; while (s[n]) n++; return n; }
static int env_name_is(const u16 *s, const char *n) { size_t k = strlen(n); for (size_t i = 0; i < k; i++) if (toupper(s[i] < 0x80 ? s[i] : 0) != toupper((u8)n[i])) return 0; return s[k] == '='; }
static const u16 *env_value(const u16 *env, const u16 *end, const char *n) { for (const u16 *e = env; e < end && *e; e += u16len(e) + 1) if (env_name_is(e, n)) return e + strlen(n) + 1; return NULL; }
static void child_params_from32(u8 *params, u32 q32)
{
    u8 *q = (u8 *)(u64)q32;
    if (!q32 || *(u8 **)(peb + 0x20) != params || *(u16 *)(params + 0x60) || *(u16 *)(params + 0x50) || !mem_readable(q, 0x2a0)) return;
    int norm = *(u32 *)(q + 8) & 1; u8 *pool = params + 0x800; u32 poff = 0;
    static const u16 so[][3] = { { 0x24, 0x38, 520 * 2 }, { 0x30, 0x50, 0 }, { 0x38, 0x60, 0 }, { 0x40, 0x70, 0 }, { 0x70, 0xb0, 0 }, { 0x78, 0xc0, 0 }, { 0x80, 0xd0, 0 }, { 0x88, 0xe0, 0 } };
    for (unsigned i = 0; i < sizeof so / sizeof so[0]; i++) {
        u16 len = *(u16 *)(q + so[i][0]), max = *(u16 *)(q + so[i][0] + 2); u32 b = *(u32 *)(q + so[i][0] + 4);
        u8 *src = b ? (u8 *)(u64)(norm ? b : q32 + b) : NULL;
        *(u16 *)(params + so[i][1]) = 0; *(u16 *)(params + so[i][1] + 2) = 0; *(u64 *)(params + so[i][1] + 8) = 0;
        if (!src || !mem_readable(src, len)) continue;
        if (max < len + 2) max = len + 2; if (max < so[i][2]) max = so[i][2];
        if (poff + max + 4 > 0x6800) break;
        u8 *dst = pool + poff; memcpy(dst, src, len); *(u16 *)(dst + len) = 0; poff = (poff + max + 7) & ~7u;
        *(u16 *)(params + so[i][1]) = len; *(u16 *)(params + so[i][1] + 2) = max; *(u64 *)(params + so[i][1] + 8) = (u64)dst;
    }
    *(u32 *)(params + 8) = *(u32 *)(q + 8) | 1; *(u32 *)(params + 0xc) = *(u32 *)(q + 0xc);
    *(i64 *)(params + 0x10) = *(i32 *)(q + 0x10); *(u32 *)(params + 0x18) = *(u32 *)(q + 0x14);
    for (int i = 0; i < 3; i++) *(i64 *)(params + 0x20 + 8 * i) = *(i32 *)(q + 0x18 + 4 * i);
    *(i64 *)(params + 0x48) = *(i32 *)(q + 0x2c);
    for (int i = 0; i < 9; i++) *(u32 *)(params + 0x88 + 4 * i) = *(u32 *)(q + 0x4c + 4 * i);
    u16 *e32 = (u16 *)(u64)*(u32 *)(q + 0x48), *end = e32;
    if (e32 && mem_readable(e32, 4)) { while (end - e32 < 0x7000 && mem_readable(end, 4) && *end) end += u16len(end) + 1; }
    if (e32 && end > e32) {   /* the native environment, with the 32-bit names undone */
        const u16 *pa = env_value(e32, end, "PROCESSOR_ARCHITEW6432"), *pf = env_value(e32, end, "ProgramW6432"), *cf = env_value(e32, end, "CommonProgramW6432");
        u16 *d = (u16 *)(params + 0x8000), *dl = (u16 *)(params + 0x10000) - 2;
        for (const u16 *e = e32; e < end && *e; e += u16len(e) + 1) {
            const char *nm = NULL; const u16 *v = NULL;
            if (env_name_is(e, "PROCESSOR_ARCHITEW6432")) continue;
            if (pa && env_name_is(e, "PROCESSOR_ARCHITECTURE")) { nm = "PROCESSOR_ARCHITECTURE"; v = pa; }
            else if (pf && env_name_is(e, "ProgramFiles")) { nm = "ProgramFiles"; v = pf; }
            else if (cf && env_name_is(e, "CommonProgramFiles")) { nm = "CommonProgramFiles"; v = cf; }
            size_t n = v ? strlen(nm) + 1 + u16len(v) : u16len(e); if (d + n + 1 >= dl) break;
            if (v) { for (const char *s = nm; *s; s++) *d++ = (u8)*s; *d++ = '='; memcpy(d, v, u16len(v) * 2); d += u16len(v); }
            else { memcpy(d, e, n * 2); d += n; }
            *d++ = 0;
        }
        *d++ = 0; *(u64 *)(params + 0x80) = (u64)(params + 0x8000); *(u64 *)(params + 0x3f0) = (u64)((u8 *)d - (params + 0x8000));
    }
    if (trace) fprintf(stderr, "[%s] child native parameters built from the parent's PARAMS32 %#x (%s)\n", wow64 ? "wow64" : "native", q32, norm ? "normalized" : "offsets");
}
int main(int argc, char **argv)
{
    signal(SIGPIPE, SIG_IGN);
#ifdef NT_VKD
    if (argc == 2 && !strcmp(argv[1], "--vkd-probe")) { const char *f = getenv("NT_VKD_FAIL"); return (f && !strcmp(f, "probe")) || !dlopen("libvulkan.so.1", RTLD_NOW | RTLD_LOCAL); }
#endif
    /* Legacy (bottom-up) mmap layout keeps every user-mode allocation far below the kernel pool arena (see ntk.inc,
       KPOOL_BASE) so MmUserProbeAddress can separate user from kernel pointers like on NT. */
    { int pers = personality(0xffffffff); if (pers != -1 && !(pers & ADDR_COMPAT_LAYOUT) && !getenv("NT_NOCOMPAT")) { personality(pers | ADDR_COMPAT_LAYOUT); execv("/proc/self/exe", argv); } }
    if (getenv("NT_CHILD")) { if (getenv("NT_CHILDLOG")) { char lf[300]; snprintf(lf, sizeof lf, "%s.%d", getenv("NT_CHILDLOG"), (int)getpid()); freopen(lf, "w", stderr); setvbuf(stderr, NULL, _IONBF, 0); } child_mode = 1; ctl_fd = atoi(getenv("NT_CTL_FD")); fdsock_in = 101; unsetenv("NT_CHILD"); unsetenv("NT_CTL_FD"); inj_drainer_start(); }
    if (argc < 3) { fprintf(stderr, "usage: ntlayer <sysroot> <exe-in-c:\\windows\\system32> [args]\n"); return 1; }
    sysroot = argv[1];
    drv_seed();
    char hostexe[1100], ntpath[512]; snprintf(ntpath, sizeof ntpath, "%s", argv[2]);
    snprintf(vkd_image, sizeof vkd_image, "%s", vkd_basename(ntpath));
    if (!child_mode && getenv("NT_DIRECT")) {   /* a child was put in the right build by its parent; the program we are started with moves itself */
        const char *why = NULL, *bin = vkd_pick(ntpath, self_exe, &why);
        struct stat a, b; if (bin != self_exe && !stat(bin, &a) && !stat("/proc/self/exe", &b) && (a.st_dev != b.st_dev || a.st_ino != b.st_ino)) {
            vkd_pass_why(why); execv(bin, argv);
            if (vkd_listed(ntpath)) why = "execution failed"; }
        vkd_pass_why(why);
    }
    { const char *w = getenv("NT_VKD_WHY"); if (w) snprintf(vkd_why, sizeof vkd_why, "%s", w); unsetenv("NT_VKD_WHY"); }
    char sys32[1100]; if (resolve_ci(sysroot, "c/windows/system32/ntdll.dll", sys32, sizeof sys32)) { fprintf(stderr, "no ntdll in sysroot\n"); return 1; }
    trace = getenv("NT_QUIET") ? 0 : 1;
    int fd = open(sys32, O_RDONLY);
    ntdll_img = map_image(fd, &ntdll_pe, 0x7ff700000000ull); if (!ntdll_img) { fprintf(stderr, "ntdll map failed\n"); return 1; }
    /* RtlRestoreContext reloads FS from CONTEXT.SegFs (always 0 on Linux), which zeroes the FS base that libc's TLS lives in. This
       breaks any unwind that lands back in host C code (e.g. a win32k SEH handler returning into the syscall shim). NOP it out. */
    { int np = 0; for (u64 o = 0; o + 3 <= ntdll_pe.size; o++) { u8 *q = ntdll_img + o; if (q[0] == 0x8e && q[1] == 0x61 && q[2] == 0x3e) { q[0] = 0x0f; q[1] = 0x1f; q[2] = 0x00; np++; } } if (getenv("NT_SEHDBG")) fprintf(stderr, "[ntl] patched %d mov-fs in ntdll\n", np); }
    veh_filter_install();
    nt_fsgs_ok = (getauxval(AT_HWCAP2) & 2) && !getenv("NT_NOFSGS");   /* HWCAP2_FSGSBASE: nt_sig_entry's syscall-free fs/gs path */
    build_sysnames(ntdll_img); nt_direct_patch(ntdll_img); img_secprot(ntdll_img);
    fprintf(stderr, "ntdll at %p, %u syscalls named\n", ntdll_img, sysnum_max + 1);
    if (nt_to_host(ntpath, hostexe, sizeof hostexe)) { fprintf(stderr, "exe not found: %s\n", ntpath); return 1; }
    int efd = open(hostexe, O_RDONLY); exe_pe.base = NULL;
    if (!map_image(efd, &exe_pe, 0)) { fprintf(stderr, "exe map failed\n"); return 1; }
    img_secprot_w(exe_pe.base, exe_pe.base != (u8 *)exe_pe.pref);   /* relocated exe: the loader applies protections after fixups */
    fprintf(stderr, "exe at %p entry %#x subsys %u\n", exe_pe.base, exe_pe.entry, exe_pe.subsys);

    /* KUSER_SHARED_DATA */
    kusd = mmap((void *)0x7ffe0000, 0x1000, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED, -1, 0); resv_add(0x7ffe0000, 0x1000);
    *(u32 *)(kusd + 0x4) = 0x0fa00000; /* TickCountMultiplier */
    qpc_setup(kusd);
    { pthread_t kt; pthread_create(&kt, NULL, kusd_clock_thread, kusd); pthread_detach(kt); }
    { const char *root = "C:\\windows"; for (int i = 0; root[i]; i++) *(u16 *)(kusd + 0x30 + 2 * i) = root[i]; }
    *(u32 *)(kusd + 0x264) = 1; *(u8 *)(kusd + 0x268) = 1; *(u32 *)(kusd + 0x26c) = 10; *(u32 *)(kusd + 0x270) = 0;
    *(u32 *)(kusd + 0x2d4) = 0; *(u16 *)(kusd + 0x2b8) = 0x8664; /* NativeProcessorArchitecture at 0x026A */
    *(u16 *)(kusd + 0x26a) = 9; *(u32 *)(kusd + 0x2e8) = (u32)sysconf(_SC_PHYS_PAGES); /* NumberOfPhysicalPages */ *(u32 *)(kusd + 0x2d0) = 0x100; /* SuiteMask: VER_SUITE_SINGLEUSERTS, as on Windows 10 Pro (ActiveProcessorCount is 0x3c0) */
    *(u32 *)(kusd + 0x2ec) = 0; *(u32 *)(kusd + 0x2f0) = 0;
    *(u16 *)(kusd + 0x2c) = 0x14c; /* ImageNumberLow: i386 images allowed (32-bit kernel32 CreateProcess checks the range) */  *(u16 *)(kusd + 0x2e) = 0x8664;
    *(u32 *)(kusd + 0x260) = os_build(); /* NtBuildNumber at 0x260 */
    *(u32 *)(kusd + 0x3c0) = (u32)topo_count(); *(u8 *)(kusd + 0x3c4) = 1; /* ActiveProcessorCount, ActiveGroupCount */
    *(u32 *)(kusd + 0x2d4) = 0x10; /* KdDebuggerEnabled etc left */
    /* ProcessorFeatures[64] at 0x274: the x86-64 baseline (CMPXCHG8B, MMX, SSE, RDTSC, PAE, SSE2) and PF_NX_ENABLED (12). Without NX, ATL's
       thunk allocator (no atlthunk.dll) puts its executable window-proc thunks on the RW process heap: Battle.net's libcef
       CreateWindowExW -> SetWindowLongPtr(GWLP_WNDPROC, heap thunk) -> "Failed to execute address" AV. With NX it VirtualAllocs RWX. */
    { static const u8 pf[] = { 2, 3, 6, 8, 9, 10, 12 }; for (unsigned i = 0; i < sizeof pf; i++) *(u8 *)(kusd + 0x274 + pf[i]) = 1; }
    /* PF_COMPARE_EXCHANGE128 (14): ntdll picks the 16-byte SLIST_HEADER from it. The 8-byte fallback only holds 43-bit addresses, and our
       heaps and relocated images sit above 8TB: flushing an empty list there returned the head's high bits (0x300000000000) instead of
       NULL, an AV in the CRT's DLL_PROCESS_DETACH (Inno Setup's islzma-x64.dll) */
    { unsigned ax, bx, cx, dx; if (__get_cpuid(1, &ax, &bx, &cx, &dx) && (cx & (1u << 13))) *(u8 *)(kusd + 0x274 + 14) = 1; }
    { u64 ft = filetime_now(); *(u32 *)(kusd + 0x14) = (u32)ft; *(u32 *)(kusd + 0x18) = (u32)(ft >> 32); *(u32 *)(kusd + 0x1c) = (u32)(ft >> 32); }

    /* PEB, TEB, params */
    wow64 = exe_pe.machine == 0x14c;
    teb = wow64 ? wow_low(0x4000) : (teb = ntk_teb_alloc()) ? teb : mmap(0, 0x4000, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);   /* WoW64: TEB32 at teb+0x2000 must be 32-bit addressable */
    peb = mmap(0, 0x2000, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    resv_add((u64)teb, 0x4000); resv_add((u64)peb, 0x2000);
    u8 *params = mmap(0, 0x10000, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    resv_add((u64)params, 0x10000);
    u8 *pool = params + 0x800; u32 poff = 0;
    char dir[512], cmdline[1024]; snprintf(dir, sizeof dir, "C:\\windows\\system32\\");
    { const char *cw = getenv("NT_CWD"); if (cw && *cw) snprintf(dir, sizeof dir, "%s%s", cw, cw[strlen(cw) - 1] == '\\' ? "" : "\\"); }   /* NT_CWD=D:\\Game sets the initial current directory */
    { const char *ip0 = ntpath + (strncmp(ntpath, "\\??\\", 4) ? 0 : 4); snprintf(cmdline, sizeof cmdline, strchr(ip0, ' ') ? "\"%s\"" : "%s", ip0); }   /* quoted like CreateProcess callers do: Qt read argv[0]="C:\Program" */
    for (int i = 3; i < argc; i++) { strcat(cmdline, " "); strcat(cmdline, argv[i]); }
    char imgpath[512]; snprintf(imgpath, sizeof imgpath, "%s", ntpath + (strncmp(ntpath, "\\??\\", 4) ? 0 : 4));
    *(u32 *)(params + 0) = 0x10000; *(u32 *)(params + 4) = 0x10000; *(u32 *)(params + 8) = 1; /* NORMALIZED */
    int hi = h_alloc(H_FILE); htab[hi].fd = 0; int ho = h_alloc(H_FILE); htab[ho].fd = 1; int he = h_alloc(H_FILE); htab[he].fd = 2;
    h_share(&htab[hi]); h_share(&htab[ho]); h_share(&htab[he]);
    htab[hi].inherit = htab[ho].inherit = htab[he].inherit = 1;  /* std handles came from the host shell: inheritable (sandbox puts them in PROC_THREAD_ATTRIBUTE_HANDLE_LIST, kernel32 rejects non-inheritable ones with error 87) */
    { const char *il = getenv("NT_INHERIT"); /* handles inherited from the parent: "<handle index>:<host fd>," */
      while (il && *il) { int idx = 0, fd = 0, ty = H_FILE, sa = 0; unsigned long ss = 0; unsigned at = 0; int fl = 0; unsigned ga = 0; unsigned long ns = 0; char *e; idx = strtol(il, &e, 10); if (*e != ':') break; fd = strtol(e + 1, &e, 10);
          if (*e == ':') { ty = strtol(e + 1, &e, 10); if (*e == ':') { ss = strtoul(e + 1, &e, 10); if (*e == ':') { sa = strtol(e + 1, &e, 10); if (*e == ':') { at = strtoul(e + 1, &e, 10); if (*e == ':') { fl = strtol(e + 1, &e, 10); if (*e == ':') { ga = strtoul(e + 1, &e, 10); if (*e == ':') ns = strtoul(e + 1, &e, 10); } } } } } }
          if (getenv("NT_PROCLOG")) fprintf(stderr, "[proc %d] inherited handle %#lx type=%ld fd=%d%s\n", (int)getpid(), (long)idx * 4, (long)ty, fd, idx > 3 && idx < INJ_BASE && htab[idx].type == H_NONE ? "" : " (NOT installed)");
          if (idx > 3 && idx < INJ_BASE && htab[idx].type == H_NONE) { if (idx >= h_top) h_top = idx + 1; h_share(&htab[idx]); htab[idx].type = ty; htab[idx].fd = fd; htab[idx].inherit = 1; htab[idx].secsize = ss; htab[idx].secanon = sa; htab[idx].attrs = at; htab[idx].async = fl & 1; htab[idx].gaccv = (fl >> 2) & 1; htab[idx].nodacl = (fl >> 3) & 1; htab[idx].gacc = ga; if (fl & 2) snprintf(htab[idx].path, sizeof htab[idx].path, "\\Device\\NamedPipe\\inherited");
              if (ty == H_PROCESS) { htab[idx].pid = (int)ss; htab[idx].ctl = -1; htab[idx].exit_status = 0x103; htab[idx].secsize = 0; }
              if (sync_type(ty)) { u8 *b = mmap(0, 4096, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
                  if (b == MAP_FAILED) { close(fd); htab[idx].type = H_NONE; }
                  else { if (ty == H_EVENT) htab[idx].base = b; else if (ty == H_SEMA) htab[idx].ss = (struct sstate *)b; else { htab[idx].ms = (struct mstate *)b; htab[idx].signaled = 1; }
                      htab[idx].nsid = ns; ns_hold(&htab[idx]); } } }
          il = *e == ',' ? e + 1 : e; if (e == il && *il != ',') break; } unsetenv("NT_INHERIT"); }
    *(u64 *)(params + 0x20) = I2H(hi); *(u64 *)(params + 0x28) = I2H(ho); *(u64 *)(params + 0x30) = I2H(he);
    put_ustr(params + 0x38, pool, &poff, dir);
    { u16 curlen = *(u16 *)(params + 0x38); u16 *w = *(u16 **)(params + 0x38 + 8); /* a CurrentDirectory buffer of MAX_PATH: RtlSetCurrentDirectory_U fails with ERROR_FILENAME_EXCED_RANGE if the path does not fit */ u16 *big = (u16 *)(pool + poff); memcpy(big, w, curlen + 2); *(u16 *)(params + 0x38 + 2) = 520 * 2; *(u64 *)(params + 0x38 + 8) = (u64)big; poff += 520 * 2 + 4; }
    { /* DllPath as kernel32's BaseComputeProcessDllPath builds it: the application directory comes first (apps such as Firefox ship msvcp140/vcruntime140 next to the exe) */
      char dp[700]; const char *bs = strrchr(imgpath, '\\'); int dl = bs ? (int)(bs - imgpath) : 0;
      if (dl > 0 && !(dl == 19 && !strncasecmp(imgpath, "C:\\windows\\system32", 19))) snprintf(dp, sizeof dp, "%.*s;C:\\windows\\system32;C:\\windows", dl, imgpath);
      else snprintf(dp, sizeof dp, "C:\\windows\\system32;C:\\windows");
      put_ustr(params + 0x50, pool, &poff, dp); }
    put_ustr(params + 0x60, pool, &poff, imgpath);
    put_ustr(params + 0x70, pool, &poff, cmdline);
    put_ustr(params + 0xb0 + 0, pool, &poff, "WinSta0\\Default"); /* WindowTitle at 0xB0, DesktopInfo 0xC0 */
    put_ustr(params + 0xc0, pool, &poff, "WinSta0\\Default");
    put_ustr(params + 0xd0, pool, &poff, "");
    u8 *envp = pool + poff; char nproc_env[40]; snprintf(nproc_env, sizeof nproc_env, "NUMBER_OF_PROCESSORS=%ld", sysconf(_SC_NPROCESSORS_ONLN) > 0 ? sysconf(_SC_NPROCESSORS_ONLN) : 1);
    char cn[300] = "COMPUTERNAME="; { char hn[200]; gethostname(hn, sizeof hn); hn[199] = 0; for (char *q = hn; *q; q++) *q = toupper((unsigned char)*q); strncat(cn, hn, 250); }
    /* the environment a logged-on session would have (userinit/winlogon), as far as ntlayer's profile layout goes */
    const char *envs[] = { "ALLUSERSPROFILE=C:\\ProgramData", "APPDATA=C:\\Users\\Default\\AppData\\Roaming", cn, "ComSpec=C:\\windows\\system32\\cmd.exe", "CommonProgramFiles=C:\\Program Files\\Common Files",
        "HOMEDRIVE=C:", "HOMEPATH=\\Users\\Default", "LOCALAPPDATA=C:\\Users\\Default\\AppData\\Local", nproc_env, "OS=Windows_NT", "PATH=C:\\windows\\system32;C:\\windows",
        "PATHEXT=.COM;.EXE;.BAT;.CMD;.VBS;.JS;.WSF;.MSC", "PROCESSOR_ARCHITECTURE=AMD64", "ProgramData=C:\\ProgramData", "ProgramFiles=C:\\Program Files", "ProgramFiles(x86)=C:\\Program Files (x86)",
        "ProgramW6432=C:\\Program Files", "MESA_GLTHREAD=false", "MESA_SHADER_CACHE_DISABLE=true", "PUBLIC=C:\\Users\\Public", "SystemDrive=C:", "SystemRoot=C:\\windows", "TEMP=C:\\Users\\Default\\AppData\\Local\\Temp", "TMP=C:\\Users\\Default\\AppData\\Local\\Temp",
        "USERDOMAIN=LIBERNT", "USERNAME=Default", "USERPROFILE=C:\\Users\\Default", "windir=C:\\windows", NULL };
    u16 *ew = (u16 *)envp; for (int k = 0; envs[k]; k++) { for (const char *s = envs[k]; *s; s++) *ew++ = (u8)*s; *ew++ = 0; }
    /* DXVK reports an NVIDIA GPU as AMD 0x73df unless told not to, and games then pick AMD paths (WoW chose SM5). Report the real
       vendor, as Proton does. We ship no nvapi. A DXVK_CONFIG of the user's own replaces this one. */
    if (!getenv("NTENV_DXVK_CONFIG")) { for (const char *s = "DXVK_CONFIG=dxgi.hideNvidiaGpu = False"; *s; s++) *ew++ = (u8)*s; *ew++ = 0; }
    { extern char **environ; /* NTENV_X=Y on the host -> X=Y in the Windows environment (e.g. NTENV_MOZ_LOG=...) */
      for (char **e = environ; *e; e++) if (!strncmp(*e, "NTENV_", 6) && (u8 *)ew - envp < 0x6000) { for (const char *s = *e + 6; *s; s++) *ew++ = (u8)*s; *ew++ = 0; } }
    *ew++ = 0;
    *(u64 *)(params + 0x80) = (u64)envp; *(u64 *)(params + 0x3f0) = (u64)((u8 *)ew - envp);
    *(u64 *)(params + 0x3f0 - 0 + 0) = (u64)((u8 *)ew - envp);
    if (child_mode) {
        u32 hd[3]; if (read(ctl_fd, hd, sizeof hd) != sizeof hd) _exit(120);
        char imgbuf[600]; if (hd[0] > sizeof imgbuf || read(ctl_fd, imgbuf, hd[0]) != (ssize_t)hd[0]) _exit(121);
        memset(params, 0, 0x10000);
        for (u32 got = 0; got < hd[1];) { ssize_t n = read(ctl_fd, params + got, hd[1] - got); if (n <= 0) _exit(122); got += n; }
        u8 *envdst = params + 0x8000;
        for (u32 got = 0; got < hd[2];) { ssize_t n = read(ctl_fd, envdst + got, hd[2] - got); if (n <= 0) _exit(123); got += n; }
        *(u64 *)(params + 0x80) = (u64)envdst; *(u64 *)(params + 0x3f0) = hd[2];
        *(u32 *)(params + 0) = 0x10000;
        if (!(*(u32 *)(params + 8) & 1)) { static const u16 us[] = { 0x38, 0x50, 0x60, 0x70, 0xb0, 0xc0, 0xd0, 0xe0 }; /* rebase offsets from spawn_child */
            for (unsigned i = 0; i < sizeof us / sizeof us[0]; i++) { u64 *bp = (u64 *)(params + us[i] + 8); if (*bp && *bp < hd[1]) *bp += (u64)params; else if (*bp) { *bp = 0; *(u32 *)(params + us[i]) = 0; } }
            *(u32 *)(params + 8) |= 1; }
    }
    cef_browser_flags(params, child_mode ? (u16 *)(params + 0x7000) : (u16 *)(((u64)ew + 15) & ~15ull));   /* child: received params end below 0x7000 */
    /* A process that starts its own exe again (Teams' SlimCore module, Chromium's helpers) is one multi-process app, not a launcher
       starting a game: it keeps its parent's DXVK decision. Each process records its image in NT_PARENT_IMG for its children. */
    const char *pimg = getenv("NT_PARENT_IMG"); const char *self_img = ntpath + (strncmp(ntpath, "\\??\\", 4) ? 0 : 4);
    int same_img = child_mode && pimg && !strcasecmp(pimg, self_img);
    if (child_mode && !same_img && getenv("NT_DXVK_AUTO")) { unsetenv("NT_DXVK"); unsetenv("NT_DXVK_AUTO"); dxvk_on = -1; }   /* an auto decision is per image, not inherited */
    if (child_mode && !same_img && !getenv("NT_DXVK") && getenv("NT_GPU") && *getenv("NT_GPU") == '1' && !getenv("NT_DXVK_NOAUTO")) {
        /* A game started by a launcher inherits the launcher's environment: the manager sets NT_DXVK per app, and Battle.net (a CEF app)
           runs without it, so Wow.exe started from its Play button got wined3d over llvmpipe and only showed an empty error box.
           With NT_GPU=1 and NT_DXVK unset (an explicit NT_DXVK=0 is kept), a child process whose image is not a CEF app gets DXVK;
           the CEF test is the one above. NT_DXVK_NOAUTO=1 disables this. The image path is argv[2]: NtCreateProcess(Ex) children
           (ReactOS kernel32, cmd's start) receive an empty parameter block here and get theirs written by the parent later.
           Not for images under \Windows\ or a Battle.net dir (Agent, AgentHelper, BlizzardError, GameSessionMonitor): the Agent statically
           imports dxgi and enumerates adapters through WMI; with DXVK's dxgi it hung after start and Battle.net kept trying to wake it.
           The decision is marked NT_DXVK_AUTO and redone by each descendant (Wow started by the Agent decides for itself). */
        char ip[600], hp[1100]; snprintf(ip, sizeof ip, "%s", ntpath + (strncmp(ntpath, "\\??\\", 4) ? 0 : 4));
        if (strcasestr(ip, "\\Battle.net\\") || strcasestr(ip, "\\Battle.net.") || !strncasecmp(ip + (ip[0] && ip[1] == ':' ? 2 : 0), "\\windows\\", 9)) {
            if (trace || getenv("NT_CEFLOG")) fprintf(stderr, "[dxvk %d] child %s: launcher/system image, no auto DXVK\n", (int)getpid(), ip); ip[0] = 0; }
        { char *bs = strrchr(ip, '\\');
            if (bs) { *bs = 0; char stem[300]; snprintf(stem, sizeof stem, "%s", bs + 1); size_t sl = strlen(stem); if (sl > 4 && !strcasecmp(stem + sl - 4, ".exe")) stem[sl - 4] = 0;
                /* Chromium apps (icudtl.dat: Electron, Edge's WebView2 runtime) draw through ANGLE over d3d11; DXVK's d3d11 lacks the WinRT
                   interop exports they and their hosts import (Teams' SlimCore: CreateDirect3D11DeviceFromDXGIDevice). */
                if (!nt_to_host(ip, hp, sizeof hp) && !cef_dir_has_libcef(hp, stem) && !chromium_dir(hp)) { setenv("NT_DXVK", "1", 1); setenv("NT_DXVK_AUTO", "1", 1); dxvk_on = -1;
                    if (trace || getenv("NT_CEFLOG")) fprintf(stderr, "[dxvk %d] child %s\\%s.exe: NT_DXVK=1 (parent had none)\n", (int)getpid(), ip, stem); } } } }
    setenv("NT_PARENT_IMG", self_img, 1);

    *(u64 *)(peb + 0x10) = (u64)exe_pe.base; *(u64 *)(peb + 0x20) = (u64)params;
    /* NumberOfProcessors: the count GetSystemInfo and NUMBER_OF_PROCESSORS report (64 at most, as the affinity map). It was 1, and ntdll reads it to
       decide whether to spin at all: every critical section (and the heap lock) skipped spinning and slept on each contention, where Windows
       and Wine spin first - a contended lock ran at 60% of Proton's rate with 7 threads. */
    { long np = sysconf(_SC_NPROCESSORS_ONLN); *(u32 *)(peb + 0xb8) = (u32)(np < 1 ? 1 : np > 64 ? 64 : np); }
    *(u32 *)(peb + 0x118) = 10; *(u32 *)(peb + 0x11c) = 0; *(u16 *)(peb + 0x120) = (u16)os_build(); *(u32 *)(peb + 0x124) = 2;
    if (getenv("NT_SNAPS")) *(u32 *)(peb + 0xbc) = 0x2;
    /* PEB64 heap tunables (Windows' MmHeap* defaults, as the PEB32 gets below): HeapSegmentReserve, HeapSegmentCommit, HeapDeCommitTotalFreeThreshold,
       HeapDeCommitFreeBlockThreshold. They were 0: ntdll's RtlCreateHeap takes them from here, so every heap extension reserved just the request
       (+1 page) instead of 1 MB doubling to 16 MB, and every free decommitted. Wow's main heap ended up with thousands of tiny segments and its
       main thread spent ~85% in RtlpHeapSegmentFromAddress (a linear walk of the segment list on every free): the ~15 fps in game. */
    *(u64 *)(peb + 0xc8) = 0x100000; *(u64 *)(peb + 0xd0) = 0x2000; *(u64 *)(peb + 0xd8) = 0x10000; *(u64 *)(peb + 0xe0) = 0x1000;
    u64 sz;
    char p1[1100];
    resolve_ci(sysroot, "c/windows/system32/c_1252.nls", p1, sizeof p1); *(i64 *)(peb + 0xc0) = -(i64)2592000 * 10000000;   /* PEB.CriticalSectionTimeout: 30 days like Windows (a zero here makes every contended critical section time out at once) */
    *(u64 *)(peb + 0xa0) = (u64)load_file(p1, &sz);
    resolve_ci(sysroot, "c/windows/system32/c_437.nls", p1, sizeof p1); *(u64 *)(peb + 0xa8) = (u64)load_file(p1, &sz);
    resolve_ci(sysroot, "c/windows/system32/l_intl.nls", p1, sizeof p1); *(u64 *)(peb + 0xb0) = (u64)load_file(p1, &sz);
    *(u32 *)(peb + 0xe8) = 0; *(u32 *)(peb + 0xec) = 0x80; *(u64 *)(peb + 0xf0) = (u64)(peb + 0x800);

    *(u16 *)(teb + 0x1258) = 0; *(u16 *)(teb + 0x125a) = 522; *(u64 *)(teb + 0x1260) = (u64)(teb + 0x1268);
    *(u64 *)(teb + 0x30) = (u64)teb; *(u64 *)(teb + 0x60) = (u64)peb;
    *(u64 *)(teb + 0x40) = NTID(getpid()); *(u64 *)(teb + 0x48) = NTID(syscall(SYS_gettid));
    u64 sp0; __asm__ volatile("mov %%rsp, %0" : "=r"(sp0));
    /* The NT main thread gets its own stack in low user space: win32k's ProbeForRead/Write reject anything above MmUserProbeAddress
       and the Linux process stack lives at the very top of the address space. */
    { u64 ssz = 16 << 20; u8 *ns = mmap(0, ssz, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0); if (ns == MAP_FAILED) { perror("nt stack"); return 1; } resv_add((u64)ns, ssz);
      *(u64 *)(teb + 0x08) = (u64)ns + ssz; *(u64 *)(teb + 0x10) = (u64)ns; *(u64 *)(teb + 0x1478) = (u64)ns; stkz_arm((u64)ns, (u64)ns + ssz); (void)sp0; if (getenv("NT_VMLOG")) fprintf(stderr, "[vm] main stack %p..%p\n", ns, ns + ssz); }
    if (syscall(SYS_arch_prctl, ARCH_SET_GS, teb)) { perror("ARCH_SET_GS"); return 1; }

    static char sysstk[16 << 20] __attribute__((aligned(4096)));   /* the lowest page is a guard: below it lies the rest of .bss */
    mprotect(sysstk, 0x1000, PROT_NONE); stack_t sst = { sysstk + 0x1000, SS_AUTODISARM, sizeof sysstk - 0x1000 }; sigaltstack(&sst, NULL); alt_lo = (unsigned long)sysstk + 0x1000; alt_hi = (unsigned long)sysstk + sizeof sysstk; nt_dtop = (alt_lo + 0x80000) & ~0xfull;
#ifdef NT_VKD
    vkd_thread_init();
#endif
    nt_handlers[SIGSYS] = sigsys_handler; nt_handlers[SIGSEGV] = sigsegv_handler; nt_handlers[SIGILL] = sigsegv_handler; nt_handlers[SIGTRAP] = sigsegv_handler; nt_handlers[SIGFPE] = sigsegv_handler; nt_handlers[SIGBUS] = sigsegv_handler; nt_handlers[SIGALRM] = sigalrm_handler;
    syscall(SYS_arch_prctl, ARCH_GET_FS, &nt_fs_base); nt_gs_base = (u64)teb; nt_tmap_self((u64)teb, 0);
    struct ksigaction ka = { nt_sig_entry, SA_SIGINFO | SA_NODEFER | SA_ONSTACK | 0x04000000, nt_restorer, 0 };
    syscall(SYS_rt_sigaction, SIGSYS, &ka, NULL, 8);
    { struct ksigaction kw = { nt_sig_entry, SA_SIGINFO | SA_ONSTACK | 0x04000000, nt_restorer, 0 }; syscall(SYS_rt_sigaction, SIGALRM, &kw, NULL, 8); { struct ksigaction ku = { ut_dump_handler, SA_SIGINFO | SA_ONSTACK | SA_RESTART | 0x04000000, nt_restorer, 0 }; syscall(SYS_rt_sigaction, SIGUSR2, &ku, NULL, 8); } { struct sigevent se = { 0 }; se.sigev_notify = SIGEV_SIGNAL; se.sigev_signo = SIGTERM; nt_term_timer_ok = !timer_create(CLOCK_MONOTONIC, &se, &nt_term_timer);
      nt_handlers[SIGTERM] = nt_term_handler; syscall(SYS_rt_sigaction, SIGTERM, &kw, NULL, 8); } if (getenv("NT_WATCHDOG")) alarm(atoi(getenv("NT_WATCHDOG"))); }
    mod_note((u64)ntdll_img, ntdll_pe.size, "ntdll.dll"); mod_note((u64)exe_pe.base, exe_pe.size, "exe");
    { struct ksigaction kb = { nt_sig_entry, SA_SIGINFO | SA_NODEFER | SA_ONSTACK | 0x04000000, nt_restorer, 0 }; syscall(SYS_rt_sigaction, SIGSEGV, &kb, NULL, 8); syscall(SYS_rt_sigaction, SIGTRAP, &kb, NULL, 8); syscall(SYS_rt_sigaction, SIGFPE, &kb, NULL, 8); syscall(SYS_rt_sigaction, SIGILL, &kb, NULL, 8); syscall(SYS_rt_sigaction, SIGBUS, &kb, NULL, 8); }
    if (prctl(PR_SET_SYSCALL_USER_DISPATCH, PR_SYS_DISPATCH_ON, (unsigned long)&__executable_start, (unsigned long)((char *)&etext - (char *)&__executable_start), &sud_selector)) { perror("SUD"); return 1; }
#ifdef NT_VKD
    hostsys_init();
    if (getenv("NT_HOSTSYS_SELFTEST")) hostsys_selftest();
#endif

    if (getenv("NT_PROF")) prof_start();
    /* initial context: RtlUserThreadStart(entry, peb) */
    u8 *ctx = mmap(0, 0x1000, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0); resv_add((u64)ctx, 0x1000);
    u64 *ustart = find_export(ntdll_img, "RtlUserThreadStart");
    *(u32 *)(ctx + 0x30) = 0x10000f; /* CONTEXT_FULL-ish */
    *(u64 *)(ctx + 0x80) = (u64)(exe_pe.base + exe_pe.entry);
    *(u64 *)(ctx + 0x88) = (u64)peb;
    *(u64 *)(ctx + 0xf8) = (u64)ustart;
    u64 usp = (*(u64 *)(teb + 0x08) - 0x1000) & ~0xfull; usp -= 0x28; *(u64 *)(ctx + 0x98) = usp; *(u64 *)usp = 0;
    *(u32 *)(ctx + 0x34) = 0x1f80;
    void (*MS thunk)(void *, void *) = find_export(ntdll_img, "LdrInitializeThunk");
    fprintf(stderr, "calling LdrInitializeThunk(%p) = %p, RtlUserThreadStart=%p\n", ctx, (void *)thunk, (void *)ustart);
    w64_arm();
    if (child_mode) {
        if (wow64 && !peb32) peb32 = wow_low(0x1000);
        struct hello_msg hello = { (u64)peb, (u64)teb, (u64)params, (u32)NTID(getpid()), (u32)NTID(syscall(SYS_gettid)), (u64)peb32 };
        write(ctl_fd, &hello, sizeof hello);
        for (;;) {
            char cmdc; if (read(ctl_fd, &cmdc, 1) != 1) _exit(124);
            if (cmdc == 'R') break;
            if (cmdc == 'A' || cmdc == 'F' || cmdc == 'P') {
                struct { u64 base, size; u32 a, b; u64 zb; } __attribute__((packed)) q; if (read(ctl_fd, &q, sizeof q) != sizeof q) _exit(125);
                /* the caller's ZeroBits: a 32-bit parent (through the wow64 thunk) truncates the returned address, so a native child must allocate low.
                   A WoW64 child already keeps unplaced allocations below 2GB (4GB if large-address-aware). */
                if (cmdc == 'A' && !wow64 && !q.base) vm_limit = zero_bits_limit(q.zb);
                u32 old = 0; NTSTATUS st = vm_op(cmdc, &q.base, &q.size, q.a, q.b, &old); vm_limit = 0;
                struct { i32 st; u64 base, size; u32 old; } __attribute__((packed)) rep = { st, q.base, q.size, old };
                write(ctl_fd, &rep, sizeof rep);
            } else if (cmdc == 'L') {
                u64 a; if (read(ctl_fd, &a, sizeof a) != sizeof a) _exit(125); shadow_peb32 = (u8 *)a;
            } else if (cmdc == 'C') {
                u8 itcb[0x28]; for (u32 got = 0; got < 0x4d0;) { ssize_t n = read(ctl_fd, ctx + got, 0x4d0 - got); if (n <= 0) _exit(126); got += n; }
                for (u32 got = 0; got < 0x28;) { ssize_t n = read(ctl_fd, itcb + got, 0x28 - got); if (n <= 0) _exit(126); got += n; }
                *(u64 *)(teb + 0x08) = *(u64 *)(itcb + 0x10); *(u64 *)(teb + 0x10) = *(u64 *)(itcb + (*(u64 *)(itcb + 0x20) ? 0x20 : 0x18));   /* whole reservation: see ut_create */
                if (!wow64) stkz_arm(*(u64 *)(teb + 0x10), *(u64 *)(teb + 0x08));
                if (getenv("NT_DBGCHILD")) fprintf(stderr, "[child] ctx rip=%#lx rsp=%#lx rcx=%#lx rdx=%#lx itcb: base=%#lx limit=%#lx alloc=%#lx\n", *(u64 *)(ctx + 0xf8), *(u64 *)(ctx + 0x98), *(u64 *)(ctx + 0x80), *(u64 *)(ctx + 0x88), *(u64 *)(itcb + 0x10), *(u64 *)(itcb + 0x18), *(u64 *)(itcb + 0x20));
            }
        }
    }
    if (child_mode && wow64 && peb32) child_params_from32(params, *(u32 *)(peb32 + 0x10));
    if (child_mode && !wow64 && shadow_peb32) child_params_from32(params, *(u32 *)(shadow_peb32 + 0x10));   /* native child of a 32-bit parent */
    if (child_mode && (wow64 ? peb32 && *(u32 *)(peb32 + 0x10) : shadow_peb32 != NULL) && cef_browser_flags(params, (u16 *)(params + 0x7000)) && wow64) {
        /* NtCreateProcess(Ex) child of a 32-bit parent: its command line only exists once the parent's PARAMS32 has been converted above,
           so the CEF test at init saw nothing (Battle.net Launcher -> Battle.net.exe with a non-WoW64-runtime kernel32). A WoW64 child's
           GetCommandLineW reads the 32-bit block, so point its CommandLine at a low copy too (an offset when the block is unnormalized). */
        u8 *q = (u8 *)(u64)*(u32 *)(peb32 + 0x10); u16 cl = *(u16 *)(params + 0x70); u16 *c32 = wow_low(cl + 2u);
        memcpy(c32, *(u16 **)(params + 0x78), cl); c32[cl / 2] = 0;
        *(u16 *)(q + 0x40) = cl; *(u16 *)(q + 0x42) = cl + 2; *(u32 *)(q + 0x44) = (*(u32 *)(q + 8) & 1) ? (u32)(u64)c32 : (u32)((u64)c32 - (u64)q);
    }
    if (child_mode) { u8 *pp = *(u8 **)(peb + 0x20); if (pp) { i64 chv = *(i64 *)(pp + 0x10); if (chv >= -4 && chv <= -1) *(u64 *)(pp + 0x10) = 0; if (getenv("NT_DBGCHILD")) { u16 *e = *(u16 **)(pp + 0x80); fprintf(stderr, "[child] params=%p flags=%#x env=%p envsize=%#lx first=%c%c%c\n", pp, *(u32 *)(pp + 8), e, *(u64 *)(pp + 0x3f0), e ? e[0] : '?', e ? e[1] : '?', e ? e[2] : '?'); } } }
    if (wow64) wow_main_setup(ctx);
    share_server_start();
    ntk_threads_register_main(); nt_baton_leave(1);   /* main owns the baton from registration on; guest user code runs without it */
    sud_selector = BLOCK;
    { u64 top = (*(u64 *)(teb + 0x08) - 0x100) & ~0xfull; void *fnp = (void *)thunk; u64 fs32 = wow64 ? 0x63 : 0;
      /* WoW64: fs must already hold the 32-bit TLS selector here, BTCpuProcessInit records it via RtlCaptureContext (wow64cpu fs32_sel) */
      __asm__ volatile("test %%rsi, %%rsi\n\tjz 1f\n\tmov %%esi, %%fs\n1:\n\tmov %%rsp, %%r12\n\tmov %0, %%rsp\n\tcall *%%rax\n\tmov %%r12, %%rsp" :: "r"(top), "a"(fnp), "c"((u64)ctx), "d"((u64)ntdll_img), "S"(fs32) : "r12", "r8", "r9", "r10", "r11", "memory", "cc"); }
    syscall(SYS_arch_prctl, ARCH_SET_FS, nt_fs_base); sud_selector = ALLOW; nt_baton_enter();
    fprintf(stderr, "LdrInitializeThunk returned\n");
    return 0;
}
