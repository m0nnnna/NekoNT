/* Cross-process named objects (events, mutants, semaphores, sections). One file per name in /dev/shm/nekont-ns-<uid>-<prefix hash>/.
   Lifetime: every handle keeps its own open file with flock(LOCK_SH) (h->nsfd); a file that can be locked LOCK_EX has no holder,
   so it is dead (last handle closed, or its processes exited) and is unlinked. The lock fd is never mmapped (a mapping would keep
   the lock after close): the object's pages are mapped through a second open (h->fd). dir/.lock serialises create/open/reap.
   Names are matched case-insensitively. NT_NONS=1 restores the old per-process names. */
#include <sys/file.h>
static const char *ns_dir(void)
{
    static char d[128]; static int st;
    if (!st) { char rp[PATH_MAX]; const char *s = sysroot && realpath(sysroot, rp) ? rp : sysroot ? sysroot : "";
        u64 x = 1469598103934665603ull; for (; *s; s++) x = (x ^ (u8)*s) * 1099511628211ull;
        snprintf(d, sizeof d, "/dev/shm/nekont-ns-%u-%016llx", (unsigned)getuid(), (unsigned long long)x);
        struct stat sb; mkdir(d, 0700);
        st = !getenv("NT_NONS") && !lstat(d, &sb) && S_ISDIR(sb.st_mode) && sb.st_uid == getuid() && !(sb.st_mode & 077) ? 1 : -1; }
    return st > 0 ? d : NULL;
}
static void ns_path(u64 id, char *out, int sz) { snprintf(out, sz, "%s/%c%016llx", ns_dir(), (int)(id & 0xff), (unsigned long long)(id >> 8)); }
/* object id for a name, or 0 when the name stays process-local (private namespaces, \KnownDlls and other system directories) */
static u64 ns_id(int kind, const char *n, const struct objattr *oa)
{
    if (!n[0] || !ns_dir()) return 0;
    if (oa && oa->root) { struct handle *r = h_get(oa->root); if (r && !strncmp(r->path, "\\PrivateNamespace\\", 18)) return 0; }
    if (!strncasecmp(n, "\\Sessions\\", 10)) { const char *p = strchr(n + 10, '\\'); if (p) n = p; }
    if (!strncasecmp(n, "\\BaseNamedObjects\\", 18)) n += 18;
    if (*n == '\\') return 0;
    u64 x = 1469598103934665603ull; for (; *n; n++) x = (x ^ (u8)tolower((u8)*n)) * 1099511628211ull;
    return x << 8 | (u8)kind;
}
static int ns_lock(void) { char p[160]; snprintf(p, sizeof p, "%s/.lock", ns_dir()); int fd = open(p, O_RDWR | O_CREAT | O_CLOEXEC, 0600); if (fd >= 0) while (flock(fd, LOCK_EX) && errno == EINTR) ; return fd; }
static void ns_unlock(int fd) { if (fd >= 0) close(fd); }
/* with the namespace locked: unlink p if nobody holds it; returns 1 if it is gone */
static int ns_reap_locked(const char *p)
{
    int fd = open(p, O_RDWR | O_CLOEXEC); if (fd < 0) return 1;
    int dead = !flock(fd, LOCK_EX | LOCK_NB); if (dead) unlink(p); close(fd); return dead;
}
static void ns_sweep(void)   /* once per process, namespace locked: remove what crashed or exited processes left in tmpfs */
{
    static int done; if (done) return; done = 1; DIR *D = opendir(ns_dir()); if (!D) return; struct dirent *e;
    while ((e = readdir(D))) if (e->d_name[0] != '.') { char p[420]; snprintf(p, sizeof p, "%s/%s", ns_dir(), e->d_name); ns_reap_locked(p); }
    closedir(D);
}
/* with the namespace locked: open (or, with create, make) object id. Returns the object's data fd, -1 if absent. *hold gets the lock fd.
   A new object is 'size' zero bytes; the caller initialises it before ns_unlock. */
static int ns_open(u64 id, int create, u64 size, int *hold, int *existed)
{
    char p[160]; ns_path(id, p, sizeof p); ns_sweep();
    if (!ns_reap_locked(p)) *existed = 1; else { if (!create) return -1; *existed = 0; }
    int h = open(p, O_RDWR | O_CLOEXEC | (*existed ? 0 : O_CREAT | O_EXCL), 0600); if (h < 0) return -1;
    int fd = flock(h, LOCK_SH | LOCK_NB) || (!*existed && ftruncate(h, (off_t)size)) ? -1 : open(p, O_RDWR | O_CLOEXEC);
    if (fd < 0) { close(h); if (!*existed) unlink(p); return -1; }
    *hold = h; return fd;
}
static void ns_hold(struct handle *h)   /* h is a new copy of a handle to object h->nsid: give it its own lock */
{
    h->nsfd = 0; if (!h->nsid || !ns_dir()) return; int l = ns_lock(); char p[160]; ns_path(h->nsid, p, sizeof p);
    int fd = open(p, O_RDWR | O_CLOEXEC); if (fd >= 0 && flock(fd, LOCK_SH | LOCK_NB)) { close(fd); fd = -1; }
    if (fd > 0) h->nsfd = fd; else h->nsid = 0; ns_unlock(l);
}
static void ns_drop(struct handle *h)   /* h is being closed */
{
    if (h->nsfd > 0) { close(h->nsfd); if (ns_dir()) { int l = ns_lock(); char p[160]; ns_path(h->nsid, p, sizeof p); ns_reap_locked(p); ns_unlock(l); } }
    h->nsfd = 0; h->nsid = 0;
}
/* named section: 'S' = pagefile-backed (the file is the section's memory), 'F' = file-backed (the file records what it maps) */
struct ns_filesec { u32 attrs; char host[1100], nt[512]; };
static int ns_section_open(const char *n, const struct objattr *oa, int i)
{
    u64 id = ns_id('S', n, oa); if (!id) return 0;
    int l = ns_lock(), hold, ex, fd = ns_open(id, 0, 0, &hold, &ex), found = 0;
    if (fd >= 0) { struct stat st; if (!fstat(fd, &st) && st.st_size > 0) { htab[i].fd = fd; htab[i].secanon = 1; htab[i].secsize = st.st_size; htab[i].attrs = 0x8000000; found = 1; } else { close(fd); close(hold); } }
    else if ((fd = ns_open(id = ns_id('F', n, oa), 0, 0, &hold, &ex)) >= 0) {
        struct ns_filesec r; if (pread(fd, &r, sizeof r, 0) == (ssize_t)sizeof r) { r.host[sizeof r.host - 1] = 0; r.nt[sizeof r.nt - 1] = 0;
            int df = open(r.host, O_RDWR | O_CLOEXEC); if (df < 0) df = open(r.host, O_RDONLY | O_CLOEXEC);
            if (df >= 0) { htab[i].fd = df; htab[i].attrs = r.attrs; snprintf(htab[i].path, sizeof htab[i].path, "%s", r.nt); found = 1; } }
        close(fd); if (!found) close(hold); }
    if (found) { htab[i].nsid = id; htab[i].nsfd = hold; }
    ns_unlock(l); return found;
}
static void ns_section_publish(const char *n, const struct objattr *oa, int i)   /* a section just created under name n */
{
    struct handle *h = &htab[i]; u64 id = ns_id(h->secanon ? 'S' : 'F', n, oa); if (!id || h->fd < 0 || (h->attrs & 0x1000000)) return;
    int l = ns_lock(), hold, ex, fd = ns_open(id, 1, h->secanon ? h->secsize : sizeof(struct ns_filesec), &hold, &ex);
    if (fd >= 0) {
        if (h->secanon) { close(h->fd); h->fd = fd; if (ex) { struct stat st; if (!fstat(fd, &st)) h->secsize = st.st_size; } }   /* no view exists yet: the shared file replaces the memfd */
        else { if (!ex) { struct ns_filesec r; memset(&r, 0, sizeof r); r.attrs = h->attrs; char lp[64]; snprintf(lp, sizeof lp, "/proc/self/fd/%d", h->fd);
                   if (readlink(lp, r.host, sizeof r.host - 1) > 0) { snprintf(r.nt, sizeof r.nt, "%s", h->path); if (pwrite(fd, &r, sizeof r, 0) != (ssize_t)sizeof r) { } } } close(fd); }
        h->nsid = id; h->nsfd = hold; }
    ns_unlock(l);
}
/* named event (4 KB page: signal state at +4, as ev_sig expects; type at +8) mutant (struct mstate) or semaphore (struct sstate; attrs = limit). Returns the new handle index, 0 if absent. */
static int ns_sync_open(int type, const char *n, const struct objattr *oa, int create, u32 attrs, int init, int *existed)
{
    u64 id = ns_id(type == H_EVENT ? 'E' : type == H_SEMA ? 'P' : 'M', n, oa); if (!id) return 0;
    int i = h_alloc(type); if (!i) return 0;
    int l = ns_lock(), hold, fd = ns_open(id, create, 4096, &hold, existed);
    u8 *b = fd >= 0 ? mmap(0, 4096, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0) : MAP_FAILED;
    if (b == MAP_FAILED) { if (fd >= 0) { close(fd); close(hold); } ns_unlock(l); htab[i].type = H_NONE; return 0; }
    htab[i].fd = fd; htab[i].nsid = id; htab[i].nsfd = hold; snprintf(htab[i].path, sizeof htab[i].path, "%s", n);
    if (type == H_EVENT) { if (!*existed) { *(int *)(b + 4) = init; *(u32 *)(b + 8) = attrs; b[0] = attrs == 1; b[2] = 6; } htab[i].base = b; htab[i].attrs = *(u32 *)(b + 8); }
    else if (type == H_SEMA) { htab[i].ss = (struct sstate *)b; if (!*existed) { htab[i].ss->count = init; htab[i].ss->max = (int)attrs; } }
    else { htab[i].signaled = 1; htab[i].ms = (struct mstate *)b; if (!*existed && init) { htab[i].ms->owner = mut_me(); htab[i].ms->count = 1; } }
    ns_unlock(l); return i;
}
