#define _GNU_SOURCE
#include <sys/time.h>
#include <sys/personality.h>
#include <stdio.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <signal.h>
/* signal handlers re-enter from 32-bit code during WoW64 callbacks (rsp off the altstack): without autodisarm the kernel would put that frame at the altstack top, over the live outer handler */
#ifndef SS_AUTODISARM
#define SS_AUTODISARM (1U << 31)
#endif
static __thread unsigned long alt_lo, alt_hi;   /* this thread's sigaltstack (SS_AUTODISARM hides it from sigaltstack(NULL) inside handlers) */
#include <unistd.h>
#include <fcntl.h>
#include <errno.h>
#include <dirent.h>
#include <fnmatch.h>
#include <poll.h>
#include <sys/wait.h>
#include <sys/socket.h>
#include <netinet/in.h>
#include <arpa/inet.h>
#include <sys/uio.h>
#include <sys/statvfs.h>
#include <strings.h>
#include <time.h>
#include <ucontext.h>
#include <sys/mman.h>
#include <sys/prctl.h>
#include <sys/ioctl.h>
#include <sys/syscall.h>
#include <sys/stat.h>
#include <sys/random.h>
#include <asm/prctl.h>
#include <ctype.h>
#include <pthread.h>

#define PR_SET_SYSCALL_USER_DISPATCH 59
#define PR_SYS_DISPATCH_ON 1
#define MS __attribute__((ms_abi))
typedef uint64_t u64; typedef uint32_t u32; typedef uint16_t u16; typedef uint8_t u8;
typedef int32_t NTSTATUS; typedef int64_t *i64p; typedef int32_t *i32p;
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
static void ntk_fb_dump(void);
static u8 **w32k_img_p;
static const char *sysroot;
static int trace = 1;
static __thread volatile char sud_selector;   /* per thread: each thread arms SUD on its own copy (guest code runs in parallel; see ntk_baton) */
#define ALLOW 0
#define BLOCK 1

/* ---------------- syscall names ---------------- */
static void excall_dump(void);
static const char *sysnames[8192];
static u32 sysnum_max;

#define RESV_MAX 32768
struct resv { u64 base, size; int view; };   /* view: created by NtMapViewOfSection (data/pagefile section), so NtUnmapViewOfSection really unmaps it */
static struct resv resvs[RESV_MAX]; static int nresv;
static void resv_add(u64 b, u64 sz) { for (int i = 0; i < nresv; i++) if (resvs[i].base == b) { resvs[i].size = sz; return; } if (nresv < RESV_MAX) { int j = nresv++; resvs[j].base = b; resvs[j].size = sz; resvs[j].view = 0; } }
static void resv_add_view(u64 b, u64 sz) { resv_add(b, sz); for (int i = nresv - 1; i >= 0; i--) if (resvs[i].base == b) { resvs[i].view = 1; break; } }
static int resv_contains(u64 lo, u64 hi) { for (int i = 0; i < nresv; i++) if (lo >= resvs[i].base && hi <= resvs[i].base + resvs[i].size) return 1; return 0; }
static void resv_del(u64 b) { for (int i = 0; i < nresv; i++) if (resvs[i].base == b) { resvs[i] = resvs[--nresv]; return; } }

/* ---------------- low (below-4GB) placement for WoW64 ----------------
   The ADDR_COMPAT_LAYOUT re-exec makes mmap(NULL) hand out addresses near TASK_SIZE/3 (far above 4GB), so any allocation that must be
   reachable from 32-bit code (ZeroBits, MEM_EXTENDED_PARAMETER AddressRequirements, PE32 images, TEB32/PEB32/32-bit stacks) is placed
   by an explicit bottom-up gap search over /proc/self/maps, 64K aligned, then claimed with MAP_FIXED_NOREPLACE (retry on a race). */
static __thread u64 vm_limit;   /* exclusive upper bound for the next 'A' allocation without an address (0 = anywhere) */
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
    void *m = mmap((void *)(force_base ? force_base : pref), imgsz, PROT_READ | PROT_WRITE | PROT_EXEC,
                   MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED_NOREPLACE, -1, 0);
    if (m != (void *)(force_base ? force_base : pref)) {
        if (m != MAP_FAILED) munmap(m, imgsz);
        m = pe32 ? low_mmap(imgsz, 0x80000000ull, PROT_READ | PROT_WRITE | PROT_EXEC, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0)   /* 32-bit images live below 2GB */
                 : mmap(0, imgsz, PROT_READ | PROT_WRITE | PROT_EXEC, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
        if (m == MAP_FAILED) { munmap(file, st.st_size); return NULL; }
    }
    memcpy(m, file, hdrsz);
    u8 *sec = opt + optsz;
    for (int i = 0; i < nsec; i++, sec += 40) {
        u32 vsz = *(u32 *)(sec + 8), va = *(u32 *)(sec + 12), rsz = *(u32 *)(sec + 16), ro = *(u32 *)(sec + 20);
        if (ro && rsz) memcpy((u8 *)m + va, file + ro, rsz < vsz || !vsz ? rsz : vsz);
    }
    if (force_base) {
        u64 delta = (u64)m - pref;
        u32 rrva = *(u32 *)(opt + dd + 5 * 8), rsz = *(u32 *)(opt + dd + 5 * 8 + 4);
        u8 *p = (u8 *)m + rrva, *end = p + rsz;
        while (p < end) {
            u32 page = *(u32 *)p, blk = *(u32 *)(p + 4);
            if (!blk) break;
            for (u16 *e = (u16 *)(p + 8); (u8 *)e < p + blk; e++)
                if ((*e >> 12) == 10) *(u64 *)((u8 *)m + page + (*e & 0xfff)) += delta;
                else if ((*e >> 12) == 3) *(u32 *)((u8 *)m + page + (*e & 0xfff)) += (u32)delta;
            p += blk;
        }
        if (pe32) *(u32 *)((u8 *)m + (nt - file) + 24 + 28) = (u32)(u64)m;
        else *(u64 *)((u8 *)m + (nt - file) + 24 + 24) = (u64)m;
    }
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
    return m;
}
/* Apply per-section page protections like the NT memory manager does for SEC_IMAGE views. map_image leaves everything RWX;
   mozglue's patched BaseThreadInitThunk replaces any thread start routine whose page isn't exactly PAGE_EXECUTE_READ with a
   no-op, which silently killed every ntdll thread-pool worker (RtlpWorkerThreadProc) and hung msafd's nonblocking connect. */
static void img_secprot(u8 *m)
{
    u8 *nt = m + *(u32 *)(m + 0x3c), *opt = nt + 24, *sec = opt + *(u16 *)(nt + 20);
    u16 nsec = *(u16 *)(nt + 6); u32 hdrsz = *(u32 *)(opt + 60);
    mprotect(m, (hdrsz + 0xfff) & ~0xfffu, PROT_READ);
    for (int i = 0; i < nsec; i++, sec += 40) {
        u32 vsz = *(u32 *)(sec + 8), va = *(u32 *)(sec + 12), rsz = *(u32 *)(sec + 16), ch = *(u32 *)(sec + 36);
        u32 sz = vsz ? vsz : rsz; if (!sz || (va & 0xfff)) continue;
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
static u64 mut_me(void) { u64 t; __asm__ volatile("movq %%gs:0x48, %0" : "=r"(t)); return (u64)getpid() << 32 | (u32)t; }
struct handle { int type; int fd; char path[512]; u32 attrs; u8 *base; struct pe pe; int signaled; char **dnames; int dn, dpos; char dpat[260]; int dstarted; int pid, ctl, exited; u32 exit_status; u64 child_peb; int inherit; int delete_on_close; u64 secsize; int secanon; int *sigp; int async; u64 iocp, iocp_key; int imptoken; int fdsock; struct mstate *ms; void *rk_hive; u32 rk_cell, rk_gen; };
#define MAXH 32768
#define INJ_BASE 24576  /* handle indices >= INJ_BASE are chosen by a parent that duplicates an object into this process (see inject_handle) */
#define H_RESV 15       /* injected slot reserved by the parent (written into this process's htab with process_vm_writev) until its inj_msg is drained */
static int fdsock_in = -1;  /* child side of the parent's fd-passing socket */
static void drain_injected(void);
static void stackon_dump(const u8 *buf, u32 len);
static struct handle htab[MAXH];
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
        memset((char *)&htab[i] + sizeof(int), 0, sizeof htab[i] - sizeof(int)); htab[i].fd = -1; h_cur = i + 1;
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
static struct handle *h_get(u64 h)
{
    if (h == (u64)-1) { return &htab[MAXH - 1]; }
    if (h == (u64)-2) { return &htab[MAXH - 2]; }
    int i = H2I(h); if (i >= INJ_BASE && i < MAXH - 2 && (htab[i].type == H_NONE || htab[i].type == H_RESV) && fdsock_in >= 0) drain_injected();
    if (i <= 0 || i >= MAXH - 2 || htab[i].type == H_NONE || htab[i].type == H_RESV) return NULL; return &htab[i];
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
        char probe[1400]; snprintf(probe, sizeof probe, "%s/%s", cur, tok);
        struct stat st;
        if (stat(probe, &st) == 0) { snprintf(cur, sizeof cur, "%s", probe); continue; }
        DIR *d = opendir(cur); int found = 0;
        if (d) { struct dirent *e; while ((e = readdir(d))) if (!strcasecmp(e->d_name, tok)) { char t2[1024]; snprintf(t2, sizeof t2, "%s/%s", cur, e->d_name); snprintf(cur, sizeof cur, "%s", t2); found = 1; break; } closedir(d); }
        if (!found) { snprintf(out, outsz, "%s/%s", cur, tok); return -1; }
    }
    snprintf(out, outsz, "%s", cur);
    return 0;
}

/* NT_DXVK=1 (opt-in, ours): C:\Windows\system32\<x>.dll and SysWOW64\<x>.dll resolve to <sysroot>/dxvk/{x64,i386}/<x>.dll when that file exists
   (mksysroot.py links Proton-GE's DXVK d3d9/dxgi/d3d11/d3d10core/d3d8 there). Unset: the wined3d DLLs in the image stay the default. */
static int dxvk_redirect(const char *rel, char *out, size_t outsz)
{
    static int on = -1; if (on < 0) { const char *e = getenv("NT_DXVK"); on = e && *e && strcmp(e, "0"); }
    if (!on) return 0;
    while (*rel == '\\' || *rel == '/') rel++;
    const char *arch = !strncasecmp(rel, "windows\\system32\\", 17) ? "x64" : !strncasecmp(rel, "windows\\syswow64\\", 17) ? "i386" : NULL;
    if (!arch || strpbrk(rel + 17, "\\/") || strlen(rel + 17) > 64) return 0;
    char f[80]; int i; for (i = 0; rel[17 + i]; i++) f[i] = tolower((unsigned char)rel[17 + i]); f[i] = 0;
    snprintf(out, outsz, "%s/dxvk/%s/%s", sysroot, arch, f);
    return access(out, F_OK) == 0;
}
static int nt_to_host(const char *nt, char *out, size_t outsz)
{
    char root[1024]; snprintf(root, sizeof root, "%s/c", sysroot);
    const char *p = nt;
    if (!strncmp(p, "\\??\\", 4)) p += 4;
    else if (!strncmp(p, "\\SystemRoot\\", 12)) { char t[1024]; snprintf(t, sizeof t, "windows\\%s", p + 12); if (dxvk_redirect(t, out, outsz)) return 0; return resolve_ci(root, t, out, outsz); }
    else if (!strncasecmp(p, "\\DosDevices\\", 12)) p += 12;
    if (p[0] && p[1] == ':') {   /* NT_DRIVE_<letter>=/host/dir maps another drive letter onto a host directory (C: stays the sysroot) */
        char ev[16]; snprintf(ev, sizeof ev, "NT_DRIVE_%c", p[0] >= 'a' && p[0] <= 'z' ? p[0] - 32 : p[0]);
        const char *hd = getenv(ev); if (hd && *hd && ev[9] != 'C') snprintf(root, sizeof root, "%s", hd);
        p += 2;
        if (!hd || !*hd || ev[9] == 'C') { if (dxvk_redirect(p, out, outsz)) return 0; }
    }
    return resolve_ci(root, p, out, outsz);
}

/* STATUS for a path that does not resolve: the leaf missing in an existing directory is OBJECT_NAME_NOT_FOUND, a missing directory on the way is OBJECT_PATH_NOT_FOUND */
static NTSTATUS nt_missing_status(const char *nt)
{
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
/* IOCTL_TCP_QUERY_INFORMATION_EX: in = TDIObjectID { TDIEntityID {entity, instance}; class; type; id } + context; returns bytes written or -1 */
static int tdi_query(const u8 *in, u32 il, u8 *out, u32 ol, u32 *need)
{
    if (!in || il < 20) return -1;
    u32 ent = *(u32 *)in, inst = *(u32 *)(in + 4), cls = *(u32 *)(in + 8), id = *(u32 *)(in + 16);
    u8 b[256]; u32 n = 0; memset(b, 0, sizeof b); net_init();
    if (cls == 0x100 && id == 0 && ent == 0) {   /* GENERIC ENTITY_LIST_ID: IF_ENTITY 0,1 + CL_NL_ENTITY 0,1 (iphlpapi pairs the Nth interface with the Nth IP entity) */
        u32 l[] = { 0x200, 0, 0x200, 1, 0x301, 0, 0x301, 1 }; memcpy(b, l, n = sizeof l);
    } else if (cls == 0x100 && id == 1) {        /* ENTITY_TYPE_ID: IF_MIB / CL_NL_IP; no AT (ARP) entities */
        if (ent == 0x200 && inst < 2) *(u32 *)b = 0x202; else if (ent == 0x301 && inst < 2) *(u32 *)b = 0x303; else return -1; n = 4;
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
    { NULL, NULL, 0, NULL }
};
static NTSTATUS ntk_load_gdi(u8 *info);

struct modrec { u64 base, size; char name[64]; };
static struct modrec mods[128]; static int nmods;
static void mod_note(u64 base, u64 size, const char *path) { if (nmods < 128) { mods[nmods].base = base; mods[nmods].size = size; snprintf(mods[nmods].name, 64, "%s", basename_of(path)); nmods++; } }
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
static u8 *peb, *kusd;
static u8 *peb32; static int wow64;   /* WoW64: 32-bit PEB (below 2GB) when the exe is PE32 i386 */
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
static int ctl_fd_parent_wait(struct handle *h, i64p tmo)
{
    if (h->exited) return 1;
    struct pollfd p = { h->ctl, POLLIN, 0 };
    int ms = -1; if (tmo && *tmo < 0) ms = (int)((u64)(-*tmo) / 10000); else if (tmo) ms = 0;
    int r = poll(&p, 1, ms); if (r <= 0) return 0;
    u32 st = 0; ssize_t n = read(h->ctl, &st, 4); h->exit_status = n == 4 ? st : 0xC0000005; h->exited = 1;
    int wst; waitpid(h->pid, &wst, WNOHANG); return 1;
}
static int *ev_sig(struct handle *h) { return h->base ? (int *)(h->base + 4) : h->sigp ? h->sigp : &h->signaled; }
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
static const char *self_exe = "/proc/self/exe";

struct inj_msg { int idx, type; u64 secsize; int secanon; u32 attrs; int inherit; int async; char path[256]; };
static void drain_injected(void)
{
    for (;;) {
        struct inj_msg m; char cb[CMSG_SPACE(sizeof(int))]; struct iovec iv = { &m, sizeof m };
        struct msghdr mh = { 0 }; mh.msg_iov = &iv; mh.msg_iovlen = 1; mh.msg_control = cb; mh.msg_controllen = sizeof cb;
        ssize_t n = recvmsg(fdsock_in, &mh, MSG_DONTWAIT); if (n != (ssize_t)sizeof m) return;
        struct cmsghdr *c = CMSG_FIRSTHDR(&mh); int fd = -1; if (c && c->cmsg_type == SCM_RIGHTS) memcpy(&fd, CMSG_DATA(c), sizeof fd);
        if (m.idx < INJ_BASE || m.idx >= MAXH - 2) { if (fd >= 0) close(fd); continue; }
        if (m.idx >= inj_top) inj_top = m.idx + 1;
        memset(&htab[m.idx], 0, sizeof htab[m.idx]); htab[m.idx].type = m.type; htab[m.idx].fd = fd; htab[m.idx].secsize = m.secsize; htab[m.idx].secanon = m.secanon;
        htab[m.idx].attrs = m.attrs; htab[m.idx].inherit = m.inherit; htab[m.idx].async = m.async; snprintf(htab[m.idx].path, sizeof htab[m.idx].path, "%s", m.path);
        /* events: signal state lives in a shared memfd page (ev_sig reads base+4); semaphores/mutants: fresh local object carrying the count */
        if (m.type == H_EVENT && fd >= 0) { void *b = mmap(0, 4096, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0); if (b != MAP_FAILED) htab[m.idx].base = b; }
        if (m.type == H_SEMA || m.type == H_MUTANT) htab[m.idx].signaled = (int)m.secsize;
        if (m.type == H_MUTANT) { void *b = fd >= 0 ? mmap(0, 4096, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0) : MAP_FAILED; htab[m.idx].ms = b != MAP_FAILED ? b : calloc(1, sizeof(struct mstate)); }
    }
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
    struct inj_msg m = { 0 }; m.idx = idx; m.type = src->type; m.secsize = src->secsize; m.secanon = src->secanon; m.attrs = src->attrs; m.inherit = 0; m.async = src->async;
    snprintf(m.path, sizeof m.path, "%s", src->path);
    if (src->type == H_SEMA || src->type == H_MUTANT) { struct handle *o = src->base ? &htab[(long)src->base - 1] : src; m.secsize = (u64)(u32)o->signaled; m.path[0] = 0; }
    char cb[CMSG_SPACE(sizeof(int))] = { 0 }; struct iovec iv = { &m, sizeof m };
    struct msghdr mh = { 0 }; mh.msg_iov = &iv; mh.msg_iovlen = 1;
    if (src->fd >= 0) { mh.msg_control = cb; mh.msg_controllen = sizeof cb;
        struct cmsghdr *c = CMSG_FIRSTHDR(&mh); c->cmsg_level = SOL_SOCKET; c->cmsg_type = SCM_RIGHTS; c->cmsg_len = CMSG_LEN(sizeof(int)); memcpy(CMSG_DATA(c), &src->fd, sizeof(int)); }
    if (sendmsg(proc->fdsock, &mh, 0) < 0) { int none = H_NONE; struct iovec l2 = { &none, sizeof none }, r2 = { &htab[idx].type, sizeof none }; process_vm_writev(proc->pid, &l2, 1, &r2, 1, 0); return 0; }
    return m.idx;
}
static int last_fdsock = -1;
struct hello_msg { u64 peb, teb, params; u32 pid, tid; };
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
    pid_t pid = fork();
    if (pid == 0) {
        /* fds 100/101 become the ctl and fd-passing sockets: move inherited handle fds (and the two sockets) out of those slots first */
        H_EACH(i, 4) if ((htab[i].type == H_FILE || htab[i].type == H_SECTION) && htab[i].inherit && (htab[i].fd == 100 || htab[i].fd == 101)) htab[i].fd = fcntl(htab[i].fd, F_DUPFD, 200);
        { int cs = fcntl(sp[1], F_DUPFD, 200), cf = fcntl(fp[1], F_DUPFD, 200); int tmp[3]; for (int i = 0; i < 3; i++) tmp[i] = sfd[i] >= 0 ? fcntl(sfd[i], F_DUPFD, 200) : -1;
          for (int i = 0; i < 3; i++) if (tmp[i] >= 0) dup2(tmp[i], i); dup2(cs, 100); dup2(cf, 101);
          for (int i = 0; i < 3; i++) if (tmp[i] >= 0) close(tmp[i]); close(cs); close(cf); }
        { char lst[4096]; int ln = 0; lst[0] = 0; int kf[600]; int nk = 0; kf[nk++] = 100; kf[nk++] = 101;
          H_EACH(i, 4) if ((htab[i].type == H_FILE || htab[i].type == H_SECTION) && htab[i].inherit && htab[i].fd > 2 && htab[i].fd != 100 && htab[i].fd != 101 && ln < (int)sizeof lst - 96 && nk < 600) { ln += snprintf(lst + ln, sizeof lst - ln, "%d:%d:%d:%lu:%d:%u:%d,", i, htab[i].fd, htab[i].type, (unsigned long)htab[i].secsize, htab[i].secanon, htab[i].attrs, (htab[i].async ? 1 : 0) | (!strncasecmp(htab[i].path, "\\Device\\NamedPipe", 16) ? 2 : 0)); kf[nk++] = htab[i].fd; }
          /* Close every other fd (NT handles are not inherited unless marked so). Only fds < 100 used to be closed, so each child kept copies of the
             parent's fds >= 102 -- including the server end of its own IPC pipe (a socketpair created before the fork). The child's read of its pipe
             then never saw EOF when the parent exited, and the child was left orphaned (it also kept other children's pipes alive). */
          for (int a = 1; a < nk; a++) for (int b = a; b > 0 && kf[b - 1] > kf[b]; b--) { int t = kf[b]; kf[b] = kf[b - 1]; kf[b - 1] = t; }
          { unsigned lo = 3; for (int a = 0; a < nk; a++) { if ((unsigned)kf[a] > lo) syscall(SYS_close_range, lo, (unsigned)kf[a] - 1, 0); if ((unsigned)kf[a] + 1 > lo) lo = (unsigned)kf[a] + 1; } syscall(SYS_close_range, lo, ~0u, 0); }
          if (ln) setenv("NT_INHERIT", lst, 1); }
        setenv("NT_CTL_FD", "100", 1); setenv("NT_CHILD", "1", 1);
        execl(self_exe, "ntlayer", sysroot, img, (char *)NULL); _exit(127);
    }
    close(sp[1]); close(fp[1]); last_fdsock = fp[0];
    u32 hd[3] = { (u32)strlen(img) + 1, plen, envsz };
    if (write(sp[0], hd, sizeof hd) < 0) return -1; write(sp[0], img, hd[0]);
    if (plen) write(sp[0], params, plen); if (envsz && envp) write(sp[0], envp, envsz);
    if (read(sp[0], hello, sizeof *hello) != sizeof *hello) { waitpid(pid, NULL, 0); close(sp[0]); return -1; }
    *ctl_out = sp[0]; *pid_out = pid; return 0;
}

static int child_mode;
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
        if (want) {
            u64 al = want & ~0xfffull; u64 end = (want + *psize + 0xfff) & ~0xfffull;
            int stt = range_state(al, end);
            if ((type & 0x2000 /*MEM_RESERVE*/) && stt != 0) return (NTSTATUS)0xC0000018;   /* reserving (also reserve+commit) over memory that is already reserved: STATUS_CONFLICTING_ADDRESSES (allocators such as LLVM's retry elsewhere) */
            if ((type & 0x1000) && stt == 1) { mprotect((void *)al, end - al, lp); *pbase = al; *psize = end - al; return ST_OK; }   /* commit of memory that is already mapped (reserve and commit are one mmap here) */
            if (resv_contains(al, end)) { if (type & 0x1000) { mprotect((void *)al, end - al, lp); *pbase = al; *psize = end - al; return ST_OK; } return (NTSTATUS)0xC0000018; }
            if (stt != 0) return (NTSTATUS)0xC0000018;
            void *m = mmap((void *)al, end - al, lp, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED_NOREPLACE, -1, 0); if (m == MAP_FAILED) return (NTSTATUS)0xC0000018;
            resv_add(al, end - al);
            *pbase = al; *psize = end - al; return ST_OK;
        }
        (void)type;
        u64 lim = vm_limit ? vm_limit : wow64 ? 0x80000000ull : 0;   /* WoW64: 32-bit code (and win32k user-data such as DC_ATTR read by 32-bit gdi32) truncates pointers, so all unplaced allocations stay below 2GB */
        void *m = lim ? low_mmap(size, lim, lp, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0) : mmap(NULL, size, lp, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
        if (m == MAP_FAILED) return ST_NO_MEMORY;
        resv_add((u64)m, size); *pbase = (u64)m; *psize = size; return ST_OK;
    }
    if (op == 'F') {
        /* Windows semantics: the range is [base rounded down, base+size rounded up); size 0 means "the whole region"
           (for MEM_RELEASE base must then be the allocation base). Decommitted pages become inaccessible and read as zero
           when committed again (DONTNEED + PROT_NONE on the private anonymous reservation; the 'A' commit path mprotects them back).
           A bare madvise(DONTNEED) used to leave them readable/writable and silently zero-filled. */
        u64 b = *pbase & ~0xfffull, e = (*pbase + *psize + 0xfff) & ~0xfffull; int ri = -1;
        for (int i = 0; i < nresv; i++) if (b >= resvs[i].base && b < resvs[i].base + resvs[i].size) { ri = i; break; }
        if (a1 & 0x8000) {
            if (!*psize) {
                if (ri >= 0 && resvs[ri].base != b) return (NTSTATUS)0xC000009F;   /* STATUS_FREE_VM_NOT_AT_BASE */
                if (ri < 0) { if (range_state(b, b + 0x1000) == 0) return (NTSTATUS)0xC00000A0; e = b; }   /* STATUS_MEMORY_NOT_ALLOCATED; untracked mappings (views, images) are left alone */
                else e = b + resvs[ri].size;
            }
            if (e > b) { munmap((void *)b, e - b); if (b < 0x100000000ull) low_freed(b); }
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

static void ntk_kick(const void *a);   /* ntk.inc: wake the sleeping waiters watching a signal word */
static void ntk_kick_poller(void);
#include "console.inc"
#include "inputdev.inc"
#include "regcm.inc"      /* registry: LiberNT's cmlib hive engine (third_party/libernt-cmlib) + NekoNT handle/syscall glue */
#include "audiodev.inc"
/* Anonymous/named pipes (CreatePipe uses \Device\NamedPipe\Win32Pipes.*): host pipe()/socketpair() pairs keyed by name */
struct npipe { char name[256]; int cfd; unsigned seq; };
#define NPIPE_MAX 512
static unsigned npipe_seq;
static int pipetrace = -1;
#define PTR(...) do { if (pipetrace < 0) pipetrace = getenv("NT_PIPETRACE") != NULL; if (pipetrace) { char _b[400]; int _n = snprintf(_b, sizeof _b, "[pt %d/%ld] ", getpid(), syscall(SYS_gettid)); _n += snprintf(_b + _n, sizeof _b - _n, __VA_ARGS__); write(2, _b, _n); } } while (0)
static struct npipe npipes[NPIPE_MAX];
static NTSTATUS npipe_create(u64 *ph, u32 access, const char *name, int inh)
{
    int rd = access & (0x80000000u | 0x1 | 0x20000000u | 0x10000000u), wr = access & (0x40000000u | 0x2 | 0x20000000u | 0x10000000u), s, cl;
    int fds[2];
    if (rd && wr) { if (socketpair(AF_UNIX, SOCK_STREAM, 0, fds)) return ST_NO_MEMORY; s = fds[0]; cl = fds[1]; }
    else { if (pipe(fds)) return ST_NO_MEMORY; if (wr && !rd) { s = fds[1]; cl = fds[0]; } else { s = fds[0]; cl = fds[1]; } }
    /* servers (e.g. RPC/OLE lrpc) may stack many listening instances of one name that no client ever opens:
       keep at most 8 unopened instances per name, recycling the oldest, so they cannot exhaust the table */
    int slot = -1, same = 0, old = -1;
    for (int i = 0; i < NPIPE_MAX; i++) { if (!npipes[i].name[0]) { if (slot < 0) slot = i; } else if (!strcasecmp(npipes[i].name, name)) { same++; if (old < 0 || npipes[i].seq < npipes[old].seq) old = i; } }
    if (old >= 0 && (same >= 8 || slot < 0)) { close(npipes[old].cfd); npipes[old].name[0] = 0; slot = old; }
    if (slot < 0) { close(s); close(cl); return ST_NO_MEMORY; }
    snprintf(npipes[slot].name, sizeof npipes[slot].name, "%s", name); npipes[slot].cfd = cl; npipes[slot].seq = ++npipe_seq;
    int i = h_alloc(H_FILE); htab[i].fd = s; htab[i].inherit = inh; snprintf(htab[i].path, sizeof htab[i].path, "%s", name); *ph = I2H(i); return 0;
}
static int npipe_open(const char *name, u64 *ph, int inh)
{
    for (int i = 0; i < NPIPE_MAX; i++) if (npipes[i].name[0] && !strcasecmp(npipes[i].name, name)) { int h = h_alloc(H_FILE); htab[h].inherit = inh; htab[h].fd = npipes[i].cfd; snprintf(htab[h].path, sizeof htab[h].path, "%s", name); npipes[i].name[0] = 0; *ph = I2H(h); return 1; }
    return 0;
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
static void ut_sleep_bo(i64 *bo, int timed, i64 deadline, i64 cap);
static void pio_complete(struct handle *h, u64 evt, u64 ctx, NTSTATUS st, u64 info);
static NTSTATUS afd_create(u64 *ph, const u8 *ea, u32 ealen, u64 iosb);
static NTSTATUS afd_ioctl(struct handle *h, u64 evt, u64 apc, u64 ctx, u64 iosb, u32 code, u8 *in, u32 il, u8 *out, u32 ol);
static int afd_isafd(struct handle *h);
static void afd_cancel(struct handle *h);
static void afd_poll(void);
static int pio_queue(struct handle *h, u64 evt, u64 ctx, u64 iosb, u8 *buf, u32 len);
static int pio_cancel(struct handle *h, u64 iosb);
static NTSTATUS ut_syscall(const char *name, struct sc *c, int *handled);
static int mut_owner_dead(u64 o); static NTSTATUS mut_release(struct handle *h, u32 *prev);
static void ut_preempt(void);
static int ut_alive;
static __thread u64 user_sb, user_sl;   /* the NT thread's own TEB StackBase/StackLimit (the handler swaps in the altstack) */
static u64 nt_time(struct timespec ts) { return ((u64)ts.tv_sec + 11644473600ull) * 10000000ull + ts.tv_nsec / 100; }
static u32 nt_file_attrs(const struct stat *st) { u32 a = S_ISDIR(st->st_mode) ? 0x10 : 0x80; if (!(st->st_mode & 0200)) a = (a & ~0x80u) | 1; if (a & 0x1 && !(a & 0x10)) a |= 0; return a; }
static NTSTATUS do_syscall(const char *name, struct sc *c, ucontext_t *uc)
{
    greg_t *r = uc->uc_mcontext.gregs;
#define IS(n) (!strcmp(name, n))
    { int th; NTSTATUS ts = ut_syscall(name, c, &th); if (th) return ts; }
    { static int ht = -1; if (ht < 0) ht = getenv("NT_HTRACE") != NULL; if (ht && (IS("NtQueryObject") || IS("NtClose") || IS("NtDuplicateObject") || IS("NtQueryInformationProcess") || IS("NtQuerySystemInformation"))) { struct handle *hh = IS("NtDuplicateObject") ? h_get(c->a[1]) : IS("NtQueryObject") || IS("NtClose") ? h_get(c->a[0]) : NULL; fprintf(stderr, "[ht %d] %s(%#llx,%#llx,%#llx,%#llx) type=%d path=%.80s\n", getpid(), name, (unsigned long long)c->a[0], (unsigned long long)c->a[1], (unsigned long long)c->a[2], (unsigned long long)c->a[3], hh ? hh->type : -1, hh ? hh->path : ""); } }
    /* ObjectHandleFlagInformation (class 4) = {BOOLEAN Inherit, ProtectFromClose}: kernelbase SetHandleInformation does Query+Set;
       a failing query made the sandbox broker's AddHandleToShare PCHECK -> MOZ_CRASH in the Firefox browser process. */
    if (IS("NtQueryObject") && (u32)c->a[1] == 1) { /* ObjectNameInformation: UNICODE_STRING then chars; files report \Device\HarddiskVolume1\path */
        struct handle *h = h_get(c->a[0]); u8 *b = (u8 *)c->a[2]; u32 len = (u32)c->a[3]; if (!h) return ST_INVALID_HANDLE;
        if ((h->type != H_FILE && h->type != H_DIR) || h >= &htab[MAXH-2]) { /* other objects: their NT name if they have one, else an empty name (sandbox HandleCloserAgent queries every handle; failure = SBOX_FATAL_CLOSEHANDLES 7010) */
            const char *p = h < &htab[MAXH-2] && h->path[0] == '\\' ? h->path : ""; u32 n = strlen(p), need = 16 + n * 2 + 2; if (c->a[4]) *(u32 *)c->a[4] = need; if (len < need) return ST_INFO_LEN;
            *(u16 *)b = n * 2; *(u16 *)(b + 2) = n ? n * 2 + 2 : 0; *(u64 *)(b + 8) = n ? (u64)(b + 16) : 0; for (u32 i = 0; i < n; i++) ((u16 *)(b + 16))[i] = (u8)p[i]; ((u16 *)(b + 16))[n] = 0; return ST_OK; }
        const char *p = h->path; if (!strncmp(p, "\\??\\", 4)) p += 4; if (p[0] && p[1] == ':') p += 2; char full[640]; snprintf(full, sizeof full, "\\Device\\HarddiskVolume1%s", p); u32 n = strlen(full), need = 16 + n * 2 + 2;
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
    if (IS("NtQueryObject") && (u32)c->a[1] == 4) { struct handle *h = h_get(c->a[0]); u8 *b = (u8 *)c->a[2]; if (!h) return ST_INVALID_HANDLE; if (c->a[4]) *(u32 *)c->a[4] = 2; if ((u32)c->a[3] < 2) return ST_INFO_LEN; b[0] = h->inherit ? 1 : 0; b[1] = 0; return ST_OK; }
    if (IS("NtSetInformationObject") && (u32)c->a[1] == 4) { struct handle *h = h_get(c->a[0]); if (!h) return ST_INVALID_HANDLE; if ((u32)c->a[3] < 2) return ST_INFO_LEN; h->inherit = ((u8 *)c->a[2])[0] != 0; return ST_OK; }
    { int rh; NTSTATUS rs = reg_syscall(name, c->a, &rh); if (rh) return rs; }
    if (IS("NtClose")) { struct handle *h = h_get(A(0)); if (!h || h == &htab[MAXH-1] || h == &htab[MAXH-2]) { if (++hc_closebad % 50 == 1 && getenv("NT_HSTAT")) { int ix = H2I(A(0)); fprintf(stderr, "[hstat] closebad h=%#llx idx=%d type=%d tag=%s\n", (unsigned long long)A(0), ix, ix > 0 && ix < MAXH ? htab[ix].type : -1, ix > 0 && ix < MAXH && h_tag[ix] ? h_tag[ix] : "-"); } return ST_INVALID_HANDLE; } if (h->delete_on_close) { char dp[1100]; if (!nt_to_host(h->path, dp, sizeof dp)) { if (h->type == H_DIR) rmdir(dp); else unlink(dp); } h->delete_on_close = 0; } if (afd_isafd(h)) afd_cancel(h); if (h->type == H_FILE) pio_cancel(h, 0); if (h->fd >= 0) close(h->fd); h->type = H_NONE; return ST_OK; }
    if (IS("NtFsControlFile") && h_get(A(0)) && h_get(A(0))->type == H_FILE && !strncasecmp(h_get(A(0))->path, "\\Device\\NamedPipe", 16)) {
        u32 code = (u32)A(5); NTSTATUS r = ST_OK; u64 info = 0;
        if (code == 0x110008 && h_get(A(0))->async && strcasestr(h_get(A(0))->path, "\\lrpc\\")) return 0x103;  /* LRPC (OLE/COM) server: no cross-process client ever connects; leave the overlapped listen pending instead of faking a connection (rpcrt4 would spin creating instances/threads) */
        if (code == 0x110008) r = (NTSTATUS)0xC00000B2;               /* FSCTL_PIPE_LISTEN: client already connected (socketpair) */
        else if (code == 0x11400C) { if (A(8) && A(9) >= 24) memset((void *)A(8), 0, 24), info = 24; }   /* FSCTL_PIPE_PEEK: nothing buffered */
        else if (code == 0x110004 || code == 0x110018 || code == 0x11C017) r = ST_OK;  /* disconnect / wait / transceive */
        else { if (getenv("NT_UNIMPL")) fprintf(stderr, "[unimpl] pipe fsctl %#x\n", code); r = ST_OK; }
        if (A(4)) put_iosb(A(4), r, info);
        return r; }
    if (IS("NtCreateNamedPipeFile")) { struct objattr *oa = (struct objattr *)A(2); char n[512]; get_objname(oa, n, sizeof n); pipe_norm(n);
        if (oa && oa->root) { struct handle *rh = h_get(oa->root); if (rh) { char t[1100]; snprintf(t, sizeof t, "%s%s%s", rh->path, rh->path[strlen(rh->path)-1]=='\\'?"":"\\", n); snprintf(n, sizeof n, "%s", t); } }
        else if (n[0] != '\\') { char t[600]; snprintf(t, sizeof t, "\\Device\\NamedPipe\\%s", n); snprintf(n, sizeof n, "%s", t); }
        if (trace) fprintf(stderr, "   pipe create: %s\n", n); NTSTATUS r = npipe_create((u64 *)A(0), (u32)A(1), n, oa && (oa->attrs & 2)); if (r == 0) { htab[H2I(*(u64 *)A(0))].async = !(A(6) & 0x30); } if (r == 0 && A(3)) { ((u64 *)A(3))[0] = 0; ((u64 *)A(3))[1] = 1; } return r; }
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
        if (n < 0) { if (iosb) { iosb[0] = 0xC000000D; iosb[1] = 0; } return (NTSTATUS)0xC000000D; }
        NTSTATUS st = need > (u32)n ? (NTSTATUS)0x80000005 : ST_OK;
        if (iosb) { iosb[0] = (u32)st; iosb[1] = st ? need : (u32)n; } return st; }
    if (IS("NtDeviceIoControlFile")) { u64 *iosb = (u64 *)A(4); u64 info = 0; NTSTATUS st; if (aud_kind_of(h_get(A(0)))) st = aud_ioctl(h_get(A(0)), A(1), A(4), (u32)A(5), (u8 *)A(6), (u32)A(7), (u8 *)A(8), (u32)A(9), &info); else if (!idev_ioctl(h_get(A(0)), (u32)A(5), (u8 *)A(8), (u32)A(9), &info, &st)) st = console_ioctl(A(0), (u32)A(5), (u8 *)A(6), (u32)A(7), (u8 *)A(8), (u32)A(9), &info);
        if (st != ST_NOTIMPL && iosb) { *(i32 *)iosb = (i32)st; iosb[1] = info; } return st; }
    if (IS("NtFsControlFile") && (u32)A(5) == 0x900a8) { put_iosb(A(4),0xC0000275,0); return 0xC0000275; }
    if (IS("NtTerminateProcess")) { struct handle *th = h_get(A(0)); if (th && th != &htab[MAXH-1] && th->type == H_PROCESS) { if (th->pid > 0 && !th->exited) { kill(th->pid, SIGKILL); th->exited = 1; th->exit_status = (u32)A(1); } return ST_OK; } if (A(0) == 0) { ut_terminate_others((u32)A(1)); return ST_OK; } if (child_mode && ctl_fd >= 0) { u32 xs = (u32)A(1); write(ctl_fd, &xs, 4); } if (trace || getenv("NT_EXITTRACE")) { fprintf(stderr, "[exit] pid=%d child=%d NtTerminateProcess status=%#x\n", (int)getpid(), child_mode, (u32)A(1)); if (getenv("NT_EXITTRACE")) stackon_dump((const u8 *)"exit\n", 5); } jobs_on_exit(); reg_save(); ntk_fb_dump(); fflush(NULL); _exit((int)A(1)); }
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
        { static u64 ustart_addr; if (!ustart_addr) ustart_addr = (u64)find_export(ntdll_img, "RtlUserThreadStart"); if (r[REG_RIP] == ustart_addr && (r[REG_RSP] & 0xf) == 0) r[REG_RSP] -= 0x28; }
        r[REG_EFL] = *(u32 *)(ctx + 0x44);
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
            struct { char c; u64 base, size; u32 a, b; } __attribute__((packed)) cmd = { (char)op, *pbase, *psize, a1, a2 };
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
        u64 vb0 = *pbase, vs0 = *psize;
        u32 o = 0; if (op == 'A') vm_limit = zero_bits_limit(A(2)); NTSTATUS rs = vm_op(op, pbase, psize, a1, a2, &o); vm_limit = 0; if (old) *old = o;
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
            *(u64 *)buf = page; *(u64 *)(buf + 8) = rs; *(u32 *)(buf + 0x10) = prot; *(u64 *)(buf + 0x18) = re - page; *(u32 *)(buf + 0x20) = 0x1000; *(u32 *)(buf + 0x24) = prot; *(u32 *)(buf + 0x28) = type;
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
        struct timespec ts; clock_gettime(CLOCK_MONOTONIC, &ts);
        *(u64 *)A(0) = (u64)ts.tv_sec * 10000000ull + ts.tv_nsec / 100; if (A(1)) *(u64 *)A(1) = 10000000; return ST_OK;
    }
    if (IS("NtQueryInformationProcess")) {
        { struct handle *ph = h_get(A(0)); if (ph && ph != &htab[MAXH-1] && ph->type == H_PROCESS && (u32)A(1) == 0) { u8 *b = (u8 *)A(2); if ((u32)A(3) < 48) return ST_INFO_LEN; { int64_t z = 0; if (!ph->exited) ctl_fd_parent_wait(ph, &z); } memset(b, 0, 48); *(u32 *)b = ph->exit_status; *(u64 *)(b + 8) = ph->child_peb; *(u64 *)(b + 0x20) = NTID(ph->pid); if (A(4)) *(u32 *)A(4) = 48; return ST_OK; } }
        u32 cls = (u32)A(1); u8 *buf = (u8 *)A(2); u32 len = (u32)A(3); u32 *ret = (u32 *)A(4);
        if (cls == 0) { if (len < 48) return ST_INFO_LEN; memset(buf, 0, 48); *(u64 *)(buf + 8) = (u64)peb; *(u64 *)(buf + 32) = NTID(getpid()); if (ret) *ret = 48; return ST_OK; }
        if (cls == 1) { /* ProcessQuotaLimits: QUOTA_LIMITS {Paged, NonPaged, MinWS, MaxWS, PagefileLimit : SIZE_T; TimeLimit : LARGE_INTEGER} = no limits */
            if (len < 48) return ST_INFO_LEN; memset(buf, 0xff, 48); *(u64 *)(buf + 16) = 0; if (ret) *ret = 48; return ST_OK; }
        if (cls == 3) { /* ProcessVmCounters: VM_COUNTERS (11 SIZE_T): virtual size, working set, pagefile usage from /proc/self/statm */
            if (len < 88) return ST_INFO_LEN; memset(buf, 0, len < 128 ? len : 128); u64 vsz = 0, rss = 0; FILE *sf = fopen("/proc/self/statm", "r"); if (sf) { fscanf(sf, "%lu %lu", &vsz, &rss); fclose(sf); } vsz *= 4096; rss *= 4096;
            *(u64 *)buf = vsz; *(u64 *)(buf + 8) = vsz; *(u64 *)(buf + 24) = rss; *(u64 *)(buf + 32) = rss; *(u64 *)(buf + 72) = rss; *(u64 *)(buf + 80) = rss; if (ret) *ret = 88; return ST_OK; }
        if (cls == 36) { if (len < 4) return ST_INFO_LEN; *(u32 *)buf = 0x5eed1234; if (ret) *ret = 4; return ST_OK; }
        if (cls == 26) { if (len < 8) return ST_INFO_LEN; *(u64 *)buf = (u64)peb32; if (ret) *ret = 8; return ST_OK; }   /* ProcessWow64Information: the PEB32 */
        if (cls == 29) { *(u32 *)buf = 0; if (ret) *ret = 4; return ST_OK; }
        if (cls == 20 || cls == 58) { /* ProcessHandleCount / ProcessHandleTable (ULONG handle values): the sandbox's HandleCloserAgent (LowerToken)
                                          enumerates handles this way; an empty/failed table made content children exit with SBOX_FATAL_CLOSEHANDLES (7010) */
            if (fdsock_in >= 0) drain_injected(); u32 cnt = 0; H_EACH(i, 1) if (htab[i].type != H_NONE && htab[i].type != H_RESV) { if (cls == 58 && (cnt + 1) * 4 <= len) ((u32 *)buf)[cnt] = (u32)I2H(i); cnt++; }
            if (cls == 20) { if (len < 4) return ST_INFO_LEN; *(u32 *)buf = cnt; if (ret) *ret = 4; return ST_OK; }
            if (ret) *ret = cnt * 4; return cnt * 4 > len ? ST_INFO_LEN : ST_OK; }
        if (cls == 31 || cls == 12 || cls == 7 || cls == 34) { if (len >= 4) *(u32 *)buf = 0; if (ret) *ret = 4; return ST_OK; }
        if (cls == 14 || cls == 18 || cls == 30) { if (len >= 8) *(u64 *)buf = 0; if (ret) *ret = 8; return ST_OK; }
        return ST_NOTIMPL;
    }
    if (IS("NtSetSystemInformation")) { u32 cls = (u32)A(0); if (cls == 26) return ntk_load_gdi((u8 *)A(1)); return ST_OK; }
    if (IS("NtSetInformationThread") && (u32)c->a[1] == 5 && (i64)c->a[0] != -2) { struct handle *t = h_get(c->a[0]); if (t && t->type == H_THREAD) t->imptoken = c->a[2] && *(u64 *)c->a[2]; return ST_OK; } /* ThreadImpersonationToken on another thread (sandbox initial token): remembered so NtOpenThreadToken can confirm it */
    if (IS("NtSetInformationProcess") || IS("NtSetInformationThread") || IS("NtSetInformationObject")) return ST_OK;
    if (IS("NtQueryInformationThread")) {
        u32 cls = (u32)A(1); u8 *buf = (u8 *)A(2); u32 len = (u32)A(3); u32 *ret = (u32 *)A(4);
        if (cls == 0 && len >= 48) { memset(buf, 0, 48); *(u64 *)(buf + 8) = (u64)teb; *(u64 *)(buf + 16) = NTID(getpid()); *(u64 *)(buf + 24) = NTID(syscall(SYS_gettid)); if (ret) *ret = 48; return ST_OK; }
        if (len >= 8) memset(buf, 0, len < 16 ? len : 16);
        if (ret) *ret = len < 8 ? len : 8; return ST_OK;
    }
    if (IS("NtQuerySystemInformationEx") && (u32)A(0) == 181) {   /* SystemSupportedProcessorArchitectures: {Machine:16, KernelMode, UserMode, Native, Process, WoW64Container} */
        u32 *o = (u32 *)A(3); u32 len = (u32)A(4); if (len < 12) return ST_INFO_LEN;
        o[0] = 0x8664 | 1u << 16 | 1u << 17 | 1u << 18 | (wow64 ? 0 : 1u << 19); o[1] = 0x14c | 1u << 17 | 1u << 20 | (wow64 ? 1u << 19 : 0); o[2] = 0;
        if (A(5)) *(u32 *)A(5) = 12; return ST_OK; }
    if (IS("NtQuerySystemInformation")) {
        u32 cls = (u32)A(0); u8 *buf = (u8 *)A(1); u32 len = (u32)A(2); u32 *ret = (u32 *)A(3);
        if (cls == 0) {   /* SystemBasicInformation (x64: 0x40 bytes) */
            if (len < 0x40) return ST_INFO_LEN; memset(buf, 0, 0x40); long np = sysconf(_SC_NPROCESSORS_ONLN); if (np < 1) np = 1; if (np > 64) np = 64; u64 pages = (u64)sysconf(_SC_PHYS_PAGES);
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
        return ST_NOTIMPL;
    }
    if (IS("NtCreateDirectoryObject") || IS("NtOpenDirectoryObject")) {
        static char dirs[64][160] = { "\\BaseNamedObjects", "\\Windows", "\\Sessions", "\\Sessions\\1", "\\Sessions\\1\\BaseNamedObjects", "\\Sessions\\1\\Windows" }; static int ndirs = 6; int create = IS("NtCreateDirectoryObject");
        struct objattr *oa = (struct objattr *)A(2); char n[160]; get_objname(oa, n, sizeof n);
        if (oa && oa->root) { struct handle *rh = h_get(oa->root); if (rh && rh->type == H_OTHER) { char t[320]; snprintf(t, sizeof t, "%s\\%s", rh->path, n); snprintf(n, sizeof n, "%s", t); } }
        int found = 0; for (int i = 0; i < ndirs; i++) if (!strcasecmp(dirs[i], n)) found = 1;
        if (!found) { if (!create) return ST_NOT_FOUND; if (ndirs < 64) snprintf(dirs[ndirs++], sizeof dirs[0], "%s", n); }
        int i = h_alloc(H_OTHER); snprintf(htab[i].path, sizeof htab[i].path, "%s", n); *(u64 *)A(0) = I2H(i); return ST_OK;
    }
    if (IS("NtOpenSymbolicLinkObject") || IS("NtOpenSection")) { return ST_NOT_FOUND; }
    if (IS("NtOpenFile") || IS("NtCreateFile")) {
        int isopen = IS("NtOpenFile");
        u64 *ph = (u64 *)A(0); struct objattr *oa = (struct objattr *)A(2); u64 iosb = A(3);
        u32 access = (u32)A(1), opts = isopen ? (u32)A(5) : (u32)A(8), disp = isopen ? 1 : (u32)A(7);
        char n[512], hp[1100]; get_objname(oa, n, sizeof n);
        if (oa && oa->root) { struct handle *rh = h_get(oa->root); if (rh) { char t[1100]; snprintf(t, sizeof t, "%s%s%s", rh->path, rh->path[strlen(rh->path)-1]=='\\'?"":"\\", n); snprintf(n, sizeof n, "%s", t); } }
        pipe_norm(n);
        if (trace) fprintf(stderr, "   file: %s\n", n);
        if (getenv("NT_FILELOG")) fprintf(stderr, "[file] %s %s disp=%u opts=%#x access=%#x\n", isopen ? "open" : "create", n, disp, opts, access);
        if (!strcasecmp(n, "\\Device\\KsecDD")) { int i = h_alloc(H_OTHER); snprintf(htab[i].path, sizeof htab[i].path, "\\Device\\KsecDD"); *ph = I2H(i); if (iosb) { ((u64 *)iosb)[0] = 0; ((u64 *)iosb)[1] = 1; } return ST_OK; }
        if (!strcasecmp(n, "\\Device\\Afd\\Endpoint")) return afd_create(ph, (u8 *)A(9), (u32)A(10), (u64)iosb);
        if (!strcasecmp(n, "\\Device\\Tcp") || !strcasecmp(n, "\\Device\\Tcp6") || !strcasecmp(n, "\\Device\\Udp") || !strcasecmp(n, "\\Device\\Afd") || !strncasecmp(n, "\\Device\\Afd\\", 12)) { int i = h_alloc(H_OTHER); snprintf(htab[i].path, sizeof htab[i].path, "%s", n); *ph = I2H(i); if (iosb) { ((u64 *)iosb)[0] = 0; ((u64 *)iosb)[1] = 1; } return ST_OK; }
        if (!strncasecmp(n, "\\Device\\NamedPipe", 16)) {
            if (!n[16] || !strcmp(n + 16, "\\")) { int i = h_alloc(H_OTHER); snprintf(htab[i].path, sizeof htab[i].path, "\\Device\\NamedPipe\\"); *ph = I2H(i); if (iosb) { ((u64 *)iosb)[0] = 0; ((u64 *)iosb)[1] = 1; } return ST_OK; }
            if (npipe_open(n, ph, oa && (oa->attrs & 2))) { htab[H2I(*ph)].async = !(opts & 0x30); if (iosb) { ((u64 *)iosb)[0] = 0; ((u64 *)iosb)[1] = 1; } return ST_OK; }
            return ST_NOT_FOUND; }
        if (idev_open(n, ph, iosb)) return ST_OK;
        if (aud_open(n, ph, iosb)) return ST_OK;
        if (!strncasecmp(n, "\\Device\\HarddiskVolume1", 23) && (!n[23] || n[23]=='\\')) { char t[600]; snprintf(t, sizeof t, "\\??\\C:%s", n[23] ? n + 23 : "\\"); snprintf(n, sizeof n, "%s", t); }
        if (!strncmp(n, "\\Device\\", 8) || !strncmp(n, "\\KnownDlls", 10)) return ST_NOT_FOUND;
        int rc = nt_to_host(n, hp, sizeof hp);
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
        if (!exists && (opts & 1 /*FILE_DIRECTORY_FILE*/) && !isopen) { if (mkdir(hp, 0755) != 0) return errno == ENOENT ? ST_PATH_NOT_FOUND : ST_ACCESS_DENIED; mkdir_done = 1; if (stat(hp, &st) == 0) exists = 1; fd = open(hp, O_RDONLY | O_DIRECTORY); }
        else if (isdir_existing) fd = open(hp, O_RDONLY | O_DIRECTORY);
        else if (!exists) fd = open(hp, O_RDWR | O_CREAT | O_EXCL, 0644);
        else if (want_write) { truncated = (disp == 0 || disp == 4 || disp == 5); fd = open(hp, O_RDWR | (truncated ? O_TRUNC : 0)); if (fd < 0) fd = open(hp, O_RDONLY); }
        else fd = open(hp, O_RDONLY);
        if (fd < 0) return errno == ENOENT ? ST_PATH_NOT_FOUND : ST_ACCESS_DENIED;
        int i = h_alloc((exists || mkdir_done) && (isdir_existing || mkdir_done) ? H_DIR : H_FILE); htab[i].inherit = oa && (oa->attrs & 2); htab[i].fd = fd; htab[i].delete_on_close = (opts & 0x1000) != 0; htab[i].async = !(opts & 0x30); snprintf(htab[i].path, sizeof htab[i].path, "%s", n);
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
    if (IS("NtQueryInformationFile")) {
        struct handle *h = h_get(A(0)); u64 iosb = A(1); u8 *buf = (u8 *)A(2); u32 len = (u32)A(3), cls = (u32)A(4);
        if (!h || h->fd < 0) return ST_INVALID_HANDLE;
        struct stat st; fstat(h->fd, &st);
        if (cls == 5) { if (len < 24) return ST_INFO_LEN; memset(buf, 0, 24); *(u64 *)buf = (st.st_size + 4095) & ~4095ull; *(u64 *)(buf + 8) = st.st_size; *(u32 *)(buf + 16) = 1; buf[21] = S_ISDIR(st.st_mode); put_iosb(iosb, 0, 24); return ST_OK; }
        if (cls == 4) { if (len < 40) return ST_INFO_LEN; memset(buf, 0, 40); *(u64 *)buf = nt_time(st.st_ctim); *(u64 *)(buf + 8) = nt_time(st.st_atim); *(u64 *)(buf + 16) = nt_time(st.st_mtim); *(u64 *)(buf + 24) = nt_time(st.st_mtim); *(u32 *)(buf + 32) = nt_file_attrs(&st); put_iosb(iosb, 0, 40); return ST_OK; }
        if (cls == 14) { *(u64 *)buf = lseek(h->fd, 0, SEEK_CUR); put_iosb(iosb, 0, 8); return ST_OK; }
        if (cls == 6) { if (len < 8) return ST_INFO_LEN; *(u64 *)buf = st.st_ino; put_iosb(iosb, 0, 8); return ST_OK; }
        if (cls == 34) { /* FileNetworkOpenInformation */ if (len < 56) return ST_INFO_LEN; memset(buf, 0, 56); *(u64 *)buf = nt_time(st.st_ctim); *(u64 *)(buf + 8) = nt_time(st.st_atim); *(u64 *)(buf + 16) = nt_time(st.st_mtim); *(u64 *)(buf + 24) = nt_time(st.st_mtim); *(u64 *)(buf + 32) = S_ISDIR(st.st_mode) ? 0 : (st.st_size + 4095) & ~4095ull; *(u64 *)(buf + 40) = S_ISDIR(st.st_mode) ? 0 : st.st_size; *(u32 *)(buf + 48) = nt_file_attrs(&st); put_iosb(iosb, 0, 56); return ST_OK; }
        if (cls == 35) { /* FileAttributeTagInformation: attributes + reparse tag (none) */ if (len < 8) return ST_INFO_LEN; *(u32 *)buf = nt_file_attrs(&st); *(u32 *)(buf + 4) = 0; put_iosb(iosb, 0, 8); return ST_OK; }
        if (cls == 7 || cls == 16 || cls == 8) { if (len >= 4) *(u32 *)buf = 0; put_iosb(iosb, 0, 4); return ST_OK; }
        if (cls == 9 || cls == 0x30) { const char *p = h->path; if (!strncmp(p, "\\??\\", 4)) p += 4; if (p[0] && p[1] == ':') p += 2; int n = strlen(p); if (!n) { p = "\\"; n = 1; } if (len < 4 + n * 2) return ST_BUF_TOO_SMALL; *(u32 *)buf = n * 2; for (int i = 0; i < n; i++) ((u16 *)(buf + 4))[i] = p[i]; put_iosb(iosb, 0, 4 + n * 2); return ST_OK; }
        if (trace) fprintf(stderr, "   NtQueryInformationFile unhandled class %u\n", cls);
        return ST_NOTIMPL;
    }
    if (IS("NtQueryVolumeInformationFile")) {
        struct handle *h = h_get(A(0)); u64 iosb = A(1); u8 *buf = (u8 *)A(2); u32 len = (u32)A(3), cls = (u32)A(4);
        if (!h) return ST_INVALID_HANDLE;
        struct statvfs sv; if (fstatvfs(h->fd >= 0 ? h->fd : 0, &sv)) memset(&sv, 0, sizeof sv);
        u64 bs = sv.f_frsize ? sv.f_frsize : 4096;
        if (cls == 1) { const char *lab = "LIBERNT"; u32 nl = strlen(lab) * 2, need = 18 + nl; if (len < need) return ST_BUF_TOO_SMALL; memset(buf, 0, need); *(u64 *)buf = 0; *(u32 *)(buf + 8) = 0x1234ABCD; *(u32 *)(buf + 12) = nl; buf[16] = 0; for (u32 i = 0; i < nl / 2; i++) ((u16 *)(buf + 18))[i] = lab[i]; put_iosb(iosb, 0, need); return ST_OK; }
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
        if (cls == 30 && len >= 16) { h->iocp = ((u64 *)buf)[0]; h->iocp_key = ((u64 *)buf)[1]; put_iosb(iosb, 0, 0); return ST_OK; }   /* FileCompletionInformation */
        if (cls == 14 /*FilePositionInformation*/) { if (len < 8 || h->fd < 0) return ST_INFO_LEN; if (lseek(h->fd, *(i64 *)buf, SEEK_SET) < 0) return ST_INVALID_PARAM; put_iosb(iosb, 0, 0); return ST_OK; }
        if (cls == 20 /*FileEndOfFileInformation*/) { if (len < 8 || h->fd < 0) return ST_INFO_LEN; if (ftruncate(h->fd, *(i64 *)buf) < 0) return ST_ACCESS_DENIED; put_iosb(iosb, 0, 0); return ST_OK; }
        if (cls == 13 || cls == 64 /*FileDisposition(Ex)Information: delete on close -> unlink now, the open fd stays valid*/) { if (len >= 1 && (buf[0] & 1)) { char hp[1100]; if (!nt_to_host(h->path, hp, sizeof hp)) { int rr = h->type == H_DIR ? rmdir(hp) : unlink(hp); if (rr) { if (trace) fprintf(stderr, "   delete %s failed: %s\n", hp, strerror(errno)); return errno == ENOTEMPTY || errno == EEXIST ? (NTSTATUS)0xC0000101 : ST_ACCESS_DENIED; } } else if (trace) fprintf(stderr, "   delete: cannot resolve %s\n", h->path); } put_iosb(iosb, 0, 0); return ST_OK; }
        if (cls == 10 || cls == 65 /*FileRenameInformation(Ex)*/) { if (len < 20) return ST_INFO_LEN; u32 nl = *(u32 *)(buf + 16); char nt[600], hp_new[1100], hp_old[1100]; u16_to_ascii((u16 *)(buf + 20), nl / 2, nt, sizeof nt);
            if (nt_to_host(nt, hp_new, sizeof hp_new) && nt_missing_status(nt) != ST_NOT_FOUND) return ST_PATH_NOT_FOUND;   /* the target may be missing (that is the point), its directory may not */
            if (nt_to_host(h->path, hp_old, sizeof hp_old)) return ST_NOT_FOUND;
            if (!(buf[0] & 1) && access(hp_new, F_OK) == 0) return (NTSTATUS)0xC0000035; /* STATUS_OBJECT_NAME_COLLISION */
            if (rename(hp_old, hp_new)) return ST_ACCESS_DENIED; snprintf(h->path, sizeof h->path, "%s", nt); put_iosb(iosb, 0, 0); return ST_OK; }
        put_iosb(iosb, 0, 0); return ST_OK;   /* basic info (times/attributes), allocation, mode, ...: accepted */
    }
    if (IS("NtReadFile")) {
        struct handle *h = h_get(A(0)); u64 iosb = A(4); u8 *buf = (u8 *)A(5); u32 len = (u32)A(6); u64 *off = (u64 *)A(7);
        if (!h) { if (getenv("NT_RDTRACE")) fprintf(stderr, "[rd] t%u BADHANDLE %#llx len=%u\n", (u32)*(u64 *)(teb + 0x48), (unsigned long long)A(0), len); return ST_INVALID_HANDLE; }
        { NTSTATUS ist; if (idev_read(h, iosb, buf, len, &ist)) return ist; }
        int fd = h->fd; if (h == &htab[MAXH-1]) fd = 0;
        int ispipe = h->type == H_FILE && !strncasecmp(h->path, "\\Device\\NamedPipe", 16) && fd >= 0;
        if (ispipe) {
            struct pollfd pf = { fd, POLLIN, 0 };
            if (poll(&pf, 1, 0) == 0) {
                PTR("read h=%#llx fd=%d len=%u async=%d iocp=%#llx evt=%#llx -> %s\n", (unsigned long long)A(0), fd, len, h->async, (unsigned long long)h->iocp, (unsigned long long)A(1), h->async ? "queued" : "sync-wait");
                if (h->async) return pio_queue(h, A(1), A(3), iosb, buf, len);
                for (i64 bo = 0; poll(&pf, 1, 0) == 0; ) { if (ut_multi()) { ntk_watch_reset(); ntk_watch_fd(fd); ut_sleep_bo(&bo, 0, 0, 20000); } else usleep(1000); pio_poll(); }
            }
        }
        ssize_t n = (off && (int64_t)*off >= 0) ? pread(fd, buf, len, *off) : read(fd, buf, len);
        { static const char *rt; static int ri; if (!ri) { ri = 1; rt = getenv("NT_RDTRACE"); } if (rt && strcasestr(h->path, rt)) { static int rn; if (++rn <= (getenv("NT_RDTRACE_N") ? atoi(getenv("NT_RDTRACE_N")) : 400)) fprintf(stderr, "[rd] t%u %s off=%lld len=%u async=%d evt=%#llx apc=%#llx -> n=%zd errno=%d\n", (u32)*(u64 *)(teb + 0x48), h->path, off ? (long long)*off : -999LL, len, h->async, (unsigned long long)A(1), (unsigned long long)A(2), n, n < 0 ? errno : 0); } }
        if (n < 0 && errno == ESPIPE) n = read(fd, buf, len);   /* overlapped pipe I/O passes &OVERLAPPED.Offset (0): no pread on a socket/pipe */
        else if (n >= 0 && off && (int64_t)*off >= 0 && !h->async && !ispipe) lseek(fd, (off_t)*off + n, SEEK_SET);   /* NT advances CurrentByteOffset of a synchronous handle even for explicit-offset reads; pread does not */
        if (n == 0 && len == 0 && !ispipe) { put_iosb(iosb, 0, 0); return ST_OK; }   /* zero-length read is success, not EOF */
        if (n == 0 && !strncasecmp(h->path, "\\Device\\NamedPipe", 16)) return (NTSTATUS)0xC000014B;   /* STATUS_PIPE_BROKEN: every writer closed. A synchronous NT_ERROR completes nothing (no IOSB/event/IOCP packet); posting one made mio (audioipc) drop its overlapped Arc twice -> use-after-free */
        if (n <= 0) { put_iosb(iosb, ST_END_OF_FILE, 0); return ST_END_OF_FILE; }
        if (ispipe) PTR("read h=%#llx fd=%d len=%u async=%d iocp=%#llx evt=%#llx -> now n=%zd\n", (unsigned long long)A(0), fd, len, h->async, (unsigned long long)h->iocp, (unsigned long long)A(1), n);
        put_iosb(iosb, 0, n); if (ispipe) pio_complete(h, A(1), A(3), 0, n); return ST_OK;
    }
    if (IS("NtCancelIoFile") || IS("NtCancelIoFileEx")) { struct handle *h = h_get(A(0)); if (afd_isafd(h)) afd_cancel(h); if (h && h->type == H_FILE && !afd_isafd(h)) pio_cancel(h, IS("NtCancelIoFileEx") ? A(1) : 0); if (aud_kind_of(h)) { NTSTATUS r = aud_cancel(h, IS("NtCancelIoFileEx") ? A(1) : 0); u64 ios = IS("NtCancelIoFileEx") ? A(2) : A(1); if (ios) put_iosb(ios, r, 0); return r; } put_iosb(IS("NtCancelIoFileEx") ? A(2) : A(1), 0, 0); return ST_OK; }
    if (IS("NtWriteFile")) {
        struct handle *h = h_get(A(0)); u64 iosb = A(4); u8 *buf = (u8 *)A(5); u32 len = (u32)A(6); u64 *off = (u64 *)A(7);
        if (!h) return ST_INVALID_HANDLE;
        { static const char *so; static int sinit; if (!sinit) { sinit = 1; so = getenv("NT_STACKON"); } if (so && buf && len && memmem(buf, len, so, strlen(so))) stackon_dump(buf, len); }  /* debug: guest stack module hits when a write contains the marker */
        int fd = h->fd;
        if (aud_kind_of(h)) return aud_write(h, A(1), iosb, buf, len);
        if (h->type == H_NONE || fd < 0) return ST_INVALID_HANDLE;
        ssize_t n = (off && (int64_t)*off >= 0) ? pwrite(fd, buf, len, *off) : write(fd, buf, len);
        if (n < 0 && errno == ESPIPE) n = write(fd, buf, len);  /* same for writes (gecko IPC channel hello -> 'pipe error 5') */
        else if (n >= 0 && off && (int64_t)*off >= 0 && !h->async && strncasecmp(h->path, "\\Device\\NamedPipe", 16)) lseek(fd, (off_t)*off + n, SEEK_SET);
        if (!strncasecmp(h->path, "\\Device\\NamedPipe", 16)) PTR("write h=%#llx fd=%d len=%u async=%d iocp=%#llx evt=%#llx -> n=%zd errno=%d\n", (unsigned long long)A(0), fd, len, h->async, (unsigned long long)h->iocp, (unsigned long long)A(1), n, n < 0 ? errno : 0);
        if (n < 0) return errno == EPIPE ? (NTSTATUS)0xC00000B1 /* STATUS_PIPE_CLOSING */ : ST_ACCESS_DENIED;
        put_iosb(iosb, 0, n); if (h->type == H_FILE && !strncasecmp(h->path, "\\Device\\NamedPipe", 16)) pio_complete(h, A(1), A(3), 0, n); return ST_OK;
    }
    if (IS("NtCreateSection")) {
        u64 *ph = (u64 *)A(0); u32 prot = (u32)A(4), attrs = (u32)A(5); struct handle *fh = h_get(A(6));
        int i = h_alloc(H_SECTION); if (!i) return ST_NO_MEMORY;
        htab[i].attrs = attrs;
        if (fh && fh->fd >= 0) { htab[i].fd = dup(fh->fd); snprintf(htab[i].path, sizeof htab[i].path, "%s", fh->path); }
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
        (void)prot; *ph = I2H(i); return ST_OK;
    }
    if (IS("NtMapViewOfSection")) {
        struct handle *s = h_get(A(0)); u64 *pbase = (u64 *)A(2); u64 *psize = (u64 *)A(6);
        if (!s || s->type != H_SECTION) return ST_INVALID_HANDLE;
        if (s->attrs & 0x1000000) {
            struct pe pe; u8 *m = map_image(s->fd, &pe, 0); if (!m) return (NTSTATUS)0xC000007B;
            mod_note((u64)m, pe.size, s->path); build_sysnames(m); if (pe.base == (u8 *)pe.pref) img_secprot(m); *pbase = (u64)m; *psize = pe.size; if (trace) fprintf(stderr, "   mapped image %s at %p (pref %#lx)\n", s->path, m, pe.pref);
            return (pe.base != (u8 *)pe.pref) ? (NTSTATUS)0x40000003 : ST_OK;
        }
        if (s->fd >= 0 && s->secanon) {
            u64 off = A(5) ? (*(u64 *)A(5) & ~0xffffull) : 0; if (off >= s->secsize) return (NTSTATUS)0xC000001F /*STATUS_INVALID_VIEW_SIZE*/;
            u64 sz = *psize ? *psize : s->secsize - off; sz = (sz + 0xfff) & ~0xfffull; if (off + sz > s->secsize) return (NTSTATUS)0xC000001F;
            void *m = !*pbase && zero_bits_limit(A(3)) ? low_mmap(sz, zero_bits_limit(A(3)), PROT_READ | PROT_WRITE, MAP_SHARED, s->fd, (off_t)off)
                    : mmap(*pbase ? (void *)(*pbase & ~0xffffull) : NULL, sz, PROT_READ | PROT_WRITE, MAP_SHARED | (*pbase ? MAP_FIXED_NOREPLACE : 0), s->fd, (off_t)off);
            if (m == MAP_FAILED) return *pbase ? (NTSTATUS)0xC0000018 : ST_NO_MEMORY;
            resv_add_view((u64)m, sz); *pbase = (u64)m; *psize = sz; if (A(5)) *(u64 *)A(5) = off; return ST_OK;
        }
        if (s->fd >= 0) {
            struct stat st; fstat(s->fd, &st); u64 sz = *psize ? *psize : st.st_size;
            void *m = !*pbase && zero_bits_limit(A(3)) ? low_mmap((sz + 0xfff) & ~0xfffull, zero_bits_limit(A(3)), PROT_READ | PROT_WRITE, MAP_PRIVATE, s->fd, A(5) ? *(u64 *)A(5) : 0)
                    : mmap(*pbase ? (void *)*pbase : NULL, (sz + 0xfff) & ~0xfffull, PROT_READ | PROT_WRITE, MAP_PRIVATE | (*pbase ? MAP_FIXED_NOREPLACE : 0), s->fd, A(5) ? *(u64 *)A(5) : 0);
            if (m != MAP_FAILED && *pbase && (u64)m != *pbase) { munmap(m, (sz + 0xfff) & ~0xfffull); m = MAP_FAILED; }
            if (m == MAP_FAILED) return *pbase ? (NTSTATUS)0xC0000018 : ST_NO_MEMORY; resv_add_view((u64)m, (sz + 0xfff) & ~0xfffull); *pbase = (u64)m; *psize = (sz + 0xfff) & ~0xfffull; return ST_OK;
        }
        void *m = mmap(NULL, 0x100000, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0); resv_add((u64)m, 0x100000); *pbase = (u64)m; return ST_OK;
    }
    if (IS("NtUnmapViewOfSection") || IS("NtUnmapViewOfSectionEx")) {
        /* Session 8p: data/pagefile views are really unmapped (they used to leak: WoW maps+unmaps thousands of file views per area load and
           the leaked views filled the 2GB WoW64 address space, slowing every later low allocation). Image views and untracked addresses
           are still left alone; another process's views too. NT_NOUNMAP=1 restores the old no-op. */
        static int nounmap = -1; if (nounmap < 0) nounmap = getenv("NT_NOUNMAP") != NULL;
        struct handle *ph = h_get(A(0)); if (nounmap || (ph && ph != &htab[MAXH-1] && ph->type == H_PROCESS)) return ST_OK;
        u64 a = A(1);
        for (int i = 0; i < nresv; i++) if (resvs[i].view && a >= resvs[i].base && a < resvs[i].base + resvs[i].size) {
            u64 b = resvs[i].base, sz = resvs[i].size; munmap((void *)b, sz); resv_del(b); if (b < 0x100000000ull) low_freed(b); break; }
        return ST_OK;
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
        if (n[0]) H_EACH(i, 1) if (htab[i].type == (sema ? H_SEMA : H_MUTANT) && htab[i].path[0] && !strcasecmp(htab[i].path, n)) { int j = h_alloc(htab[i].type); htab[j].fd = -1; htab[j].pid = i; /* alias of i */ snprintf(htab[j].path, sizeof htab[j].path, "%s", n); htab[j].base = (u8 *)(long)(i + 1); htab[j].ms = htab[i].ms; *(u64 *)A(0) = I2H(j); return create ? (NTSTATUS)0x40000000 : ST_OK; }
        if (!create) return ST_NOT_FOUND;
        int i = h_alloc(sema ? H_SEMA : H_MUTANT); htab[i].fd = -1; snprintf(htab[i].path, sizeof htab[i].path, "%s", n);
        if (sema) { htab[i].signaled = (int)A(3); htab[i].attrs = (u32)A(4); } else { htab[i].signaled = 1; htab[i].attrs = 0; htab[i].ms = calloc(1, sizeof(struct mstate)); if (A(3) & 0xff) { htab[i].ms->owner = mut_me(); htab[i].ms->count = 1; } }
        *(u64 *)A(0) = I2H(i); return ST_OK;
    }
    if (IS("NtReleaseSemaphore")) { struct handle *h = h_get(A(0)); if (!h || h->type != H_SEMA) return ST_INVALID_HANDLE; if (h->base) h = &htab[(long)h->base - 1]; int add = (int)A(1); if (add <= 0) return ST_INVALID_PARAM;
        if (h->attrs && (u32)h->signaled + (u32)add > h->attrs) return (NTSTATUS)0xC0000047; /* STATUS_SEMAPHORE_LIMIT_EXCEEDED */ if (A(2)) *(u32 *)A(2) = (u32)h->signaled; h->signaled += add; ntk_kick(&h->signaled); return ST_OK; }
    if (IS("NtQuerySemaphore")) { struct handle *h = h_get(A(0)); u8 *buf = (u8 *)A(2); if (!h || h->type != H_SEMA) return ST_INVALID_HANDLE; if (h->base) h = &htab[(long)h->base - 1]; if (A(3) < 8) return ST_INFO_LEN; *(u32 *)buf = (u32)h->signaled; *(u32 *)(buf + 4) = h->attrs; if (A(4)) *(u32 *)A(4) = 8; return ST_OK; }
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
            int j = h_alloc(H_EVENT); if (!j) return (NTSTATUS)0xC000009A; src = &htab[k]; htab[j].fd = -1; htab[j].attrs = src->attrs; htab[j].sigp = src->sigp; htab[j].base = src->base; if (src->base && src->fd >= 0) htab[j].fd = dup(src->fd);
            snprintf(htab[j].path, sizeof htab[j].path, "%s", n); *(u64 *)A(0) = I2H(j); return create ? (NTSTATUS)0x40000000 : ST_OK; }
        if (!create) return ST_NOT_FOUND;
        int i = h_alloc(H_EVENT); if (!i) return (NTSTATUS)0xC000009A; if (h_caller[i]) h_proto_probe(i); htab[i].attrs = (u32)A(3); htab[i].signaled = (int)(A(4) & 0xff); snprintf(htab[i].path, sizeof htab[i].path, "%s", n);
        /* advapi32 WaitForSCManager (OpenSCManager*) creates Global\SvcctrlStartEvent_A3752DX and waits up to 3 minutes for services.exe to set it.
           There is no SCM here: report it as already started so OpenSCManager fails fast on the RPC instead (Wow.exe stalled 180 s on it). */
        if (strcasestr(n, "SvcctrlStartEvent_A3752DX")) htab[i].signaled = 1;
        *(u64 *)A(0) = I2H(i); return ST_OK; }
    if (IS("NtSetEvent") || IS("NtResetEvent") || IS("NtClearEvent") || IS("NtPulseEvent")) {
        struct handle *h = h_get(A(0)); if (!h || h->type != H_EVENT) return ST_INVALID_HANDLE;
        if (!IS("NtClearEvent") && A(1)) *(u32 *)A(1) = (*ev_sig(h));
        if (getenv("NT_EVTRACE")) { u64 tt; __asm__ volatile("movq %%gs:0x48, %0" : "=r"(tt)); fprintf(stderr, "[ev] tid=%u %s %#llx was=%d\n", (u32)tt, name, (unsigned long long)A(0), *ev_sig(h)); }
        (*ev_sig(h)) = IS("NtSetEvent") ? 1 : 0; if (IS("NtSetEvent")) ntk_kick(ev_sig(h)); return ST_OK;
    }
    if (IS("NtQueryEvent")) { struct handle *h = h_get(A(0)); u8 *buf = (u8 *)A(2); if (!h || h->type != H_EVENT) return ST_INVALID_HANDLE; if (A(3) < 8) return ST_INFO_LEN; *(u32 *)buf = h->attrs; *(u32 *)(buf + 4) = (*ev_sig(h)); if (A(4)) *(u32 *)A(4) = 8; return ST_OK; }
    if (IS("NtWaitForSingleObject") || IS("NtWaitForMultipleObjects")) {
        int multi = IS("NtWaitForMultipleObjects"); u32 cnt = multi ? (u32)A(0) : 1; u64 *hs = multi ? (u64 *)A(1) : &A(0); int any = multi ? ((u32)A(2) == 1) : 1; i64p tmo = (i64p)(multi ? A(4) : A(2));
        int nsig = 0; int first = -1; aud_poll();
        for (u32 k = 0; k < cnt; k++) { struct handle *h = h_get(hs[k]); if (!h) return ST_INVALID_HANDLE; if ((h->type == H_SEMA || h->type == H_MUTANT) && h->base) h = &htab[(long)h->base - 1]; int sg = (h->type == H_SEMA) ? (h->signaled > 0) : (h->type == H_MUTANT) ? 1 : (h->type == H_EVENT) ? (*ev_sig(h)) : (h->type == H_PROCESS && h != &htab[MAXH-1]) ? ctl_fd_parent_wait(h, tmo) : 1; if (sg) { nsig++; if (first < 0) first = k; } }
        if ((any && nsig) || (!any && nsig == (int)cnt)) {
            for (u32 k = 0; k < cnt; k++) { struct handle *h = h_get(hs[k]); if ((h->type == H_SEMA) && (!any || (int)k == first)) { struct handle *s = h->base ? &htab[(long)h->base - 1] : h; if (s->signaled > 0) s->signaled--; } if (h->type == H_EVENT && h->attrs == 1 && (*ev_sig(h)) && (!any || (int)k == first)) (*ev_sig(h)) = 0; }
            return any ? (NTSTATUS)first : 0;
        }
        if (tmo && *tmo < 0) { u64 us = (u64)(-*tmo) / 10; if (us > 5000000) us = 5000000; usleep(us); }
        else if (!tmo && trace) fprintf(stderr, "   WARNING: infinite wait on unsignaled object (single-threaded): returning TIMEOUT\n");
        return (NTSTATUS)0x102;
    }
    if (IS("NtDelayExecution")) { i64p tmo = (i64p)A(1); if (tmo && *tmo < 0) { u64 us = (u64)(-*tmo) / 10; if (us > 5000000) us = 5000000; usleep(us); } return ST_OK; }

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
        if (spawn_child(img, params, plen, envp, envsz, &hello, &spctl, &pid, stdfd)) return ST_NO_MEMORY;
        int sp[2] = { spctl, -1 };
        int pi = h_alloc(H_PROCESS), ti = h_alloc(H_THREAD);
        htab[pi].pid = pid; htab[pi].ctl = sp[0]; htab[pi].fdsock = last_fdsock; htab[pi].child_peb = hello.peb; htab[pi].exit_status = 0x103;
        htab[ti].pid = pid; htab[ti].ctl = sp[0]; htab[ti].attrs = pi;
        *(u64 *)A(0) = I2H(pi); *(u64 *)A(1) = I2H(ti);
        if (clientid) { clientid[0] = hello.pid; clientid[1] = hello.tid; }
        *(u32 *)(ci + 8) = 6; *(u32 *)(ci + 0x10) = 0; *(u64 *)(ci + 0x18) = 0; *(u64 *)(ci + 0x20) = 0;
        *(u64 *)(ci + 0x28) = hello.params; *(u64 *)(ci + 0x38) = hello.peb; *(u32 *)(ci + 0x40) = 0;
        if (trace) fprintf(stderr, "   spawned child pid %d peb %#lx for %s\n", pid, hello.peb, img);
        return ST_OK;
    }

    if (IS("NtCreateProcessEx") || IS("NtCreateProcess")) {
        struct handle *sh = h_get(A(5)); if (!sh || sh->type != H_SECTION) return ST_INVALID_HANDLE;
        struct hello_msg hello; int spctl; pid_t pid;
        if (spawn_child(sh->path, NULL, 0, NULL, 0, &hello, &spctl, &pid, NULL)) return ST_NO_MEMORY;
        int pi = h_alloc(H_PROCESS); htab[pi].pid = pid; htab[pi].ctl = spctl; htab[pi].fdsock = last_fdsock; htab[pi].child_peb = hello.peb; htab[pi].exit_status = 0x103;
        htab[pi].attrs = hello.tid; *(u64 *)A(0) = I2H(pi); *(u64 *)(teb + 0x28) = hello.peb;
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
            if (process_vm_readv(sp->pid, &l, 1, &rv, 1, 0) != (ssize_t)sizeof rh || rh.type == H_NONE || rh.type == H_RESV) { PTR("dup pull idx %d from pid %d failed\n", ri, sp->pid); return ST_INVALID_HANDLE; }
            int nfd = -1;
            if (rh.fd >= 0) { int pfd = (int)syscall(SYS_pidfd_open, sp->pid, 0); nfd = pfd >= 0 ? (int)syscall(SYS_pidfd_getfd, pfd, rh.fd, 0) : -1; if (pfd >= 0) close(pfd);
                if (nfd < 0) { PTR("dup pull fd %d from pid %d: %s\n", rh.fd, sp->pid, strerror(errno)); return ST_ACCESS_DENIED; } }
            int sig = rh.signaled;
            if (rh.type == H_EVENT && !rh.base && rh.sigp) { struct iovec l2 = { &sig, sizeof sig }, r2 = { rh.sigp, sizeof sig }; process_vm_readv(sp->pid, &l2, 1, &r2, 1, 0); }
            if ((rh.type == H_SEMA || rh.type == H_MUTANT) && rh.base) { struct handle oh; struct iovec l2 = { &oh, sizeof oh }, r2 = { &htab[(long)rh.base - 1], sizeof oh }; if (process_vm_readv(sp->pid, &l2, 1, &r2, 1, 0) == (ssize_t)sizeof oh) sig = oh.signaled; }
            u8 *nb = NULL; if (rh.type == H_EVENT && rh.base && nfd >= 0) { nb = mmap(0, 4096, PROT_READ | PROT_WRITE, MAP_SHARED, nfd, 0); if (nb == MAP_FAILED) nb = NULL; }
            if (!out) { if (nfd >= 0) close(nfd); return ST_OK; }
            int i = h_alloc(rh.type); if (!i) { if (nfd >= 0) close(nfd); return ST_NO_MEMORY; }
            htab[i] = rh; htab[i].fd = nfd; htab[i].base = nb; htab[i].sigp = NULL; htab[i].dnames = NULL; htab[i].dn = htab[i].dpos = 0; memset(&htab[i].pe, 0, sizeof htab[i].pe);
            htab[i].signaled = sig; htab[i].inherit = ((u32)A(5) & 2) ? 1 : 0; htab[i].iocp = 0; htab[i].iocp_key = 0; htab[i].fdsock = 0; htab[i].ms = NULL;
            /* a mutant the source process already shares (mut_share) maps its memfd page; one it never shared cannot be reached, so the copy starts free */
            if (rh.type == H_MUTANT) { void *mb = nfd >= 0 ? mmap(0, 4096, PROT_READ | PROT_WRITE, MAP_SHARED, nfd, 0) : MAP_FAILED; htab[i].ms = mb != MAP_FAILED ? mb : calloc(1, sizeof(struct mstate)); }
            if ((u32)A(6) & 1) { int none = H_NONE; struct iovec l3 = { &none, sizeof none }, r3 = { &htab[ri].type, sizeof none }; process_vm_writev(sp->pid, &l3, 1, &r3, 1, 0); }
            PTR("dup pull idx %d type %d fd %d->%d path=%.60s from pid %d -> local %d\n", ri, rh.type, rh.fd, nfd, rh.path, sp->pid, i);
            *out = I2H(i); return ST_OK; } }
        struct handle *src = h_get(A(1)); u64 *out = (u64 *)A(3); if ((u32)A(6) & 1) hc_dupcs++;
        if (!src) return ST_INVALID_HANDLE; if (!out) { if (((u32)A(6) & 1) && src < &htab[MAXH-2] && src->type != H_OTHER) { if (src->fd >= 0) close(src->fd); src->type = H_NONE; } return ST_OK; }
        { struct handle *tp0 = h_get(A(2)); if (tp0 && tp0 != &htab[MAXH-1]) PTR("dup xproc src=0x%lx type=%d fd=%d path=%.60s\n", (unsigned long)A(1), src->type, src->fd, src->path); }
        if (src >= &htab[MAXH-2]) { int i = h_alloc(src == &htab[MAXH-1] ? H_PROCESS : H_THREAD); *out = I2H(i); return ST_OK; }
        { struct handle *tp = h_get(A(2)); if (tp && tp != &htab[MAXH-1] && tp->type == H_PROCESS && tp->pid > 0 && src->type == H_EVENT && !src->base) {
            /* cross-process event: move the signal state into a shared memfd page; every local alias (same sigp) follows */
            int mfd = (int)syscall(SYS_memfd_create, "ntevent", 1); u8 *b = mfd >= 0 && !ftruncate(mfd, 4096) ? mmap(0, 4096, PROT_READ | PROT_WRITE, MAP_SHARED, mfd, 0) : MAP_FAILED;
            if (b != MAP_FAILED) { *(int *)(b + 4) = *ev_sig(src); int *sp = src->sigp; H_EACH(k, 1) if (&htab[k] != src && htab[k].type == H_EVENT && sp && htab[k].sigp == sp) { htab[k].base = b; htab[k].fd = dup(mfd); }
                src->base = b; src->fd = mfd; } else if (mfd >= 0) close(mfd); }
          if (tp && tp != &htab[MAXH-1] && tp->type == H_PROCESS && tp->pid > 0 && (((src->type == H_SECTION || src->type == H_FILE || src->type == H_EVENT) && src->fd >= 0) || src->type == H_SEMA || src->type == H_MUTANT)) { if (src->type == H_MUTANT) mut_share(src); int ix = inject_handle(tp, src); PTR("dup inject type %d fd %d -> pid %d (tp idx %ld) fdsock %d: idx %d\n", src->type, src->fd, tp->pid, (long)(tp - htab), tp->fdsock, ix); if (ix) { *out = I2H(ix); if ((u32)A(6) & 1) { if (src->fd >= 0) close(src->fd); src->type = H_NONE; } return ST_OK; } } }
        if (src->type == H_EVENT && !src->base && !src->sigp) { src->sigp = malloc(sizeof(int)); *src->sigp = src->signaled; }
        if ((u32)A(6) & 1) { hc_dupcs_ign++; struct handle *tq = h_get(A(2)); if (tq && tq != &htab[MAXH-1]) hc_dupx_fall++; }
        int i = h_alloc(src->type); if (!i) return (NTSTATUS)0xC000009A; htab[i] = *src; if (src->fd >= 0) htab[i].fd = dup(src->fd); if (!((u32)A(6) & 4)) htab[i].inherit = ((u32)A(5) & 2) ? 1 : 0; *out = I2H(i);
        /* a duplicated semaphore is the same object: alias the copy to the original's count (a private copy of 'signaled' let two holders each
           consume the same release) -- unless the source is being closed, then the copy simply becomes the object */
        if (src->type == H_SEMA && !src->base && src->attrs != 0x55544852 && !((u32)A(6) & 1)) htab[i].base = (u8 *)(long)(src - htab + 1);
        if (((u32)A(6) & 1) && src->type != H_OTHER) { if (src->fd >= 0) close(src->fd); src->type = H_NONE; }  /* DUPLICATE_CLOSE_SOURCE: the object lives on in the copy */
        return ST_OK;
    }
    if (IS("NtOpenProcessToken") || IS("NtOpenProcessTokenEx") || IS("NtOpenThreadToken") || IS("NtOpenThreadTokenEx")) { if (IS("NtOpenThreadToken") || IS("NtOpenThreadTokenEx")) { struct handle *t = (i64)A(0) == -2 ? NULL : h_get(A(0)); if (!t || t->type != H_THREAD || !t->imptoken) return (NTSTATUS)0xC000007C; int i = h_alloc(H_TOKEN); *(u64 *)A(IS("NtOpenThreadToken") ? 3 : 4) = I2H(i); return ST_OK; } int i = h_alloc(H_TOKEN); *(u64 *)A(IS("NtOpenProcessToken") ? 2 : 3) = I2H(i); return ST_OK; }
    if (IS("NtDuplicateToken") || IS("NtFilterToken")) { struct handle *t = h_get(A(0)); if (!t || t->type != H_TOKEN) return ST_INVALID_HANDLE; int i = h_alloc(H_TOKEN); *(u64 *)A(5) = I2H(i); return ST_OK; }
    if (IS("NtAdjustPrivilegesToken") || IS("NtAdjustGroupsToken")) { struct handle *t = h_get(A(0)); if (!t || t->type != H_TOKEN) return ST_INVALID_HANDLE;  /* accepted, not enforced; PreviousState reported empty */
        if (A(4) && (u32)A(3) >= 4) *(u32 *)A(4) = 0; if (A(5)) *(u32 *)A(5) = 4; return ST_OK; }
    if (IS("NtSetInformationToken")) { struct handle *t = h_get(A(0)); return t && t->type == H_TOKEN ? ST_OK : ST_INVALID_HANDLE; }  /* sandbox sets TokenDefaultDacl/IntegrityLevel on the restricted token: accept, tokens are not enforced */
    if (IS("NtQuerySecurityObject")) { /* minimal self-relative SD: owner/group S-1-5-18, empty DACL/SACL (sandbox AlternateDesktop/GetSecurityInfo) */
        u32 si = (u32)A(1), len = (u32)A(3), need = 20; u8 sd[64] = { 1, 0 }; u16 ctl = 0x8000;
        static const u8 sys[12] = { 1, 1, 0, 0, 0, 0, 0, 5, 18, 0, 0, 0 }, acl[8] = { 2, 0, 8, 0, 0, 0, 0, 0 };
        if (si & 1) { *(u32 *)(sd + 4) = need; memcpy(sd + need, sys, 12); need += 12; }
        if (si & 2) { *(u32 *)(sd + 8) = need; memcpy(sd + need, sys, 12); need += 12; }
        if (si & 0x18) { ctl |= 0x10; *(u32 *)(sd + 12) = need; memcpy(sd + need, acl, 8); need += 8; }
        if (si & 4) { ctl |= 0x4; *(u32 *)(sd + 16) = need; memcpy(sd + need, acl, 8); need += 8; }
        *(u16 *)(sd + 2) = ctl; if (A(4)) *(u32 *)A(4) = need;
        if (len < need) return 0xC0000023; memcpy((void *)A(2), sd, need); return ST_OK; }
    if (IS("NtSetSecurityObject")) return ST_OK;  /* not enforced */
    if (IS("NtQueryInformationToken")) {
        u32 cls = (u32)A(1), blen = (u32)A(3); u8 *b = (u8 *)A(2); u32 need = 0;
        static const u8 sid[16] = {1,2,0,0,0,0,0,5, 32,0,0,0, 32,2,0,0}; /* S-1-5-32-544 */
        switch (cls) {
        case 1: need = 8 + 16; if (blen >= need) { memset(b, 0, need); *(u64 *)b = (u64)(b + 16); memcpy(b + 16, sid, 16); *(u64 *)(b+8)=0; } break; /* TokenUser */
        case 8: need = 4; if (blen >= need) *(u32 *)b = 1; break;          /* TokenType primary */
        case 9: need = 4; if (blen >= need) *(u32 *)b = 0; break;          /* impersonation level */
        case 20: need = 4; if (blen >= need) *(u32 *)b = 1; break;         /* TokenElevation */
        case 2: need = 8; if (blen >= need) *(u64 *)b = 0; break;   /* TokenGroups: empty; >= offsetof(TOKEN_GROUPS, Groups) or wow64 NtQueryInformationToken computes a negative SID length */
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
        case 25: need = 8 + 12; if (blen >= need) { memset(b, 0, need); *(u64 *)b = (u64)(b + 16); u8 *q = b + 16; q[0]=1; q[1]=1; q[7]=16; *(u32 *)(q+8)=0x2000; *(u32 *)(b+8)=0x20; } break; /* integrity medium */
        default: return ST_NOTIMPL;
        }
        if (A(4)) *(u32 *)A(4) = need;
        return blen < need ? 0xC0000023 : ST_OK;  /* STATUS_BUFFER_TOO_SMALL like the real kernel (advapi32 CreateProcessAsUser and chromium's GetTokenInformation wrapper insist on it) */
    }
    if (IS("NtFlushInstructionCache") || IS("NtYieldExecution") || IS("NtTestAlert") || IS("NtSetEaFile")) return ST_OK;

    if (IS("NtAddAtom") || IS("NtFindAtom")) {
        u16 *nm = (u16 *)A(0); u32 len = (u32)A(1); u16 *outatom = (u16 *)A(2); int add = IS("NtAddAtom");
        static struct { char name[256]; u16 atom; int refs; } atoms[2048]; static int natoms; static u16 nextatom = 0xC000;
        char key[256]; if (len / 2 >= sizeof key) return (NTSTATUS)0xC0000106; u16_to_ascii(nm, len / 2, key, sizeof key);
        if (len == 0) return ST_INVALID_PARAM;
        if (len == 4 && nm[0] == '#') { }
        for (int i = 0; i < natoms; i++) if (!strcasecmp(atoms[i].name, key)) { if (add) atoms[i].refs++; if (outatom) *outatom = atoms[i].atom; return ST_OK; }
        if (!add) return ST_NOT_FOUND;
        if (natoms >= 2048) return ST_NO_MEMORY;
        snprintf(atoms[natoms].name, sizeof atoms[natoms].name, "%s", key); atoms[natoms].atom = nextatom++; atoms[natoms].refs = 1;
        if (outatom) *outatom = atoms[natoms].atom; natoms++; return ST_OK;
    }
    if (IS("NtDeleteAtom")) return ST_OK;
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
                *(u32 *)(p + 0x38) = isdir ? 0x10 : 0x80; *(u32 *)(p + 0x3c) = nl * 2;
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
            u8 tmpc[0x4d0], tmpe[0x98]; memcpy(tmpc, uctx, 0x4d0); memcpy(tmpe, uer, 0x98);
            memset(cx, 0, 0x5c0); memcpy(cx, tmpc, 0x4d0); memcpy(er, tmpe, 0x98);
            *(u64 *)mf = *(u64 *)(cx + 0xf8); *(u64 *)(mf + 8) = 0x33; *(u64 *)(mf + 0x10) = *(u32 *)(cx + 0x44); *(u64 *)(mf + 0x18) = rsp0; *(u64 *)(mf + 0x20) = 0x2b;
            r[REG_RIP] = (greg_t)disp; r[REG_RSP] = (greg_t)fr; r[REG_RCX] = (greg_t)cx; r[REG_RDX] = (greg_t)er;
            return (NTSTATUS)0x7fffffff;
        }
    }
    if (IS("NtRaiseException")) { u8 *er = (u8 *)A(0); fprintf(stderr, "[fatal] NtRaiseException code=%#x flags=%#x addr=%#lx nparams=%u first=%d\n", *(u32 *)er, *(u32 *)(er + 4), *(u64 *)(er + 0x10), *(u32 *)(er + 0x18), (int)(u8)A(2)); { u64 sb = user_sb, sl = user_sl; u8 *cx = (u8 *)A(1); fprintf(stderr, "[fatal]   ctx rsp=%#llx rip=%#llx teb stack %#llx..%#llx\n", *(unsigned long long *)(cx + 0x98), *(unsigned long long *)(cx + 0xf8), (unsigned long long)sl, (unsigned long long)sb);
        if (wow64) { u8 *tb; __asm__ volatile("mov %%gs:0x30,%0" : "=r"(tb)); u8 *t32 = tb + 0x2000; u8 *cpu = *(u8 **)(tb + 0x1488);
            fprintf(stderr, "[fatal]   teb64=%p teb32 ExceptionList=%#x StackBase=%#x StackLimit=%#x DeallocationStack=%#x", tb, *(u32 *)t32, *(u32 *)(t32 + 4), *(u32 *)(t32 + 8), *(u32 *)(t32 + 0xe0c));
            if (cpu) fprintf(stderr, " ctx32 eip=%#x esp=%#x ebp=%#x", *(u32 *)(cpu + 4 + 0xb8), *(u32 *)(cpu + 4 + 0xc4), *(u32 *)(cpu + 4 + 0xb4));
            fprintf(stderr, " fiber=%#x\n", *(u32 *)(t32 + 0x10));
            for (u32 f = *(u32 *)t32, n = 0; f && f != 0xffffffffu && n < 12; n++) { fprintf(stderr, "    seh32 %#x handler %#x\n", f, mem_readable((void *)(u64)f, 8) ? *(u32 *)(u64)(f + 4) : 0); if (!mem_readable((void *)(u64)f, 8)) break; f = *(u32 *)(u64)f; } }
        u64 *sp = (u64 *)*(u64 *)(cx + 0x98); for (int k = 0; k < 400 && (u64)(sp + k) < sb; k++) { u64 v = sp[k]; u64 off = 0; const char *mn = mod_for(v, &off); if (strcmp(mn, "?")) fprintf(stderr, "    [%#llx] %s+%#llx\n", (unsigned long long)(u64)(sp + k), mn, (unsigned long long)off); } }
        jobs_on_exit(); _exit(99); }
    if (IS("NtRaiseHardError")) { fprintf(stderr, "[fatal] NtRaiseHardError status=%#x\n", (u32)A(0));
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
            *(u32 *)(b + 0x148) = 4096; *(u32 *)(b + 0x144) = 156250; *(u32 *)(b + 0x14c) = 0x100000;
            *(u32 *)(b + 0x158) = 0x10000; *(u64 *)(b + 0x160) = 0x10000; *(u64 *)(b + 0x168) = 0x7ffffffeffffull;
            *(u64 *)(b + 0x170) = 1; b[0x178] = 1;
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
                *(u32 *)(b + 0x128) = 156250; *(u32 *)(b + 0x12c) = 4096; *(u32 *)(b + 0x130) = 0x100000;
                *(u32 *)(b + 0x13c) = 0x10000; *(u32 *)(b + 0x140) = 0x10000; *(u32 *)(b + 0x144) = 0x7ffeffff;
                *(u32 *)(b + 0x148) = 1; b[0x14c] = 1;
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
extern void *nt_handlers[32];
/* host tid -> {fs base, gs base} for nt_sig_entry. Open addressing on tid & 4095; a dead thread's key becomes a tombstone (~0) so probe chains of
   live entries never see an empty slot. Writers serialise on nt_tm_lk; the signal path only reads its own (already published) entry. */
extern u32 nt_tm_tid[4096]; extern u64 nt_tm_fs[4096], nt_tm_gs[4096];
#include <pthread.h>
static pthread_mutex_t nt_tm_lk = PTHREAD_MUTEX_INITIALIZER;
static void nt_tmap_set(u32 tid, u64 fs, u64 gs, int del)
{
    pthread_mutex_lock(&nt_tm_lk); u32 i = tid & 4095, ins = ~0u;
    for (int k = 0; k < 4096; k++, i = (i + 1) & 4095) { u32 v = nt_tm_tid[i]; if (v == tid) { ins = i; break; } if (v == ~0u && ins == ~0u) ins = i; if (!v) { if (ins == ~0u) ins = i; break; } }
    if (ins != ~0u && del) { if (nt_tm_tid[ins] == tid) __atomic_store_n(&nt_tm_tid[ins], ~0u, __ATOMIC_RELEASE); }
    else if (ins != ~0u) { nt_tm_fs[ins] = fs; nt_tm_gs[ins] = gs; __atomic_store_n(&nt_tm_tid[ins], tid, __ATOMIC_RELEASE); }
    pthread_mutex_unlock(&nt_tm_lk);
}
static void nt_tmap_self(u64 gs, int del) { u64 fs = 0; syscall(SYS_arch_prctl, ARCH_GET_FS, &fs); nt_tmap_set((u32)syscall(SYS_gettid), fs, gs, del); }
static int nt_baton_enter(void); static void nt_baton_leave(int took);
static NTSTATUS ntgpu_syscall(struct sc *c);   /* gpu.inc: private service 0xFEE (GPU bridge transport) */
extern char nt_stub_start[], nt_stub_end[];
__asm__(".data\n.globl nt_fs_base\nnt_fs_base: .quad 0\n.globl nt_gs_base\nnt_gs_base: .quad 0\n"
        ".globl nt_tm_tid\n.align 64\nnt_tm_tid: .fill 4096,4,0\n.globl nt_tm_fs\nnt_tm_fs: .fill 4096,8,0\n.globl nt_tm_gs\nnt_tm_gs: .fill 4096,8,0\n"
        ".globl nt_vdso_lo\nnt_vdso_lo: .quad 0\n.globl nt_vdso_hi\nnt_vdso_hi: .quad 0\n.globl nt_wow_sel\nnt_wow_sel: .quad 0\n"
        ".globl nt_handlers\n.align 8\nnt_handlers: .fill 32,8,0\n"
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
        "  movl $186, %eax\n  syscall\n  movl %eax, %edx\n  andl $4095, %edx\n  movl $4096, %r8d\n  leaq nt_tm_tid(%rip), %rcx\n"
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
static void sigsys_handler(int sig, siginfo_t *si, void *ctx)
{
    ucontext_t *uc = ctx; greg_t *r = uc->uc_mcontext.gregs;
    sud_selector = ALLOW;
    int slow = slow_on(); u64 sl_t0 = 0, sl_t1 = 0, sl_w0 = 0; char sl_path[200]; sl_path[0] = 0;
    if (slow) { sl_t0 = slow_now(); u32 i0 = (u32)r[REG_RAX]; slow_name = i0 < 8192 && sysnames[i0] ? sysnames[i0] : "NtUnknown"; }
    { u32 id0 = (u32)r[REG_RAX]; if (ut_fast(id0, r)) { nt_scstat(id0, 1);
        if (slow) { u64 d = slow_now() - sl_t0; slow_fast_ns += d; slow_calls++;
            if (d >= slow_ns && (slow_block || !slow_blocking(slow_name))) { char b[200]; int n = snprintf(b, sizeof b, "[slow %u %s] %s [fast] run=%.1fms\n", slow_gettid(), ntk_my_name(), slow_name, d / 1e6); write(2, b, n); }
            slow_summary(sl_t0 + d); }
        sud_selector = BLOCK; return; } nt_scstat(id0, 0); }
    if (slow) { sl_w0 = slow_bw_ns; slow_last_wait = 0; }
    int took = nt_baton_enter();   /* guest user code runs without the baton; every syscall takes it (NtCallbackReturn longjmps out still holding it) */
    if (slow) { sl_t1 = slow_now(); slow_holder_svc = slow_name; slow_holder_tid = slow_gettid(); }
    ut_note_regs(r);
    ut_preempt();
    u64 save_sb = *(u64 *)(teb + 8), save_sl = *(u64 *)(teb + 0x10); user_sb = save_sb; user_sl = save_sl; if (alt_hi) { *(u64 *)(teb + 8) = alt_hi; *(u64 *)(teb + 0x10) = alt_lo; }
    u32 id = (u32)r[REG_RAX];
    if (getenv("NT_ENTRY")) { char b[80]; int n = snprintf(b, sizeof b, "ENTRY id=%#x rip=%#llx rsp=%#llx\n", id, (unsigned long long)r[REG_RIP], (unsigned long long)r[REG_RSP]); write(2, b, n); }
    { extern void wle_arm_ext(u64); static int wa = -1; if (wa < 0) wa = getenv("NT_WATCHLE32") != NULL; if (wa && teb && *(u64 *)(teb + 0x1488)) wle_arm_ext((u64)teb); }
    { extern void wrd_arm_ext(u64); if (teb && *(u64 *)(teb + 0x1488)) wrd_arm_ext((u64)teb); }
    { extern void k32_fwdpatch_ext(u64); if (teb && *(u64 *)(teb + 0x1488)) k32_fwdpatch_ext((u64)teb); }
    /* WoW64 stack growth: reservations are mapped RW up front, so no guard page ever lowers TEB32 StackLimit (the
       kernel's MiCheckForUserStackOverflow). Fibers (CreateFiber + SwitchToFiber) reload the committed limit, and 32-bit
       RtlDispatchException then rejects SEH frames below it (EXCEPTION_STACK_INVALID, e.g. OutputDebugString in Wow.exe).
       Widen StackLimit to the whole reservation at every syscall entry, as threads.inc does for 64-bit TEBs. */
    if (teb && *(u64 *)(teb + 0x1488)) { u8 *t32 = (u8 *)teb + 0x2000; u32 sb = *(u32 *)(t32 + 4), sl = *(u32 *)(t32 + 8), ds = *(u32 *)(t32 + 0xe0c);
        if (ds && ds < sl && sl <= sb && sb - ds <= 0x10000000u) *(u32 *)(t32 + 8) = ds + 0x1000; }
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
    struct sc c; c.r = r;
    c.a[0] = r[REG_R10]; c.a[1] = r[REG_RDX]; c.a[2] = r[REG_R8]; c.a[3] = r[REG_R9];
    u64 *sp = (u64 *)r[REG_RSP];
    { u64 lim = 0x1000 - ((u64)sp & 0xfff); /* bytes left in sp's page */
      int ok_all = (lim >= 17*8); if (!ok_all) { unsigned char vec; u64 pg = ((u64)sp & ~0xfffULL) + 0x1000; ok_all = (mincore((void *)pg, 1, &vec) == 0); }
      for (int i = 4; i < 16; i++) c.a[i] = (ok_all || (u64)(i - 4 + 5) * 8 < lim) ? sp[i - 4 + 5] : 0; }
    const char *name = id < 8192 && sysnames[id] ? sysnames[id] : "NtUnknown";
    NTSTATUS st; u64 kret = 0; int kdone = 0;
    if (id >= 0x1000) { if (!getenv("NT_WIN32K")) st = (NTSTATUS)0xC000001C; else { sud_selector = BLOCK; st = ntk_syscall(id, c.a, &kret); sud_selector = ALLOW; if (st == 0) { kdone = 1; } } }
    else if (id == 0xFEE) st = ntgpu_syscall(&c);
    else { if (slow) { struct handle *sh = c.a[0] ? h_get(c.a[0]) : NULL; if (sh && sh != &htab[MAXH-1] && sh->path[0]) snprintf(sl_path, sizeof sl_path, "%s", sh->path); }
           h_cursys = name; h_cursp = sp; h_allocfail = 0; st = do_syscall(name, &c, uc); if (h_allocfail && st == ST_OK) st = (NTSTATUS)0xC000009A; /* STATUS_INSUFFICIENT_RESOURCES */ }
    if (st == (NTSTATUS)0x7fffffff) { if (trace) fprintf(stderr, "[sys] %s -> context switch rip=%#llx\n", name, (unsigned long long)r[REG_RIP]); }
    else {
        if (trace) {
            if (kdone) fprintf(stderr, "[sys] %s(%#lx,%#lx,%#lx,%#lx) = %#x ret=%#lx\n", name, c.a[0], c.a[1], c.a[2], c.a[3], (u32)st, (unsigned long)kret); else
            fprintf(stderr, "[sys:%d] %s(%#lx,%#lx,%#lx,%#lx) = %#x\n", (int)syscall(SYS_gettid), name, c.a[0], c.a[1], c.a[2], c.a[3], (u32)st);
        }
        { static int sto = -1; static u32 stv; if (sto < 0) { const char *e = getenv("NT_STTRACE"); sto = e != NULL; if (e) stv = (u32)strtoul(e, NULL, 16); }  /* NT_STTRACE=c0000023: log every syscall returning that status; NT_STTRACE=0: every non-success status */
          if (sto && (stv ? (u32)st == stv : ((u32)st >= 0x80000000u && (u32)st != 0xC0000034u))) fprintf(stderr, "[sttrace %d/%ld] %s(%#lx,%#lx,%#lx,%#lx,%#lx,%#lx) = %#x\n", (int)getpid(), syscall(SYS_gettid), name, c.a[0], c.a[1], c.a[2], c.a[3], c.a[4], c.a[5], (u32)st); }
        if (st == ST_NOTIMPL) {   /* tally by service; NT_UNIMPL=1 prints the table at exit. A runaway loop of unimplemented calls still aborts. */
            static struct { char n[40]; int c; } un[96]; static int nun; int k = 0; while (k < nun && strcmp(un[k].n, name)) k++;
            if (k == nun && nun < 96) { snprintf(un[nun].n, 40, "%s", name); nun++; if (getenv("NT_UNIMPL")) fprintf(stderr, "[unimpl] %s(%#lx,%#lx,%#lx,%#lx,%#lx,%#lx)\n", name, c.a[0], c.a[1], c.a[2], c.a[3], c.a[4], c.a[5]); } if (k < nun) un[k].c++;
            if (++nunimpl > 5000000) { fprintf(stderr, "too many unimplemented\n"); _exit(97); } }
        r[REG_RAX] = kdone ? (greg_t)kret : (greg_t)(u32)st; if (!kdone && st < 0) r[REG_RAX] = (greg_t)(int64_t)st & 0xffffffff;
    }
    *(u64 *)(teb + 8) = save_sb; *(u64 *)(teb + 0x10) = save_sl;
    if (slow) { u64 t2 = slow_now(), wait = slow_bw_ns - sl_w0, run = t2 - sl_t1; slow_run_ns += run; slow_calls++;
        if ((wait >= slow_ns || run >= slow_ns) && (slow_block || !slow_blocking(name))) {
            int oi = slow_oa_arg(name); if (oi >= 0 && st >= 0 && c.a[oi]) slow_oa_name(c.a[oi], sl_path, sizeof sl_path);
            char b[600]; int n = snprintf(b, sizeof b, "[slow %u %s] %s wait=%.1fms run=%.1fms st=%#x holder=%u:%s args=(%#lx,%#lx,%#lx,%#lx,%#lx,%#lx)%s%s\n", slow_gettid(), ntk_my_name(), name,
                                          wait / 1e6, run / 1e6, (u32)st, slow_last_holder, slow_last_holder_svc ? slow_last_holder_svc : "-", c.a[0], c.a[1], c.a[2], c.a[3], c.a[4], c.a[5], sl_path[0] ? " path=" : "", sl_path);
            write(2, b, n); }
        slow_summary(t2); slow_name = NULL; }
    nt_baton_leave(took);
    sud_selector = BLOCK;
}


static int deliver_nt_exception(ucontext_t *uc, int sig, siginfo_t *si)
{
    greg_t *r = uc->uc_mcontext.gregs; u64 rip = r[REG_RIP];
    /* a rip in no known module is normally a host (ntlayer) fault, but 32-bit code is always guest: a call through a dead pointer
       (Wow's exit-time VEH calls 0x8950fce4) or into manually mapped code faults there, and Windows dispatches that AV like any other */
    u64 off; const char *mn = mod_for(rip, &off); if (!strcmp(mn, "?") && (r[REG_CSGSFS] & 0xffff) != 0x23) return 0;
    static u64 disp; if (!disp) disp = (u64)find_export(ntdll_img, "KiUserExceptionDispatcher"); if (!disp) return 0;
    u32 code = sig == SIGSEGV || sig == SIGBUS ? 0xC0000005 : sig == SIGFPE ? (si->si_code == FPE_INTDIV ? 0xC0000094 : 0xC000008E) : sig == SIGILL ? 0xC000001D : sig == SIGTRAP ? 0x80000003 : 0xC0000005;
    u64 fr = ((u64)r[REG_RSP] - 0x80 - 0x5c0) & ~0xfull; u8 *cx = (u8 *)fr, *er = cx + 0x4f0, *mf = cx + 0x590;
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
    if (code == 0xC0000005) { *(u32 *)(er + 0x18) = 2; *(u64 *)(er + 0x20) = (r[REG_ERR] & 0x10) ? 8 : (r[REG_ERR] & 2) ? 1 : 0; *(u64 *)(er + 0x28) = (u64)si->si_addr; }
    if (code == 0x80000003) { *(u64 *)(er + 0x10) = rip - 1; *(u64 *)(cx + 0xf8) = rip - 1; }
    *(u64 *)mf = rip; *(u64 *)(mf + 8) = 0x33; *(u64 *)(mf + 0x10) = r[REG_EFL]; *(u64 *)(mf + 0x18) = r[REG_RSP]; *(u64 *)(mf + 0x20) = 0x2b;
    /* fault in 32-bit (WoW64) code: like KiDispatchException for a compat-mode trap frame, the CONTEXT carries SegCs=0x23
       and the 32-bit registers, the frame stays on the 32-bit stack, and the 64-bit KiUserExceptionDispatcher runs in long
       mode; ntdll calls Wow64PrepareForException, which moves the frame to the 64-bit stack held in r14 (wow64cpu keeps it
       there while 32-bit code runs) and BTCpuResetToConsistentState stores the 32-bit state and reflects it to the guest. */
    if ((r[REG_CSGSFS] & 0xffff) == 0x23) {
        *(u16 *)(cx + 0x38) = 0x23; *(u16 *)(cx + 0x3a) = 0x2b; *(u16 *)(cx + 0x3c) = 0x2b; *(u16 *)(cx + 0x3e) = 0x63; *(u16 *)(cx + 0x40) = 0x2b; *(u16 *)(cx + 0x42) = 0x2b;
        *(u64 *)(mf + 8) = 0x23;
        r[REG_CSGSFS] = (r[REG_CSGSFS] & ~0xffffULL) | 0x33;
        static int n32; if (++n32 <= 6) fprintf(stderr, "[seh] 32-bit exception %#x at eip %#llx (r14=%#llx) -> wow64\n", code, (unsigned long long)rip, (unsigned long long)r[REG_R14]);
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
    static int nexc; if (++nexc <= 6) fprintf(stderr, "[seh] dispatching exception %#x at %s+%#llx addr=%p to KiUserExceptionDispatcher\n", code, mn, (unsigned long long)off, si->si_addr);
    r[REG_RIP] = (greg_t)disp; r[REG_RSP] = (greg_t)fr; r[REG_RCX] = (greg_t)cx; r[REG_RDX] = (greg_t)er;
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
static void sigsegv_handler_inner(int sig, siginfo_t *si, void *ctx);
static void sigsegv_handler(int sig, siginfo_t *si, void *ctx)
{
    sud_selector = ALLOW; int took = nt_baton_enter(); char sel;
    sigsegv_handler_inner(sig, si, ctx);
    sel = sud_selector; sud_selector = ALLOW; nt_baton_leave(took); sud_selector = sel;
}
static void sigsegv_handler_inner(int sig, siginfo_t *si, void *ctx)
{
    sud_selector = ALLOW;
    if (sig == SIGTRAP && wrd_trap(((ucontext_t *)ctx)->uc_mcontext.gregs)) { sud_selector = BLOCK; return; }
    if (sig == SIGSEGV && wrd_segv(((ucontext_t *)ctx)->uc_mcontext.gregs, si)) { sud_selector = BLOCK; return; }
    if (sig == SIGTRAP && wle_trap(((ucontext_t *)ctx)->uc_mcontext.gregs, si)) { sud_selector = BLOCK; return; }
    if (sig == SIGSEGV && wle_segv(((ucontext_t *)ctx)->uc_mcontext.gregs, si)) { sud_selector = BLOCK; return; }
    write(2, "<SEGV>\n", 7);
    ucontext_t *uc = ctx; greg_t *r = uc->uc_mcontext.gregs;
    u64 rip = r[REG_RIP];
    /* readability probe: /dev/null's write never touches the buffer, so it reported rip=0 as readable and the
       decode below faulted inside this handler; process_vm_readv on ourselves really reads */
    int rip_ok = mem_readable((void *)rip, 2);
    if (sig == SIGTRAP && ntk_bp_trap(r, si->si_code)) { sud_selector = BLOCK; return; }
    if (sig == SIGTRAP) { static int ntrap; if (++ntrap <= 5) fprintf(stderr, "[ntk] int3 breakpoint trap ignored at %#llx\n", (unsigned long long)rip); sud_selector = BLOCK; return; }
    if (sig == SIGSEGV && rip_ok) {
        u8 *ib = (u8 *)rip; int o = 0, rex = 0; if ((ib[0] & 0xf0) == 0x40) { rex = ib[0]; o = 1; }
        if (ib[o] == 0x0f && (ib[o + 1] == 0x20 || ib[o + 1] == 0x22) && (ib[o + 2] & 0xc0) == 0xc0) {
            static const int regmap[16] = { REG_RAX, REG_RCX, REG_RDX, REG_RBX, REG_RSP, REG_RBP, REG_RSI, REG_RDI, REG_R8, REG_R9, REG_R10, REG_R11, REG_R12, REG_R13, REG_R14, REG_R15 };
            int rm = (ib[o + 2] & 7) | ((rex & 1) << 3);
            if (ib[o + 1] == 0x20) r[regmap[rm]] = 0;
            r[REG_RIP] = rip + o + 3; sud_selector = BLOCK; return;
        }
    }
    if (sig == SIGSEGV && rip_ok && (u64)si->si_addr < 0x10000 && (si->si_code == 1 || si->si_code == 128)) { u8 *ib = (u8 *)rip; for (int k = 0; k < 4; k++) if (ib[k] == 0x65) { sud_selector = BLOCK; return; } }
    if (sig == SIGSEGV && rip_ok && *(u16 *)rip == 0x2ccd) { static int n2c; if (++n2c <= 5) fprintf(stderr, "[ntk] kernel assertion trap (int 0x2c) at %#llx\n", (unsigned long long)rip); r[REG_RIP] = rip + 2; sud_selector = BLOCK; return; }
    if (sig == SIGSEGV && rip_ok && *(u16 *)rip == 0x2dcd) {
        u32 svc = (u32)r[REG_RAX];
        u32 dl = (u32)r[REG_RDX]; char *dp = (char *)r[REG_RCX];
        if ((svc == 1 || svc == 2) && dl < 4096 && mem_readable(dp, dl)) { fprintf(stderr, "[dbg] %.*s", (int)dl, dp); fflush(stderr);
            const char *ms = getenv("NT_MEMSCAN"), *ma = getenv("NT_MEMSCAN_AT"); if (ms && ma && memmem(dp, dl, ma, strlen(ma))) memscan_dump(ms); }
        else { fprintf(stderr, "[dbg-svc %u len=%u ptr=%p]\n", svc, dl, dp); }
        r[REG_RAX] = 0; r[REG_RIP] = rip + 3; sud_selector = BLOCK; return;
    }
    const char *mod = "?"; u64 off = rip;
    if ((sig == SIGSEGV || sig == SIGBUS || sig == SIGFPE || sig == SIGILL) && deliver_nt_exception(uc, sig, si)) return;
    mod = mod_for(rip, &off);
    fprintf(stderr, "[SEGV pid=%d child=%d] sig=%d addr=%p rip=%#llx (%s+%#llx) rsp=%#llx rax=%#llx rcx=%#llx rdx=%#llx\n", (int)getpid(), child_mode, sig, si->si_addr, (unsigned long long)rip, mod, (unsigned long long)off, (unsigned long long)r[REG_RSP], (unsigned long long)r[REG_RAX], (unsigned long long)r[REG_RCX], (unsigned long long)r[REG_RDX]);
    { u64 gt; __asm__ volatile("movq %%gs:0x48, %0" : "=r"(gt)); fprintf(stderr, "   thread linux_tid=%ld nt_tid=%u main_tid=%d\n", (long)syscall(SYS_gettid), (u32)gt, (int)getpid());
      FILE *mf = fopen("/proc/self/maps", "r"); char ml[400]; u64 sp = (u64)r[REG_RSP]; while (mf && fgets(ml, sizeof ml, mf)) { u64 st, en; if (sscanf(ml, "%lx-%lx", &st, &en) == 2 && sp >= st && sp < en) fprintf(stderr, "   STACKMAP %s", ml); } if (mf) fclose(mf); }
    if (sig == SIGBUS) { FILE *mf = fopen("/proc/self/maps", "r"); char ml[400]; u64 fa = (u64)si->si_addr; u64 hb = (u64)r[REG_RBX]; while (mf && fgets(ml, sizeof ml, mf)) { u64 st, en; if (sscanf(ml, "%lx-%lx", &st, &en) == 2 && ((fa + 0x20000 >= st && fa <= en + 0x20000) || (hb >= st && hb < en))) fprintf(stderr, "   MAP %s", ml); } if (mf) fclose(mf); fprintf(stderr, "   si_code=%d\n", si->si_code); }
    if (rip_ok) { u8 *ib = (u8 *)rip; fprintf(stderr, "   code@rip:"); for (int k = 0; k < 16; k++) fprintf(stderr, " %02x", ib[k]); fprintf(stderr, "\n   regs: rbx=%#llx rsi=%#llx rdi=%#llx rbp=%#llx r8=%#llx r9=%#llx\n", (unsigned long long)r[REG_RBX], (unsigned long long)r[REG_RSI], (unsigned long long)r[REG_RDI], (unsigned long long)r[REG_RBP], (unsigned long long)r[REG_R8], (unsigned long long)r[REG_R9]); }
    u64 *sp = (u64 *)r[REG_RSP]; if (!mem_readable(sp, 64)) { jobs_on_exit(); _exit(139); } for (int i = 0; i < 4; i++) { u64 o2 = 0; const char *m2 = mod_for(sp[i], &o2); fprintf(stderr, "  [rsp+%d]=%#llx (%s+%#llx)\n", i*8, (unsigned long long)sp[i], m2, (unsigned long long)o2); }
    if (wow64) { u8 *c = wow_cpu_of(teb); fprintf(stderr, "  cs=%#llx", (unsigned long long)(r[REG_CSGSFS] & 0xffff)); if (c) fprintf(stderr, " cpu flags=%#x Eip=%#x Esp=%#x Ebp=%#x Eax=%#x Cs=%#x Ss=%#x Fs=%#x", *(u16 *)c, *(u32 *)(c + 4 + 0xb8), *(u32 *)(c + 4 + 0xc4), *(u32 *)(c + 4 + 0xb4), *(u32 *)(c + 4 + 0xb0), *(u32 *)(c + 4 + 0xbc), *(u32 *)(c + 4 + 0xc8), *(u32 *)(c + 4 + 0x90)); fprintf(stderr, "\n"); }
    if (wow64 && (r[REG_CSGSFS] & 0xffff) == 0x23 && mem_readable(sp, 256)) { u32 *s32 = (u32 *)sp; fprintf(stderr, "  32-bit stack:"); for (int i = 0; i < 64; i++) { u64 o2; const char *m2 = mod_for(s32[i], &o2); if (strcmp(m2, "?")) fprintf(stderr, " [esp+%#x]=%s+%#llx", i * 4, m2, (unsigned long long)o2); } fprintf(stderr, "\n"); if (mem_readable((u8 *)sp - 0x40, 0x140)) { u32 *w = (u32 *)((u8 *)sp - 0x40); for (int i = 0; i < 80; i++) fprintf(stderr, "%s%08x", i % 8 ? " " : i ? "\n  raw " : "  raw ", w[i]); fprintf(stderr, "  (from esp-0x40)\n"); } for (int i = 0; i < nmods; i++) if (mods[i].base < 0x100000000ull) fprintf(stderr, "  mod %s %#llx\n", mods[i].name, (unsigned long long)mods[i].base); }
    if (0) { char *cp = (char *)sp; for (int i = 0; i < 0x300; i++) { if (cp[i] >= 32 && cp[i] < 127) fputc(cp[i], stderr); else if (cp[i] == 10) fputc(10, stderr); } fputc(10, stderr); }
    jobs_on_exit(); _exit(139);
}
#include "ntk.inc"
#include "gpu.inc"      /* GPU bridge transport: guest Vulkan ICD (gpu/nekovk.dll) <-> host replayer (gpu/ntgpu.c) */
#include "threads.inc"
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
    for (;;) {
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
    peb32 = wow_low(0x1000);
    *(u32 *)(peb32 + 0x4) = 0xffffffff; *(u32 *)(peb32 + 0x8) = (u32)(u64)exe_pe.base;
    *(u32 *)(peb32 + 0x64) = *(u32 *)(peb + 0xb8); *(i64 *)(peb32 + 0x70) = *(i64 *)(peb + 0xc0);
    *(u32 *)(peb32 + 0x78) = 0x100000; *(u32 *)(peb32 + 0x7c) = 0x2000; *(u32 *)(peb32 + 0x80) = 0x10000; *(u32 *)(peb32 + 0x84) = 0x1000;
    *(u32 *)(peb32 + 0x8c) = (0x1000 - 0x488 - 40) / 4; *(u32 *)(peb32 + 0x90) = (u32)(u64)(peb32 + 0x488 + 40);
    *(u32 *)(peb32 + 0xa4) = 10; *(u32 *)(peb32 + 0xa8) = 0; *(u16 *)(peb32 + 0xac) = 0x4000; *(u32 *)(peb32 + 0xb0) = 2;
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
    *(u32 *)(peb32 + 0x10) = (u32)(u64)p32;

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
int main(int argc, char **argv)
{
    signal(SIGPIPE, SIG_IGN);
    /* Legacy (bottom-up) mmap layout keeps every user-mode allocation far below the kernel pool arena (see ntk.inc,
       KPOOL_BASE) so MmUserProbeAddress can separate user from kernel pointers like on NT. */
    { int pers = personality(0xffffffff); if (pers != -1 && !(pers & ADDR_COMPAT_LAYOUT) && !getenv("NT_NOCOMPAT")) { personality(pers | ADDR_COMPAT_LAYOUT); execv("/proc/self/exe", argv); } }
    if (getenv("NT_CHILD")) { if (getenv("NT_CHILDLOG")) { char lf[300]; snprintf(lf, sizeof lf, "%s.%d", getenv("NT_CHILDLOG"), (int)getpid()); freopen(lf, "w", stderr); setvbuf(stderr, NULL, _IONBF, 0); } child_mode = 1; ctl_fd = atoi(getenv("NT_CTL_FD")); fdsock_in = 101; unsetenv("NT_CHILD"); unsetenv("NT_CTL_FD"); }
    if (argc < 3) { fprintf(stderr, "usage: ntlayer <sysroot> <exe-in-c:\\windows\\system32> [args]\n"); return 1; }
    sysroot = argv[1];
    char hostexe[1100], ntpath[512]; snprintf(ntpath, sizeof ntpath, "%s", argv[2]);
    char sys32[1100]; if (resolve_ci(sysroot, "c/windows/system32/ntdll.dll", sys32, sizeof sys32)) { fprintf(stderr, "no ntdll in sysroot\n"); return 1; }
    trace = getenv("NT_QUIET") ? 0 : 1;
    int fd = open(sys32, O_RDONLY);
    ntdll_img = map_image(fd, &ntdll_pe, 0x7ff700000000ull); if (!ntdll_img) { fprintf(stderr, "ntdll map failed\n"); return 1; }
    /* RtlRestoreContext reloads FS from CONTEXT.SegFs (always 0 on Linux), which zeroes the FS base that libc's TLS lives in. This
       breaks any unwind that lands back in host C code (e.g. a win32k SEH handler returning into the syscall shim). NOP it out. */
    { int np = 0; for (u64 o = 0; o + 3 <= ntdll_pe.size; o++) { u8 *q = ntdll_img + o; if (q[0] == 0x8e && q[1] == 0x61 && q[2] == 0x3e) { q[0] = 0x0f; q[1] = 0x1f; q[2] = 0x00; np++; } } if (getenv("NT_SEHDBG")) fprintf(stderr, "[ntl] patched %d mov-fs in ntdll\n", np); }
    build_sysnames(ntdll_img); img_secprot(ntdll_img);
    fprintf(stderr, "ntdll at %p, %u syscalls named\n", ntdll_img, sysnum_max + 1);
    if (nt_to_host(ntpath, hostexe, sizeof hostexe)) { fprintf(stderr, "exe not found: %s\n", ntpath); return 1; }
    int efd = open(hostexe, O_RDONLY); exe_pe.base = NULL;
    if (!map_image(efd, &exe_pe, 0)) { fprintf(stderr, "exe map failed\n"); return 1; }
    if (exe_pe.base == (u8 *)exe_pe.pref) img_secprot(exe_pe.base);   /* relocated exe: the loader applies protections after fixups */
    fprintf(stderr, "exe at %p entry %#x subsys %u\n", exe_pe.base, exe_pe.entry, exe_pe.subsys);

    /* KUSER_SHARED_DATA */
    kusd = mmap((void *)0x7ffe0000, 0x1000, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED, -1, 0); resv_add(0x7ffe0000, 0x1000);
    *(u32 *)(kusd + 0x4) = 0x0fa00000; /* TickCountMultiplier */
    { pthread_t kt; pthread_create(&kt, NULL, kusd_clock_thread, kusd); pthread_detach(kt); }
    { const char *root = "C:\\windows"; for (int i = 0; root[i]; i++) *(u16 *)(kusd + 0x30 + 2 * i) = root[i]; }
    *(u32 *)(kusd + 0x264) = 1; *(u8 *)(kusd + 0x268) = 1; *(u32 *)(kusd + 0x26c) = 10; *(u32 *)(kusd + 0x270) = 0;
    *(u32 *)(kusd + 0x2d4) = 0; *(u16 *)(kusd + 0x2b8) = 0x8664; /* NativeProcessorArchitecture at 0x026A */
    *(u16 *)(kusd + 0x26a) = 9; *(u32 *)(kusd + 0x2e8) = 0x100000; *(u32 *)(kusd + 0x2d0) = 1; /* ActiveProcessorCount */
    *(u32 *)(kusd + 0x2ec) = 0; *(u32 *)(kusd + 0x2f0) = 0;
    *(u16 *)(kusd + 0x2c) = 0x8664; *(u16 *)(kusd + 0x2e) = 0x8664;
    *(u32 *)(kusd + 0x260) = 0x4000; /* NtBuildNumber at 0x260 */
    *(u32 *)(kusd + 0x2d4) = 0x10; /* KdDebuggerEnabled etc left */
    { u64 ft = filetime_now(); *(u32 *)(kusd + 0x14) = (u32)ft; *(u32 *)(kusd + 0x18) = (u32)(ft >> 32); *(u32 *)(kusd + 0x1c) = (u32)(ft >> 32); }

    /* PEB, TEB, params */
    wow64 = exe_pe.machine == 0x14c;
    teb = wow64 ? wow_low(0x4000) : mmap(0, 0x4000, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);   /* WoW64: TEB32 at teb+0x2000 must be 32-bit addressable */
    peb = mmap(0, 0x2000, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    resv_add((u64)teb, 0x4000); resv_add((u64)peb, 0x2000);
    u8 *params = mmap(0, 0x10000, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    resv_add((u64)params, 0x10000);
    u8 *pool = params + 0x800; u32 poff = 0;
    char dir[512], cmdline[1024]; snprintf(dir, sizeof dir, "C:\\windows\\system32\\");
    { const char *cw = getenv("NT_CWD"); if (cw && *cw) snprintf(dir, sizeof dir, "%s%s", cw, cw[strlen(cw) - 1] == '\\' ? "" : "\\"); }   /* NT_CWD=D:\\Game sets the initial current directory */
    snprintf(cmdline, sizeof cmdline, "%s", ntpath + (strncmp(ntpath, "\\??\\", 4) ? 0 : 4));
    for (int i = 3; i < argc; i++) { strcat(cmdline, " "); strcat(cmdline, argv[i]); }
    char imgpath[512]; snprintf(imgpath, sizeof imgpath, "%s", ntpath + (strncmp(ntpath, "\\??\\", 4) ? 0 : 4));
    *(u32 *)(params + 0) = 0x10000; *(u32 *)(params + 4) = 0x10000; *(u32 *)(params + 8) = 1; /* NORMALIZED */
    int hi = h_alloc(H_FILE); htab[hi].fd = 0; int ho = h_alloc(H_FILE); htab[ho].fd = 1; int he = h_alloc(H_FILE); htab[he].fd = 2;
    htab[hi].inherit = htab[ho].inherit = htab[he].inherit = 1;  /* std handles came from the host shell: inheritable (sandbox puts them in PROC_THREAD_ATTRIBUTE_HANDLE_LIST, kernel32 rejects non-inheritable ones with error 87) */
    { const char *il = getenv("NT_INHERIT"); /* handles inherited from the parent: "<handle index>:<host fd>," */
      while (il && *il) { int idx = 0, fd = 0, ty = H_FILE, sa = 0; unsigned long ss = 0; unsigned at = 0; int fl = 0; char *e; idx = strtol(il, &e, 10); if (*e != ':') break; fd = strtol(e + 1, &e, 10);
          if (*e == ':') { ty = strtol(e + 1, &e, 10); if (*e == ':') { ss = strtoul(e + 1, &e, 10); if (*e == ':') { sa = strtol(e + 1, &e, 10); if (*e == ':') { at = strtoul(e + 1, &e, 10); if (*e == ':') fl = strtol(e + 1, &e, 10); } } } }
          if (idx > 3 && idx < INJ_BASE && htab[idx].type == H_NONE) { if (idx >= h_top) h_top = idx + 1; htab[idx].type = ty; htab[idx].fd = fd; htab[idx].inherit = 1; htab[idx].secsize = ss; htab[idx].secanon = sa; htab[idx].attrs = at; htab[idx].async = fl & 1; if (fl & 2) snprintf(htab[idx].path, sizeof htab[idx].path, "\\Device\\NamedPipe\\inherited"); }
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

    *(u64 *)(peb + 0x10) = (u64)exe_pe.base; *(u64 *)(peb + 0x20) = (u64)params;
    *(u32 *)(peb + 0xb8) = 1; *(u32 *)(peb + 0x118) = 10; *(u32 *)(peb + 0x11c) = 0; *(u16 *)(peb + 0x120) = 0x4000; *(u32 *)(peb + 0x124) = 2;
    if (getenv("NT_SNAPS")) *(u32 *)(peb + 0xbc) = 0x2;
    *(u64 *)(peb + 0xc8) = 0; /* NumberOfHeaps etc zero */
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
      *(u64 *)(teb + 0x08) = (u64)ns + ssz; *(u64 *)(teb + 0x10) = (u64)ns; (void)sp0; if (getenv("NT_VMLOG")) fprintf(stderr, "[vm] main stack %p..%p\n", ns, ns + ssz); }
    if (syscall(SYS_arch_prctl, ARCH_SET_GS, teb)) { perror("ARCH_SET_GS"); return 1; }

    static char sysstk[16 << 20]; stack_t sst = { sysstk, SS_AUTODISARM, sizeof sysstk }; sigaltstack(&sst, NULL); alt_lo = (unsigned long)sysstk; alt_hi = alt_lo + sizeof sysstk;
    nt_handlers[SIGSYS] = sigsys_handler; nt_handlers[SIGSEGV] = sigsegv_handler; nt_handlers[SIGILL] = sigsegv_handler; nt_handlers[SIGTRAP] = sigsegv_handler; nt_handlers[SIGFPE] = sigsegv_handler; nt_handlers[SIGBUS] = sigsegv_handler; nt_handlers[SIGALRM] = sigalrm_handler;
    syscall(SYS_arch_prctl, ARCH_GET_FS, &nt_fs_base); nt_gs_base = (u64)teb; nt_tmap_self((u64)teb, 0);
    struct ksigaction ka = { nt_sig_entry, SA_SIGINFO | SA_NODEFER | SA_ONSTACK | 0x04000000, nt_restorer, 0 };
    syscall(SYS_rt_sigaction, SIGSYS, &ka, NULL, 8);
    { struct ksigaction kw = { nt_sig_entry, SA_SIGINFO | SA_ONSTACK | 0x04000000, nt_restorer, 0 }; syscall(SYS_rt_sigaction, SIGALRM, &kw, NULL, 8); { struct ksigaction ku = { ut_dump_handler, SA_SIGINFO | SA_ONSTACK | SA_RESTART | 0x04000000, nt_restorer, 0 }; syscall(SYS_rt_sigaction, SIGUSR2, &ku, NULL, 8); } if (getenv("NT_WATCHDOG")) alarm(atoi(getenv("NT_WATCHDOG"))); }
    mod_note((u64)ntdll_img, ntdll_pe.size, "ntdll.dll"); mod_note((u64)exe_pe.base, exe_pe.size, "exe");
    { struct ksigaction kb = { nt_sig_entry, SA_SIGINFO | SA_NODEFER | SA_ONSTACK | 0x04000000, nt_restorer, 0 }; syscall(SYS_rt_sigaction, SIGSEGV, &kb, NULL, 8); syscall(SYS_rt_sigaction, SIGTRAP, &kb, NULL, 8); syscall(SYS_rt_sigaction, SIGFPE, &kb, NULL, 8); syscall(SYS_rt_sigaction, SIGILL, &kb, NULL, 8); syscall(SYS_rt_sigaction, SIGBUS, &kb, NULL, 8); }
    if (prctl(PR_SET_SYSCALL_USER_DISPATCH, PR_SYS_DISPATCH_ON, (unsigned long)&__executable_start, (unsigned long)((char *)&etext - (char *)&__executable_start), &sud_selector)) { perror("SUD"); return 1; }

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
    if (child_mode) {
        struct { u64 peb, teb, params; u32 pid, tid; } hello = { (u64)peb, (u64)teb, (u64)params, (u32)NTID(getpid()), (u32)NTID(syscall(SYS_gettid)) };
        write(ctl_fd, &hello, sizeof hello);
        for (;;) {
            char cmdc; if (read(ctl_fd, &cmdc, 1) != 1) _exit(124);
            if (cmdc == 'R') break;
            if (cmdc == 'A' || cmdc == 'F' || cmdc == 'P') {
                struct { u64 base, size; u32 a, b; } __attribute__((packed)) q; if (read(ctl_fd, &q, sizeof q) != sizeof q) _exit(125);
                u32 old = 0; NTSTATUS st = vm_op(cmdc, &q.base, &q.size, q.a, q.b, &old);
                struct { i32 st; u64 base, size; u32 old; } __attribute__((packed)) rep = { st, q.base, q.size, old };
                write(ctl_fd, &rep, sizeof rep);
            } else if (cmdc == 'C') {
                u8 itcb[0x28]; for (u32 got = 0; got < 0x4d0;) { ssize_t n = read(ctl_fd, ctx + got, 0x4d0 - got); if (n <= 0) _exit(126); got += n; }
                for (u32 got = 0; got < 0x28;) { ssize_t n = read(ctl_fd, itcb + got, 0x28 - got); if (n <= 0) _exit(126); got += n; }
                *(u64 *)(teb + 0x08) = *(u64 *)(itcb + 0x10); *(u64 *)(teb + 0x10) = *(u64 *)(itcb + (*(u64 *)(itcb + 0x20) ? 0x20 : 0x18));   /* whole reservation: see ut_create */
                if (getenv("NT_DBGCHILD")) fprintf(stderr, "[child] ctx rip=%#lx rsp=%#lx rcx=%#lx rdx=%#lx itcb: base=%#lx limit=%#lx alloc=%#lx\n", *(u64 *)(ctx + 0xf8), *(u64 *)(ctx + 0x98), *(u64 *)(ctx + 0x80), *(u64 *)(ctx + 0x88), *(u64 *)(itcb + 0x10), *(u64 *)(itcb + 0x18), *(u64 *)(itcb + 0x20));
            }
        }
    }
    if (child_mode) { u8 *pp = *(u8 **)(peb + 0x20); if (pp) { i64 chv = *(i64 *)(pp + 0x10); if (chv >= -4 && chv <= -1) *(u64 *)(pp + 0x10) = 0; if (getenv("NT_DBGCHILD")) { u16 *e = *(u16 **)(pp + 0x80); fprintf(stderr, "[child] params=%p flags=%#x env=%p envsize=%#lx first=%c%c%c\n", pp, *(u32 *)(pp + 8), e, *(u64 *)(pp + 0x3f0), e ? e[0] : '?', e ? e[1] : '?', e ? e[2] : '?'); } } }
    if (wow64) wow_main_setup(ctx);
    ntk_threads_register_main(); nt_baton_leave(1);   /* main owns the baton from registration on; guest user code runs without it */
    sud_selector = BLOCK;
    { u64 top = (*(u64 *)(teb + 0x08) - 0x100) & ~0xfull; void *fnp = (void *)thunk; u64 fs32 = wow64 ? 0x63 : 0;
      /* WoW64: fs must already hold the 32-bit TLS selector here, BTCpuProcessInit records it via RtlCaptureContext (wow64cpu fs32_sel) */
      __asm__ volatile("test %%rsi, %%rsi\n\tjz 1f\n\tmov %%esi, %%fs\n1:\n\tmov %%rsp, %%r12\n\tmov %0, %%rsp\n\tcall *%%rax\n\tmov %%r12, %%rsp" :: "r"(top), "a"(fnp), "c"((u64)ctx), "d"((u64)ntdll_img), "S"(fs32) : "r12", "r8", "r9", "r10", "r11", "memory", "cc"); }
    syscall(SYS_arch_prctl, ARCH_SET_FS, nt_fs_base); sud_selector = ALLOW; nt_baton_enter();
    fprintf(stderr, "LdrInitializeThunk returned\n");
    return 0;
}
