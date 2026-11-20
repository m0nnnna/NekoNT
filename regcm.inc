#include <ctype.h>
#include "third_party/libernt-cmlib/regcm.h"
/* regcm.inc - the NT registry on LiberNT's hive engine (third_party/libernt-cmlib, linked as cmlib.o).
   The engine mounts the real hive files from sysroot/hives (system, software, default, sam, security, copied by mksysroot.py)
   and does every structural operation and the NT information-class formatting. This file is only the syscall glue:
   key handles (path + cached hive/cell, re-resolved by path after any key delete), the seeding that ntlayer adds on top
   (registry.db fills values the hives lack, the registry.d .db files override, then the dynamic host values), and NT_REG_SAVE.
   Writes live in the process (not persisted, not shared with child processes). Handle paths are canonical: a path through
   a registry link (CurrentControlSet, the WoW64 links) names the link target, as NtQueryKey does on Windows. */
static int reg_ready, reg_seeded;
#define sysroot_dir sysroot
static void aud_reg_seed(void);
/* normalize a path in place (buffers are 1100+ bytes): strip trailing '\', then link prefixes -> their targets (the engine's
   link table: CurrentControlSet -> ControlSet001, SOFTWARE\Wow6432Node\Classes -> SOFTWARE\Classes\Wow6432Node, ...) */
static void reg_norm(char *p)
{
    size_t n = strlen(p); while (n > 1 && p[n - 1] == '\\') p[--n] = 0;
    rk_canon(p, 1100);
}
static u32 reg_w16(const char *s, u16 *w, u32 cap) { u32 n = 0; for (; s[n] && n < cap; n++) w[n] = (u8)s[n]; return n * 2; }
/* NT_REG_SAVE log: keys created and values set after seeding (path, ASCII value name or NULL for a key) */
struct reglog { char *path, *name; };
static struct reglog *reg_log; static int reg_nlog, reg_logcap;
static void reg_note(const char *path, const char *name)
{
    if (!reg_seeded || !getenv("NT_REG_SAVE")) return;
    if (reg_nlog == reg_logcap) { reg_logcap = reg_logcap ? reg_logcap * 2 : 64; reg_log = realloc(reg_log, reg_logcap * sizeof *reg_log); }
    reg_log[reg_nlog].path = strdup(path); reg_log[reg_nlog].name = name ? strdup(name) : NULL; reg_nlog++;
}
static int reg_open(const char *path, int create, rk_t *k)
{
    int made = 0; int st = rk_open(path, create, &made, k);
    if (!st && made) reg_note(path, NULL);
    return st;
}
static void reg_setval(const char *path, const char *name, u32 type, const u8 *data, u32 len)
{
    char p[1100]; snprintf(p, sizeof p, "%s", path); reg_norm(p); rk_t k; u16 w[300];
    if (reg_open(p, 1, &k)) { fprintf(stderr, "[reg] cannot create %s\n", p); return; }
    rk_set_value(k, w, reg_w16(name, w, 300), type, data, len); reg_note(p, name);
}
static void reg_set_str(const char *path, const char *name, const char *s, u32 type)
{
    size_t n = strlen(s); u8 *b = malloc((n + 2) * 2); for (size_t i = 0; i <= n; i++) { b[i * 2] = (u8)s[i]; b[i * 2 + 1] = 0; }
    reg_setval(path, name, type, b, (u32)((n + 1) * 2)); free(b);
}
static void reg_set_dword(const char *path, const char *name, u32 v) { reg_setval(path, name, 4, (u8 *)&v, 4); }
/* registry.db format, one entry per line: "key\t-\t1\t" or "key\t=name\ttype\thexdata". overwrite=0: only values the hives lack. */
static void reg_load_file(const char *rel, int overwrite)
{
    char fn[1300]; snprintf(fn, sizeof fn, "%s/%s", sysroot_dir ? sysroot_dir : ".", rel); FILE *f = fopen(fn, "r");
    if (!f) return;
    static char line[1 << 17]; char last[1100] = ""; rk_t k = { 0 }; int have = 0; long n = 0, set = 0;
    while (fgets(line, sizeof line, f)) {
        char *t1 = strchr(line, '\t'); if (!t1) continue; *t1++ = 0; char *t2 = strchr(t1, '\t'); if (!t2) continue; *t2++ = 0; char *t3 = strchr(t2, '\t'); if (!t3) continue; *t3++ = 0;
        reg_norm(line); n++;
        if (strcasecmp(line, last)) { snprintf(last, sizeof last, "%s", line); have = !reg_open(line, 1, &k); }
        if (!have || t1[0] != '=') continue;
        u16 w[300]; u32 nb = reg_w16(t1 + 1, w, 300); unsigned r;
        if (!overwrite && rk_query_value(k, w, nb, 2, NULL, 0, &r) != (int)ST_NOT_FOUND) continue;
        u32 type = (u32)atoi(t2); size_t hl = strcspn(t3, "\r\n"); u32 len = (u32)(hl / 2); u8 *b = malloc(len + 1);
        for (u32 i = 0; i < len; i++) { unsigned v; sscanf(t3 + i * 2, "%2x", &v); b[i] = (u8)v; }
        rk_set_value(k, w, nb, type, b, len); free(b); set++;
    }
    fclose(f); if (trace) fprintf(stderr, "[reg] %s: %ld entries, %ld values set\n", rel, n, set);
}
static void ntk_display_reg(void);   /* ntk.inc */
static void reg_init(void)
{
    if (reg_ready) return; reg_ready = 1;
    char hd[1200]; snprintf(hd, sizeof hd, "%s/hives", sysroot_dir ? sysroot_dir : ".");
    int nh = rk_init(hd); if (nh < 5) fprintf(stderr, "[reg] %s: %d of 5 hive files loaded (run mksysroot.py): the rest are empty\n", hd, nh < 0 ? 0 : nh);
    reg_load_file("registry.db", 0);
    { char dir[1200]; snprintf(dir, sizeof dir, "%s/registry.d", sysroot_dir ? sysroot_dir : "."); DIR *d = opendir(dir); if (d) { struct dirent *de; char names[64][256]; int nn = 0;
        while ((de = readdir(d)) && nn < 64) if (strstr(de->d_name, ".db")) snprintf(names[nn++], 256, "registry.d/%s", de->d_name);
        closedir(d); for (int i = 0; i < nn; i++) for (int j = i + 1; j < nn; j++) if (strcmp(names[i], names[j]) > 0) { char t[256]; memcpy(t, names[i], 256); memcpy(names[i], names[j], 256); memcpy(names[j], t, 256); }
        for (int i = 0; i < nn; i++) reg_load_file(names[i], 1); } }
    /* dynamic / ntlayer-specific values */
    for (const struct regent *e = regtab; e->key; e++) { u32 type = e->type;
        if (type == 4) reg_set_dword(e->key, e->name, (u32)strtoul(e->data, 0, 0));
        else if (type == 7) { size_t n = strlen(e->data); u8 *b = calloc(n + 2, 2); for (size_t i = 0; i < n; i++) b[i * 2] = e->data[i] == '|' ? 0 : e->data[i]; reg_setval(e->key, e->name, 7, b, (u32)((n + 2) * 2)); free(b); }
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
    aud_reg_seed(); ntk_display_reg();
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
   what DllRegisterServer registers, so COM classes survive across runs: copy the file to sysroot/registry.d/). Values are read back from the
   hive, so the last write wins and deleted keys/values are skipped. */
static int reg_logcmp(const void *a, const void *b)
{
    const struct reglog *x = a, *y = b; int c = strcasecmp(x->path, y->path); if (c) return c;
    if (!x->name || !y->name) return !!x->name - !!y->name; return strcasecmp(x->name, y->name);
}
static void reg_save(void)
{
    const char *fn = getenv("NT_REG_SAVE"); if (!fn || !reg_ready) return; FILE *f = fopen(fn, "w"); if (!f) return;
    qsort(reg_log, reg_nlog, sizeof *reg_log, reg_logcmp);
    for (int i = 0; i < reg_nlog; i++) { struct reglog *e = &reg_log[i]; rk_t k;
        if (i && !reg_logcmp(e, e - 1)) continue;
        if (rk_open(e->path, 0, 0, &k)) continue;
        if (!e->name) { fprintf(f, "%s\t-\t1\t\n", e->path); continue; }
        u16 w[300]; u32 nb = reg_w16(e->name, w, 300); unsigned r = 0;
        if (rk_query_value(k, w, nb, 2, NULL, 0, &r) == (int)ST_NOT_FOUND || !r) continue;
        u8 *b = malloc(r); if (rk_query_value(k, w, nb, 2, b, r, &r)) { free(b); continue; }
        u32 type = *(u32 *)(b + 4), dl = *(u32 *)(b + 8); fprintf(f, "%s\t=%s\t%u\t", e->path, e->name, type);
        for (u32 t = 0; t < dl; t++) fprintf(f, "%02x", b[12 + t]); fprintf(f, "\n"); free(b); }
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
/* the engine key behind a handle; the cached cell is trusted until a key is deleted anywhere (cells get reused) */
#define ST_KEY_DELETED ((NTSTATUS)0xC000017C)
static NTSTATUS reg_key(u64 hv, rk_t *k, struct handle **hp)
{
    struct handle *h = h_get(hv); if (!h || h->type != H_KEY) return ST_INVALID_HANDLE;
    if (hp) *hp = h;
    if (h->rk_hive && h->rk_gen == rk_gen) { k->hive = h->rk_hive; k->cell = h->rk_cell; return ST_OK; }
    if (rk_open(h->path, 0, 0, k)) return ST_KEY_DELETED;
    h->rk_hive = k->hive; h->rk_cell = k->cell; h->rk_gen = rk_gen; return ST_OK;
}
static void reg_vname(struct ustr *vn, const u16 **w, u32 *nb) { *w = vn && vn->len ? vn->buf : NULL; *nb = vn && vn->buf ? vn->len : 0; }
static NTSTATUS reg_syscall(const char *name, u64 *a, int *handled)
{
#define RA(i) a[i]
    *handled = 1;
    if (!strncmp(name, "NtOpenKey", 9) || !strcmp(name, "NtCreateKey")) {
        reg_init(); int create = !strcmp(name, "NtCreateKey"); struct objattr *oa = (struct objattr *)RA(2); char p[1100];
        if (!reg_path_of(oa, p, sizeof p)) return ST_INVALID_HANDLE;
        rk_t k; int made = 0;
        if (rk_open(p, create, &made, &k)) { if (trace) fprintf(stderr, "   key: %s -> missing\n", p); return ST_NOT_FOUND; }
        if (made) reg_note(p, NULL);
        if (create && RA(6)) *(u32 *)RA(6) = made ? 1 : 2;   /* REG_CREATED_NEW_KEY / REG_OPENED_EXISTING_KEY */
        int i = h_alloc(H_KEY); snprintf(htab[i].path, sizeof htab[i].path, "%s", p); htab[i].rk_hive = k.hive; htab[i].rk_cell = k.cell; htab[i].rk_gen = rk_gen;
        *(u64 *)RA(0) = I2H(i);
        if (trace) fprintf(stderr, "   key: %s -> found\n", p); return ST_OK;
    }
    if (!strcmp(name, "NtQueryValueKey")) {
        reg_init(); rk_t k; struct handle *h; NTSTATUS st = reg_key(RA(0), &k, &h); if (st) return st;
        const u16 *w; u32 nb; reg_vname((struct ustr *)RA(1), &w, &nb); unsigned r = 0;
        st = rk_query_value(k, w, nb, (int)RA(2), (void *)RA(3), (u32)RA(4), &r);
        if (st == ST_NOT_FOUND) { if (trace) { char nm[300] = ""; if (nb) u16_to_ascii(w, nb / 2, nm, sizeof nm); fprintf(stderr, "   value: %s\\%s -> missing\n", h->path, nm); } return st; }
        if (RA(5)) *(u32 *)RA(5) = r; return st;
    }
    if (!strcmp(name, "NtEnumerateValueKey") || !strcmp(name, "NtEnumerateKey")) {
        reg_init(); rk_t k; NTSTATUS st = reg_key(RA(0), &k, NULL); if (st) return st; unsigned r = 0;
        st = (name[11] == 'V' ? rk_enum_value : rk_enum_key)(k, (u32)RA(1), (int)RA(2), (void *)RA(3), (u32)RA(4), &r);
        if (st != (NTSTATUS)0x8000001A && RA(5)) *(u32 *)RA(5) = r; return st;
    }
    if (!strcmp(name, "NtQueryKey")) {
        reg_init(); rk_t k; struct handle *h; NTSTATUS st = reg_key(RA(0), &k, &h); if (st) return st;
        u32 cls = (u32)RA(1); u8 *buf = (u8 *)RA(2); u32 len = (u32)RA(3); u32 *ret = (u32 *)RA(4);
        if (cls <= 2) { unsigned r = 0; const char *tail = strrchr(h->path, '\\'); st = rk_query_key(k, cls, buf, len, &r, tail ? tail + 1 : h->path); if (ret) *ret = r; return st; }
        if (cls == 3) {   /* KeyNameInformation: NameLength + full name, overflow rules as NtQueryKey */
            char full[1200]; snprintf(full, sizeof full, "%s", h->path); if (!strncasecmp(full, "\\Registry\\", 10)) memcpy(full, "\\REGISTRY\\", 10);
            u32 nl = (u32)strlen(full) * 2; if (ret) *ret = 4 + nl; if (len < 4) return ST_BUF_TOO_SMALL; *(u32 *)buf = nl;
            u32 room = (len - 4) / 2, n = nl / 2 < room ? nl / 2 : room; for (u32 i = 0; i < n; i++) ((u16 *)(buf + 4))[i] = (u8)full[i];
            return n < nl / 2 ? (NTSTATUS)0x80000005 : ST_OK; }
        if (cls >= 4 && cls <= 7) { if (ret) *ret = 4; if (len < 4) return ST_BUF_TOO_SMALL; *(u32 *)buf = 0; return ST_OK; }   /* cached/flags/virtualization/handle tags */
        return ST_INVALID_PARAM;
    }
    if (!strcmp(name, "NtSetValueKey")) {
        reg_init(); rk_t k; struct handle *h; NTSTATUS st = reg_key(RA(0), &k, &h); if (st) return st;
        const u16 *w; u32 nb; reg_vname((struct ustr *)RA(1), &w, &nb);
        st = rk_set_value(k, w, nb, (u32)RA(3), (const void *)RA(4), (u32)RA(5));
        if (!st && reg_seeded && getenv("NT_REG_SAVE")) { char nm[300] = ""; if (nb) u16_to_ascii(w, nb / 2, nm, sizeof nm); reg_note(h->path, nm); }
        return st;
    }
    if (!strcmp(name, "NtDeleteValueKey")) {
        reg_init(); rk_t k; NTSTATUS st = reg_key(RA(0), &k, NULL); if (st) return st;
        const u16 *w; u32 nb; reg_vname((struct ustr *)RA(1), &w, &nb); return rk_delete_value(k, w, nb);
    }
    if (!strcmp(name, "NtDeleteKey")) {
        reg_init(); rk_t k; NTSTATUS st = reg_key(RA(0), &k, NULL); if (st) return st; return rk_delete_key(k);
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
    if (!strcmp(name, "NtFlushKey")) return ST_OK;   /* hives are in memory only */
    if (!strcmp(name, "NtNotifyChangeKey") || !strcmp(name, "NtNotifyChangeMultipleKeys")) return ST_NOTIMPL;
    *handled = 0; return 0;
#undef RA
}
