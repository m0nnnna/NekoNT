#include <ctype.h>
/* registry.inc - an in-memory NT registry.
   Seed: sysroot/registry.db (mkreg.py, generated from LiberNT's own hive INF files) plus a few dynamic values (host name, code pages, video).
   Supports NtOpenKey(Ex)/NtCreateKey/NtQueryKey/NtEnumerateKey/NtEnumerateValueKey/NtQueryValueKey/NtSetValueKey/NtDeleteKey/NtDeleteValueKey/
   NtFlushKey with NT's information classes and buffer semantics (STATUS_BUFFER_OVERFLOW when the header fits but not the data,
   STATUS_BUFFER_TOO_SMALL when even the header does not). Writes live in the process (not persisted, not shared with child processes).
   "CurrentControlSet" is an alias of "ControlSet001". Names are handled as ASCII/UTF-8. */
struct rval { char *name; u32 type, len; u8 *data; int dirty; };
struct rkey { char *name; char *path; struct rkey *parent, **kids; int nkids, kcap; struct rval *vals; int nvals, vcap; int deleted; int dirty; };
#define RHASH 262144
static struct rkey *reg_hash[RHASH]; static struct rkey *reg_root; static int reg_ready, reg_nkeys, reg_seeded;
static u64 reg_time(void) { static u64 t; if (!t) { struct timespec ts; clock_gettime(CLOCK_REALTIME, &ts); t = ((u64)ts.tv_sec + 11644473600ull) * 10000000ull; } return t; }   /* LastWriteTime of every key: when this process loaded the registry (DirectWrite rebuilds its font set only when the Fonts key is newer than epoch 0) */
static unsigned reg_h(const char *s) { unsigned h = 5381; for (; *s; s++) h = h * 33 + (unsigned char)tolower((unsigned char)*s); return h; }
/* normalize a path in place: \Registry\.. only, strip trailing '\', CurrentControlSet -> ControlSet001 */
static void reg_norm(char *p)
{
    size_t n = strlen(p); while (n > 1 && p[n - 1] == '\\') p[--n] = 0;
    for (char *q = p; (q = strcasestr(q, "\\CurrentControlSet")); q += 1) { char *e = q + 18; if (*e == '\\' || !*e) { memmove(q + 14, e, strlen(e) + 1); memcpy(q + 1, "ControlSet001", 13); } }
}
static struct rkey *reg_lookup(const char *path)
{
    unsigned h = reg_h(path) & (RHASH - 1);
    for (int i = 0; i < RHASH; i++) { struct rkey *k = reg_hash[(h + i) & (RHASH - 1)]; if (!k) return NULL; if (!k->deleted && !strcasecmp(k->path, path)) return k; }
    return NULL;
}
static struct rkey *reg_make(const char *path)
{
    struct rkey *k = reg_lookup(path); if (k) return k;
    char par[1100]; snprintf(par, sizeof par, "%s", path); char *sl = strrchr(par, '\\'); struct rkey *pk = NULL;
    if (sl && sl != par) { *sl = 0; pk = reg_make(par); }
    k = calloc(1, sizeof *k); k->dirty = reg_seeded; k->path = strdup(path); sl = strrchr(path, '\\'); k->name = strdup(sl ? sl + 1 : path); k->parent = pk;
    if (pk) { if (pk->nkids == pk->kcap) { pk->kcap = pk->kcap ? pk->kcap * 2 : 4; pk->kids = realloc(pk->kids, pk->kcap * sizeof *pk->kids); } pk->kids[pk->nkids++] = k; }
    unsigned h = reg_h(path) & (RHASH - 1); while (reg_hash[h]) h = (h + 1) & (RHASH - 1); reg_hash[h] = k; reg_nkeys++; if (reg_nkeys > RHASH * 3 / 4) { fprintf(stderr, "[reg] hash full\n"); _exit(97); }
    return k;
}
static struct rval *reg_val(struct rkey *k, const char *name) { for (int i = 0; i < k->nvals; i++) if (!strcasecmp(k->vals[i].name, name)) return &k->vals[i]; return NULL; }
static void reg_setval(struct rkey *k, const char *name, u32 type, const u8 *data, u32 len)
{
    struct rval *v = reg_val(k, name);
    if (!v) { if (k->nvals == k->vcap) { k->vcap = k->vcap ? k->vcap * 2 : 4; k->vals = realloc(k->vals, k->vcap * sizeof *k->vals); } v = &k->vals[k->nvals++]; memset(v, 0, sizeof *v); v->name = strdup(name); }
    v->dirty = reg_seeded; free(v->data); v->type = type; v->len = len; v->data = malloc(len ? len : 1); if (len) memcpy(v->data, data, len);
}
static void reg_set_str(const char *path, const char *name, const char *s, u32 type)
{
    size_t n = strlen(s); u8 *b = malloc((n + 2) * 2); for (size_t i = 0; i <= n; i++) { b[i * 2] = (u8)s[i]; b[i * 2 + 1] = 0; }
    char p[1100]; snprintf(p, sizeof p, "%s", path); reg_norm(p); reg_setval(reg_make(p), name, type, b, (u32)((n + 1) * 2)); free(b);
}
static void reg_set_dword(const char *path, const char *name, u32 v) { char p[1100]; snprintf(p, sizeof p, "%s", path); reg_norm(p); reg_setval(reg_make(p), name, 4, (u8 *)&v, 4); }
#define sysroot_dir sysroot
static void aud_reg_seed(void);
static void reg_load_file(const char *rel)
{
    char fn[1300]; snprintf(fn, sizeof fn, "%s/%s", sysroot_dir ? sysroot_dir : ".", rel); FILE *f = fopen(fn, "r");
    if (!f) { if (!strcmp(rel, "registry.db")) fprintf(stderr, "[reg] %s missing (run mkreg.py): registry is nearly empty\n", fn); return; }
    static char line[1 << 17]; long n = 0;
    while (fgets(line, sizeof line, f)) {
        char *t1 = strchr(line, '\t'); if (!t1) continue; *t1++ = 0; char *t2 = strchr(t1, '\t'); if (!t2) continue; *t2++ = 0; char *t3 = strchr(t2, '\t'); if (!t3) continue; *t3++ = 0;
        reg_norm(line); struct rkey *k = reg_make(line); n++;
        if (t1[0] != '=') continue;
        u32 type = (u32)atoi(t2); size_t hl = strcspn(t3, "\r\n"); u32 len = (u32)(hl / 2); u8 *b = malloc(len + 1);
        for (u32 i = 0; i < len; i++) { unsigned v; sscanf(t3 + i * 2, "%2x", &v); b[i] = (u8)v; }
        reg_setval(k, t1 + 1, type, b, len); free(b);
    }
    fclose(f); if (trace) fprintf(stderr, "[reg] loaded %s: %ld entries, %d keys\n", rel, n, reg_nkeys);
}
static void reg_init(void)
{
    if (reg_ready) return; reg_ready = 1;
    reg_root = reg_make("\\Registry"); reg_make("\\Registry\\Machine"); reg_make("\\Registry\\User");
    reg_load_file("registry.db");
    { char dir[1200]; snprintf(dir, sizeof dir, "%s/registry.d", sysroot_dir ? sysroot_dir : "."); DIR *d = opendir(dir); if (d) { struct dirent *de; char names[64][256]; int nn = 0;
        while ((de = readdir(d)) && nn < 64) if (strstr(de->d_name, ".db")) snprintf(names[nn++], 256, "registry.d/%s", de->d_name);
        closedir(d); for (int i = 0; i < nn; i++) for (int j = i + 1; j < nn; j++) if (strcmp(names[i], names[j]) > 0) { char t[256]; memcpy(t, names[i], 256); memcpy(names[i], names[j], 256); memcpy(names[j], t, 256); }
        for (int i = 0; i < nn; i++) reg_load_file(names[i]); } }
    /* dynamic / ntlayer-specific values */
    for (const struct regent *e = regtab; e->key; e++) { u32 type = e->type;
        if (type == 4) reg_set_dword(e->key, e->name, (u32)strtoul(e->data, 0, 0));
        else if (type == 7) { size_t n = strlen(e->data); u8 *b = malloc((n + 2) * 2); memset(b, 0, (n + 2) * 2); for (size_t i = 0; i < n; i++) b[i * 2] = e->data[i] == '|' ? 0 : e->data[i]; char p[1100]; snprintf(p, sizeof p, "%s", e->key); reg_norm(p); reg_setval(reg_make(p), e->name, 7, b, (u32)((n + 2) * 2)); free(b); }
        else reg_set_str(e->key, e->name, e->data, 1); }
    { char hn[256]; gethostname(hn, sizeof hn); hn[255] = 0; reg_set_str(TCPKEY, "Hostname", hn, 1); reg_set_str(TCPKEY, "NV Hostname", hn, 1); reg_set_str(TCPKEY, "Domain", "", 1); reg_set_str(TCPKEY, "NV Domain", "", 1);
      reg_set_str("\\Registry\\Machine\\System\\CurrentControlSet\\Control\\ComputerName\\ComputerName", "ComputerName", hn, 1);
      reg_set_str("\\Registry\\Machine\\System\\CurrentControlSet\\Control\\ComputerName\\ActiveComputerName", "ComputerName", hn, 1); }
    { net_init(); char k[600], dns[INET_ADDRSTRLEN];   /* the TDI ethernet adapter (tdi_query in ntlayer.c): DNS server for dnsapi, connection name */
      inet_ntop(AF_INET, &net_dns, dns, sizeof dns);
      snprintf(k, sizeof k, "%s\\Interfaces\\" NETIF_GUID, TCPKEY); reg_set_str(k, "NameServer", dns, 1); reg_set_dword(k, "EnableDHCP", 0);
      reg_set_str("\\Registry\\Machine\\System\\CurrentControlSet\\Control\\Network\\{4D36E972-E325-11CE-BFC1-08002BE10318}\\" NETIF_GUID "\\Connection", "Name", "Ethernet", 1); }
    { char cp[600]; snprintf(cp, sizeof cp, "%s\\CodePage", NLSKEY); reg_set_str(cp, "ACP", "1252", 1); reg_set_str(cp, "OEMCP", "437", 1); reg_set_str(cp, "MACCP", "10000", 1);
      char dir[1200]; snprintf(dir, sizeof dir, "%s/c/Windows/system32", sysroot_dir ? sysroot_dir : "."); DIR *d = opendir(dir);
      if (d) { struct dirent *de; while ((de = readdir(d))) { int cpn; char tail[8]; if (sscanf(de->d_name, "c_%d.%7s", &cpn, tail) == 2 && !strcasecmp(tail, "nls")) { char nm[32]; snprintf(nm, sizeof nm, "%d", cpn); reg_set_str(cp, nm, de->d_name, 1); } } closedir(d); }
      char lang[600]; snprintf(lang, sizeof lang, "%s\\Language", NLSKEY); reg_set_str(lang, "Default", "0409", 1); reg_set_str(lang, "InstallLanguage", "0409", 1); }
    aud_reg_seed();
    reg_set_str("\\Registry\\Machine\\System\\Select", "x", "", 1);
    reg_set_dword("\\Registry\\Machine\\System\\ControlSet001\\Control\\TimeZoneInformation", "ActiveTimeBias", 0);
    reg_set_dword("\\Registry\\Machine\\System\\Select", "Current", 1); reg_set_dword("\\Registry\\Machine\\System\\Select", "Default", 1); reg_set_dword("\\Registry\\Machine\\System\\Select", "LastKnownGood", 1);
    /* Wow.exe (3.3.5a) frees-then-writes heap blocks; LiberNT's LFH keeps the free-list link inside freed user data, so that corrupts the
       free list (ERROR #134 in Storm LoadSectorTable, or an AV in _RtlpLfhAllocate). IFEO DisableHeapLookaside turns the LFH off; the 32-bit
       ntdll reads the Wow6432Node view, so set both. */
    for (int i = 0; i < 2; i++) reg_set_dword(i ? "\\Registry\\Machine\\Software\\Wow6432Node\\Microsoft\\Windows NT\\CurrentVersion\\Image File Execution Options\\Wow.exe"
                                                : "\\Registry\\Machine\\Software\\Microsoft\\Windows NT\\CurrentVersion\\Image File Execution Options\\Wow.exe", "DisableHeapLookaside", 1);
    { const char *e = getenv("NT_REGDW"); char buf[2048]; if (e) { snprintf(buf, sizeof buf, "%s", e); char *sv = 0;   /* NT_REGDW=<key>|<name>|<dword>[;...]: ad-hoc DWORD values (e.g. IFEO options) */
        for (char *t = strtok_r(buf, ";", &sv); t; t = strtok_r(0, ";", &sv)) { char *n = strchr(t, '|'); if (!n) continue; *n++ = 0; char *v = strchr(n, '|'); if (!v) continue; *v++ = 0; reg_set_dword(t, n, (u32)strtoul(v, 0, 0)); } } }
    reg_seeded = 1;
}
/* NT_REG_SAVE=<file>: at process exit write every key/value created or changed since start-up in registry.db format (used by regsvr.sh to capture
   what DllRegisterServer registers, so COM classes survive across runs: copy the file to sysroot/registry.d/). */
static void reg_save(void)
{
    const char *fn = getenv("NT_REG_SAVE"); if (!fn || !reg_ready) return; FILE *f = fopen(fn, "w"); if (!f) return;
    for (int i = 0; i < RHASH; i++) { struct rkey *k = reg_hash[i]; if (!k || k->deleted) continue;
        if (k->dirty) fprintf(f, "%s\t-\t1\t\n", k->path);
        for (int j = 0; j < k->nvals; j++) if (k->vals[j].dirty) { fprintf(f, "%s\t=%s\t%u\t", k->path, k->vals[j].name, k->vals[j].type); for (u32 t = 0; t < k->vals[j].len; t++) fprintf(f, "%02x", k->vals[j].data[t]); fprintf(f, "\n"); } }
    fclose(f);
}
/* resolve the key path for an object-attributes name + root handle */
static int reg_path_of(struct objattr *oa, char *out, int sz)
{
    char n[1100]; get_objname(oa, n, sizeof n);
    if (oa && oa->root) { struct handle *rh = h_get(oa->root); if (!rh || rh->type != H_KEY) return 0; snprintf(out, sz, "%s%s%s", rh->path, n[0] ? "\\" : "", n); }
    else snprintf(out, sz, "%s", n);
    reg_norm(out); return 1;
}
static u32 reg_putname(u8 *dst, u32 room, const char *s) { u32 n = (u32)strlen(s); u32 w = n * 2; if (w > room) { w = room & ~1u; } for (u32 i = 0; i < w / 2; i++) ((u16 *)dst)[i] = (u8)s[i]; return w; }
/* copy a fixed header + variable tail with NT's overflow rules; hdr is filled by the caller into a scratch buffer of hdrsz bytes */
static NTSTATUS reg_finish(u8 *buf, u32 len, u32 *ret, const u8 *hdr, u32 hdrsz, const u8 *tail, u32 tailsz, u32 tailalign)
{
    u32 off = hdrsz; if (tailalign > 1) off = (hdrsz + tailalign - 1) & ~(tailalign - 1);
    u32 need = off + tailsz; if (ret) *ret = need;
    if (len < hdrsz) return ST_BUF_TOO_SMALL;
    memset(buf, 0, len < off ? len : off); memcpy(buf, hdr, hdrsz);
    if (len < need) { if (len > off) memcpy(buf + off, tail, len - off); return (NTSTATUS)0x80000005; }
    memcpy(buf + off, tail, tailsz); return ST_OK;
}
static NTSTATUS reg_syscall(const char *name, u64 *a, int *handled)
{
#define RA(i) a[i]
    *handled = 1;
    if (!strncmp(name, "NtOpenKey", 9) || !strcmp(name, "NtCreateKey")) {
        reg_init(); int create = !strcmp(name, "NtCreateKey"); struct objattr *oa = (struct objattr *)RA(2); char p[1100];
        if (!reg_path_of(oa, p, sizeof p)) return ST_INVALID_HANDLE;
        struct rkey *k = reg_lookup(p); u32 disp = 1;
        if (!k) { if (!create) { if (trace) fprintf(stderr, "   key: %s -> missing\n", p); return ST_NOT_FOUND; }
            /* the parent must exist for a create below \Registry\Machine|User, and the hive roots always exist */
            k = reg_make(p); disp = 1; } else disp = 2;
        if (create && RA(6)) *(u32 *)RA(6) = disp;
        int i = h_alloc(H_KEY); snprintf(htab[i].path, sizeof htab[i].path, "%s", k->path); *(u64 *)RA(0) = I2H(i);
        if (trace) fprintf(stderr, "   key: %s -> found\n", p); return ST_OK;
    }
    if (!strcmp(name, "NtQueryValueKey")) {
        reg_init(); struct handle *h = h_get(RA(0)); struct ustr *vn = (struct ustr *)RA(1); u32 cls = (u32)RA(2); u8 *buf = (u8 *)RA(3); u32 len = (u32)RA(4); u32 *ret = (u32 *)RA(5);
        if (!h || h->type != H_KEY) return ST_INVALID_HANDLE; struct rkey *k = reg_lookup(h->path); if (!k) return ST_INVALID_HANDLE;
        char nm[300]; nm[0] = 0; if (vn && vn->len) u16_to_ascii(vn->buf, vn->len / 2, nm, sizeof nm);
        struct rval *v = reg_val(k, nm); if (!v) { if (trace) fprintf(stderr, "   value: %s\\%s -> missing\n", k->path, nm); return ST_NOT_FOUND; }
        u32 nl = (u32)strlen(v->name) * 2; u8 hdr[32]; memset(hdr, 0, sizeof hdr);
        if (cls == 0) { *(u32 *)(hdr + 4) = v->type; *(u32 *)(hdr + 8) = nl; u8 nb[600]; reg_putname(nb, sizeof nb, v->name); return reg_finish(buf, len, ret, hdr, 12, nb, nl, 1); }
        if (cls == 1 || cls == 3) { u32 al = cls == 3 ? 8 : 4; u32 hs = 20; u32 off = (hs + nl + al - 1) & ~(al - 1); *(u32 *)(hdr + 4) = v->type; *(u32 *)(hdr + 8) = off; *(u32 *)(hdr + 12) = v->len; *(u32 *)(hdr + 16) = nl;
            u32 need = off + v->len; if (ret) *ret = need; if (len < hs) return ST_BUF_TOO_SMALL; u8 *tmp = calloc(1, need + 8); memcpy(tmp, hdr, hs); reg_putname(tmp + hs, nl, v->name); if (v->len) memcpy(tmp + off, v->data, v->len);
            u32 n = len < need ? len : need; memcpy(buf, tmp, n); free(tmp); return len < need ? (NTSTATUS)0x80000005 : ST_OK; }
        if (cls == 2 || cls == 4) { *(u32 *)(hdr + 4) = v->type; *(u32 *)(hdr + 8) = v->len; return reg_finish(buf, len, ret, hdr, 12, v->data, v->len, cls == 4 ? 8 : 1); }
        return ST_INVALID_PARAM;
    }
    if (!strcmp(name, "NtEnumerateValueKey")) {
        reg_init(); struct handle *h = h_get(RA(0)); u32 idx = (u32)RA(1), cls = (u32)RA(2); u8 *buf = (u8 *)RA(3); u32 len = (u32)RA(4); u32 *ret = (u32 *)RA(5);
        if (!h || h->type != H_KEY) return ST_INVALID_HANDLE; struct rkey *k = reg_lookup(h->path); if (!k) return ST_INVALID_HANDLE;
        if ((int)idx >= k->nvals) return (NTSTATUS)0x8000001A; /* STATUS_NO_MORE_ENTRIES */
        struct rval *v = &k->vals[idx]; u32 nl = (u32)strlen(v->name) * 2; u8 hdr[32]; memset(hdr, 0, sizeof hdr);
        if (cls == 0) { *(u32 *)(hdr + 4) = v->type; *(u32 *)(hdr + 8) = nl; u8 nb[600]; reg_putname(nb, sizeof nb, v->name); return reg_finish(buf, len, ret, hdr, 12, nb, nl, 1); }
        if (cls == 1 || cls == 3) { u32 al = cls == 3 ? 8 : 4; u32 hs = 20; u32 off = (hs + nl + al - 1) & ~(al - 1); *(u32 *)(hdr + 4) = v->type; *(u32 *)(hdr + 8) = off; *(u32 *)(hdr + 12) = v->len; *(u32 *)(hdr + 16) = nl;
            u32 need = off + v->len; if (ret) *ret = need; if (len < hs) return ST_BUF_TOO_SMALL; u8 *tmp = calloc(1, need + 8); memcpy(tmp, hdr, hs); reg_putname(tmp + hs, nl, v->name); if (v->len) memcpy(tmp + off, v->data, v->len);
            u32 n = len < need ? len : need; memcpy(buf, tmp, n); free(tmp); return len < need ? (NTSTATUS)0x80000005 : ST_OK; }
        if (cls == 2 || cls == 4) { *(u32 *)(hdr + 4) = v->type; *(u32 *)(hdr + 8) = v->len; return reg_finish(buf, len, ret, hdr, 12, v->data, v->len, cls == 4 ? 8 : 1); }
        return ST_INVALID_PARAM;
    }
    if (!strcmp(name, "NtEnumerateKey")) {
        reg_init(); struct handle *h = h_get(RA(0)); u32 idx = (u32)RA(1), cls = (u32)RA(2); u8 *buf = (u8 *)RA(3); u32 len = (u32)RA(4); u32 *ret = (u32 *)RA(5);
        if (!h || h->type != H_KEY) return ST_INVALID_HANDLE; struct rkey *k = reg_lookup(h->path); if (!k) return ST_INVALID_HANDLE;
        int live[1], n = 0; (void)live; struct rkey *c = NULL; for (int i = 0; i < k->nkids; i++) if (!k->kids[i]->deleted) { if ((u32)n == idx) { c = k->kids[i]; break; } n++; }
        if (!c) return (NTSTATUS)0x8000001A;
        u32 nl = (u32)strlen(c->name) * 2; u8 hdr[48]; memset(hdr, 0, sizeof hdr); *(u64 *)hdr = reg_time(); u8 nb[600]; reg_putname(nb, sizeof nb, c->name);
        if (cls == 0) { *(u32 *)(hdr + 12) = nl; return reg_finish(buf, len, ret, hdr, 16, nb, nl, 1); }       /* KEY_BASIC_INFORMATION */
        if (cls == 1) { *(u32 *)(hdr + 12) = 0; *(u32 *)(hdr + 16) = 0; *(u32 *)(hdr + 20) = nl; *(u32 *)(hdr + 12) = 24 + nl; return reg_finish(buf, len, ret, hdr, 24, nb, nl, 1); }   /* KEY_NODE_INFORMATION: ClassOffset after name */
        return ST_INVALID_PARAM;
    }
    if (!strcmp(name, "NtQueryKey")) {
        reg_init(); struct handle *h = h_get(RA(0)); u32 cls = (u32)RA(1); u8 *buf = (u8 *)RA(2); u32 len = (u32)RA(3); u32 *ret = (u32 *)RA(4);
        if (!h || h->type != H_KEY) return ST_INVALID_HANDLE; struct rkey *k = reg_lookup(h->path); if (!k) return ST_INVALID_HANDLE;
        u8 hdr[64]; memset(hdr, 0, sizeof hdr); *(u64 *)hdr = reg_time(); int nk = 0; for (int i = 0; i < k->nkids; i++) if (!k->kids[i]->deleted) nk++;
        if (cls == 0 || cls == 1) { u32 nl = (u32)strlen(k->name) * 2; u8 nb[600]; reg_putname(nb, sizeof nb, k->name);
            if (cls == 0) { *(u32 *)(hdr + 12) = nl; return reg_finish(buf, len, ret, hdr, 16, nb, nl, 1); }
            *(u32 *)(hdr + 12) = 24 + nl; *(u32 *)(hdr + 16) = 0; *(u32 *)(hdr + 20) = nl; return reg_finish(buf, len, ret, hdr, 24, nb, nl, 1); }
        if (cls == 2) { u32 mk = 0, mv = 0, md = 0; for (int i = 0; i < k->nkids; i++) { u32 l = (u32)strlen(k->kids[i]->name) * 2; if (l > mk) mk = l; } for (int i = 0; i < k->nvals; i++) { u32 l = (u32)strlen(k->vals[i].name) * 2; if (l > mv) mv = l; if (k->vals[i].len > md) md = k->vals[i].len; }
            *(u32 *)(hdr + 12) = 44; *(u32 *)(hdr + 16) = 0; *(u32 *)(hdr + 20) = nk; *(u32 *)(hdr + 24) = mk; *(u32 *)(hdr + 28) = 0; *(u32 *)(hdr + 32) = k->nvals; *(u32 *)(hdr + 36) = mv; *(u32 *)(hdr + 40) = md; return reg_finish(buf, len, ret, hdr, 44, NULL, 0, 1); }
        if (cls == 3) { char full[1200]; snprintf(full, sizeof full, "%s", k->path); if (!strncasecmp(full, "\\Registry\\", 10)) memcpy(full, "\\REGISTRY\\", 10); u32 nl = (u32)strlen(full) * 2; *(u32 *)hdr = nl; u8 nb[2400]; reg_putname(nb, sizeof nb, full); return reg_finish(buf, len, ret, hdr, 4, nb, nl, 1); }
        if (cls == 7) { *(u32 *)hdr = 0; return reg_finish(buf, len, ret, hdr, 4, NULL, 0, 1); }   /* KeyHandleTagsInformation */
        if (cls == 5 || cls == 6 || cls == 4) { *(u32 *)hdr = 0; return reg_finish(buf, len, ret, hdr, 4, NULL, 0, 1); }
        return ST_INVALID_PARAM;
    }
    if (!strcmp(name, "NtSetValueKey")) {
        reg_init(); struct handle *h = h_get(RA(0)); struct ustr *vn = (struct ustr *)RA(1); u32 type = (u32)RA(3); u8 *data = (u8 *)RA(4); u32 dl = (u32)RA(5);
        if (!h || h->type != H_KEY) return ST_INVALID_HANDLE; struct rkey *k = reg_lookup(h->path); if (!k) return ST_INVALID_HANDLE;
        char nm[300]; nm[0] = 0; if (vn && vn->len) u16_to_ascii(vn->buf, vn->len / 2, nm, sizeof nm);
        reg_setval(k, nm, type, data, dl); return ST_OK;
    }
    if (!strcmp(name, "NtDeleteValueKey")) {
        reg_init(); struct handle *h = h_get(RA(0)); struct ustr *vn = (struct ustr *)RA(1); if (!h || h->type != H_KEY) return ST_INVALID_HANDLE; struct rkey *k = reg_lookup(h->path); if (!k) return ST_INVALID_HANDLE;
        char nm[300]; nm[0] = 0; if (vn && vn->len) u16_to_ascii(vn->buf, vn->len / 2, nm, sizeof nm);
        for (int i = 0; i < k->nvals; i++) if (!strcasecmp(k->vals[i].name, nm)) { free(k->vals[i].name); free(k->vals[i].data); memmove(&k->vals[i], &k->vals[i + 1], (k->nvals - i - 1) * sizeof *k->vals); k->nvals--; return ST_OK; }
        return ST_NOT_FOUND;
    }
    if (!strcmp(name, "NtDeleteKey")) {
        reg_init(); struct handle *h = h_get(RA(0)); if (!h || h->type != H_KEY) return ST_INVALID_HANDLE; struct rkey *k = reg_lookup(h->path); if (!k) return ST_INVALID_HANDLE;
        int live = 0; for (int i = 0; i < k->nkids; i++) if (!k->kids[i]->deleted) live++; if (live) return (NTSTATUS)0xC0000121; /* STATUS_CANNOT_DELETE */
        if (!k->parent) return ST_ACCESS_DENIED; k->deleted = 1;
        for (int i = 0; i < k->parent->nkids; i++) if (k->parent->kids[i] == k) { memmove(&k->parent->kids[i], &k->parent->kids[i + 1], (k->parent->nkids - i - 1) * sizeof *k->parent->kids); k->parent->nkids--; break; }
        return ST_OK;
    }
    if (!strcmp(name, "NtQueryObject")) {
        struct handle *h = h_get(RA(0)); u32 cls = (u32)RA(1); u8 *buf = (u8 *)RA(2); u32 len = (u32)RA(3); u32 *ret = (u32 *)RA(4);
        if (!h || h->type == H_NONE) return ST_INVALID_HANDLE;
        if (cls == 0) { if (ret) *ret = 0x38; if (len < 0x38) return ST_INFO_LEN; memset(buf, 0, 0x38); *(u32 *)(buf + 4) = h->type == H_KEY ? 0xF003F : 0x1F01FF; *(u32 *)(buf + 8) = 1; *(u32 *)(buf + 12) = 1; return ST_OK; }
        if (cls == 1 && h->type == H_KEY) { char full[1200]; snprintf(full, sizeof full, "%s", h->path); if (!strncasecmp(full, "\\Registry\\", 10)) memcpy(full, "\\REGISTRY\\", 10);
            u32 nl = (u32)strlen(full) * 2, need = 16 + nl + 2; if (ret) *ret = need; if (len < need) return ST_INFO_LEN; memset(buf, 0, need); *(u16 *)buf = (u16)nl; *(u16 *)(buf + 2) = (u16)(nl + 2); *(u64 *)(buf + 8) = (u64)(buf + 16);
            for (u32 i = 0; i < nl / 2; i++) ((u16 *)(buf + 16))[i] = (u8)full[i]; return ST_OK; }
        *handled = 0; return 0;
    }
    if (!strcmp(name, "NtFlushKey")) return ST_OK;
    if (!strcmp(name, "NtNotifyChangeKey") || !strcmp(name, "NtNotifyChangeMultipleKeys")) return ST_NOTIMPL;
    *handled = 0; return 0;
#undef RA
}
