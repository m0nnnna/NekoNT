#include <ctype.h>
#include "third_party/libernt-cmlib/regcm.h"
/* regcm.inc - the NT registry on LiberNT's hive engine (third_party/libernt-cmlib, linked as cmlib.o).
   The engine mounts the real hive files from sysroot/hives (system, software, default, sam, security, copied by mksysroot.py)
   and does every structural operation and the NT information-class formatting. This file is only the syscall glue:
   key handles (path + cached hive/cell, re-resolved by path after any key delete), the seeding that ntlayer adds on top
   (registry.db fills values the hives lack, the registry.d .db files override, then the dynamic host values), and NT_REG_SAVE.
   Writes are persisted and shared between processes through sysroot/registry.journal (below). Handle paths are canonical: a path through
   a registry link (CurrentControlSet, the WoW64 links) names the link target, as NtQueryKey does on Windows. */
static int reg_ready, reg_seeded;
#define sysroot_dir sysroot
static void aud_reg_seed(void); static void cam_reg_seed(void);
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
/* Persistence: sysroot/registry.journal. Every key created, value set/deleted and key deleted through the NT syscalls after seeding is appended
   as one text record, and reg_init replays the journal after registry.d (the dynamic host values are applied after it, so they still win).
   Without this every write died with the process: Battle.net keeps its login token and the key of its account.db (favorites, settings) under
   HKCU, so each launch found ERROR_REGISTRY_OPEN_KEY_ERROR, dropped the database and asked for a new login.
   Records ("\t;" terminated, so a line torn by a crash is ignored):  K\tpath  D\tpath  V\tpath\tnamehex\ttype\tdatahex  v\tpath\tnamehex
   Names are UTF-16LE hex. Processes share the file: before each registry syscall a process applies records others appended since its last read
   (one fstat when nothing changed); appends happen under flock after that catch-up. Volatile keys (REG_OPTION_VOLATILE) and HKLM\Hardware are
   not journaled. reg_init compacts a journal over 1 MB (written to a temp file and renamed; a process holding the old inode sees nlink 0 and
   reopens). NT_REG_PERSIST=0 turns it off. */
#include <sys/file.h>
static int regj_fd = -1; static off_t regj_off; static char regj_fn[1300];
static char **reg_vol; static int reg_nvol, reg_volcap;   /* volatile key paths created in this process */
static int reg_volatile(const char *p)
{
    if (!strncasecmp(p, "\\Registry\\Machine\\Hardware", 26) && (!p[26] || p[26] == '\\')) return 1;
    for (int i = 0; i < reg_nvol; i++) { size_t n = strlen(reg_vol[i]); if (!strncasecmp(p, reg_vol[i], n) && (!p[n] || p[n] == '\\')) return 1; }
    return 0;
}
static void reg_add_volatile(const char *p)
{
    if (reg_nvol == reg_volcap) { reg_volcap = reg_volcap ? reg_volcap * 2 : 16; reg_vol = realloc(reg_vol, reg_volcap * sizeof *reg_vol); }
    reg_vol[reg_nvol++] = strdup(p);
}
static int regj_hex(const char *s, size_t n, u8 *out) { for (size_t i = 0; i < n / 2; i++) { int v = 0; for (int j = 0; j < 2; j++) { char c = s[i * 2 + j]; int d = c >= '0' && c <= '9' ? c - '0' : c >= 'a' && c <= 'f' ? c - 'a' + 10 : c >= 'A' && c <= 'F' ? c - 'A' + 10 : -1; if (d < 0) return -1; v = v * 16 + d; } out[i] = (u8)v; } return (int)(n / 2); }
/* apply one record (line without its '\n'); 0 = applied or harmless, -1 = malformed */
static int regj_apply(char *line, size_t len)
{
    if (len < 4 || line[1] != '\t' || line[len - 2] != '\t' || line[len - 1] != ';') return -1;
    line[len - 2] = 0; char op = line[0]; char *f[5] = { line + 2 }; int nf = 1;
    for (char *c = f[0]; *c && nf < 5; c++) if (*c == '\t') { *c = 0; f[nf++] = c + 1; }
    char p[1100]; snprintf(p, sizeof p, "%s", f[0]); reg_norm(p); rk_t k; int made;
    if (op == 'K' && nf == 1) { rk_open(p, 1, &made, &k); return 0; }
    if (op == 'D' && nf == 1) { if (!rk_open(p, 0, 0, &k)) rk_delete_key(k); return 0; }
    if ((op == 'V' && nf == 4) || (op == 'v' && nf == 2)) {
        size_t nl = strlen(f[1]); if (nl % 4 || nl > 2048) return -1; u16 w[512]; int nb = regj_hex(f[1], nl, (u8 *)w); if (nb < 0) return -1;
        if (op == 'v') { if (!rk_open(p, 0, 0, &k)) rk_delete_value(k, nb ? w : NULL, (u32)nb); return 0; }
        size_t dl = strlen(f[3]); if (dl % 2) return -1; u8 *b = malloc(dl / 2 + 1); int n = regj_hex(f[3], dl, b);
        if (n >= 0 && !rk_open(p, 1, &made, &k)) rk_set_value(k, nb ? w : NULL, (u32)nb, (u32)strtoul(f[2], 0, 10), b, (u32)n);
        free(b); return n < 0 ? -1 : 0; }
    return -1;
}
static void regj_open(void)
{
    regj_fd = open(regj_fn, O_RDWR | O_CREAT | O_APPEND | O_CLOEXEC, 0644); regj_off = 0;
}
static void regj_lock(int how) { while (flock(regj_fd, how) && errno == EINTR) ; }
/* apply records appended since regj_off. Under an exclusive lock a trailing partial line is crash debris: terminate it so appends start clean. */
static void (*regj_rec)(char *line, size_t len);   /* reg_init's compaction collector */
static void regj_catchup(int excl)
{
    struct stat st; if (regj_fd < 0 || fstat(regj_fd, &st)) return;
    if (st.st_size < regj_off) regj_off = 0;
    if (st.st_size == regj_off) return;
    size_t n = (size_t)(st.st_size - regj_off); char *b = malloc(n + 1); ssize_t got = pread(regj_fd, b, n, regj_off);
    if (got <= 0) { free(b); return; } n = (size_t)got; b[n] = 0;
    size_t s = 0; long bad = 0;
    for (size_t i = 0; i < n; i++) if (b[i] == '\n') { if (regj_rec) regj_rec(b + s, i - s); if (regj_apply(b + s, i - s)) bad++; s = i + 1; }
    if (s < n && excl) { if (write(regj_fd, "\n", 1) == 1) s = n + 1; else s = n; }
    regj_off += (off_t)s; free(b);
    if (bad && trace) fprintf(stderr, "[reg] journal: %ld malformed records skipped\n", bad);
}
/* refresh before a registry syscall: reopen after another process compacted the file, then catch up */
static void regj_refresh(void)
{
    if (regj_fd < 0) return; struct stat st;
    if (!fstat(regj_fd, &st) && st.st_nlink == 0) { close(regj_fd); regj_open(); if (regj_fd < 0) return; }
    if (fstat(regj_fd, &st) || st.st_size == regj_off) return;
    regj_lock(LOCK_SH); regj_catchup(0); regj_lock(LOCK_UN);
}
struct regjb { char *b; size_t n, cap; };
static void regjb_put(struct regjb *j, const char *s, size_t n) { if (j->n + n + 1 > j->cap) { j->cap = (j->n + n + 1) * 2; j->b = realloc(j->b, j->cap); } memcpy(j->b + j->n, s, n); j->n += n; j->b[j->n] = 0; }
static void regjb_str(struct regjb *j, const char *s) { regjb_put(j, s, strlen(s)); }
static void regjb_hex(struct regjb *j, const u8 *d, size_t n) { static const char hx[] = "0123456789abcdef"; char t[512]; size_t k = 0; for (size_t i = 0; i < n; i++) { t[k++] = hx[d[i] >> 4]; t[k++] = hx[d[i] & 15]; if (k == sizeof t) { regjb_put(j, t, k); k = 0; } } regjb_put(j, t, k); }
static void regjb_rec(struct regjb *j, char op, const char *path, const u16 *w, u32 nb, int typ, const u8 *d, u32 dl)
{
    char h[4] = { op, '\t', 0 }; regjb_str(j, h); regjb_str(j, path);
    if (op == 'V' || op == 'v') { regjb_str(j, "\t"); regjb_hex(j, (const u8 *)w, nb); }
    if (op == 'V') { char t[24]; snprintf(t, sizeof t, "\t%u\t", (unsigned)typ); regjb_str(j, t); regjb_hex(j, d, dl); }
    regjb_str(j, "\t;\n");
}
static void regj_log(char op, const char *path, const u16 *w, u32 nb, u32 typ, const u8 *d, u32 dl)
{
    if (regj_fd < 0 || !reg_seeded || reg_volatile(path)) return;
    struct regjb j = { 0 }; regjb_rec(&j, op, path, w, nb, (int)typ, d, dl);
    for (int tries = 0; tries < 3; tries++) {
        regj_lock(LOCK_EX); struct stat st;
        if (!fstat(regj_fd, &st) && st.st_nlink == 0) { regj_lock(LOCK_UN); close(regj_fd); regj_open(); if (regj_fd < 0) break; continue; }
        regj_catchup(1);   /* others' records first, so ours lands (and is skipped on our next catch-up) after them */
        size_t o = 0; while (o < j.n) { ssize_t r = write(regj_fd, j.b + o, j.n - o); if (r < 0 && errno == EINTR) continue; if (r <= 0) break; o += (size_t)r; }
        regj_off += (off_t)o; regj_lock(LOCK_UN); break;
    }
    free(j.b);
}
/* compaction: the records seen during reg_init's replay, reduced to the current state */
struct regjr { char op; char *path, *name; };
static struct regjr *regj_rs; static int regj_nr, regj_rcap;
static void regj_collect(char *line, size_t len)
{
    if (len < 4 || line[1] != '\t' || line[len - 1] != ';') return;
    char *p = line + 2, *e = memchr(p, '\t', len - 2); if (!e) return; char *nm = NULL;
    if (line[0] == 'V' || line[0] == 'v') { char *q = e + 1, *qe = memchr(q, '\t', line + len - q); if (!qe) return; nm = strndup(q, (size_t)(qe - q)); }
    if (regj_nr == regj_rcap) { regj_rcap = regj_rcap ? regj_rcap * 2 : 1024; regj_rs = realloc(regj_rs, regj_rcap * sizeof *regj_rs); }
    char pp[1100]; snprintf(pp, sizeof pp, "%.*s", (int)(e - p), p); reg_norm(pp);
    regj_rs[regj_nr++] = (struct regjr){ line[0], strdup(pp), nm };
}
static int regj_depth(const char *p) { int d = 0; for (; *p; p++) d += *p == '\\'; return d; }
static int regj_rcmp(const void *a, const void *b)
{
    const struct regjr *x = a, *y = b; int ox = x->op == 'D' ? 0 : x->op == 'K' ? 1 : x->op == 'v' ? 2 : 3, oy = y->op == 'D' ? 0 : y->op == 'K' ? 1 : y->op == 'v' ? 2 : 3;
    if (ox != oy) return ox - oy;
    if (!ox) { int d = regj_depth(y->path) - regj_depth(x->path); if (d) return d; }   /* deletes deepest first */
    int c = strcasecmp(x->path, y->path); if (c) return c; return strcasecmp(x->name ? x->name : "", y->name ? y->name : "");
}
static long regj_compact(void)   /* bytes of the new journal, -1 if it could not be replaced */
{
    qsort(regj_rs, regj_nr, sizeof *regj_rs, regj_rcmp); struct regjb j = { 0 }; long kept = 0;
    for (int i = 0; i < regj_nr; i++) { struct regjr *r = &regj_rs[i]; rk_t k;
        if (i && !regj_rcmp(r, r - 1)) continue;
        if (r->op == 'D') { regjb_rec(&j, 'D', r->path, NULL, 0, 0, NULL, 0); kept++; continue; }   /* a delete may have removed a hive key */
        if (rk_open(r->path, 0, 0, &k)) continue;
        if (r->op == 'K') { regjb_rec(&j, 'K', r->path, NULL, 0, 0, NULL, 0); kept++; continue; }
        size_t nl = strlen(r->name); u16 w[512]; int nb = nl % 4 || nl > 2048 ? -1 : regj_hex(r->name, nl, (u8 *)w); if (nb < 0) continue;
        unsigned rl = 0; int st = rk_query_value(k, nb ? w : NULL, (u32)nb, 2, NULL, 0, &rl);
        if (r->op == 'v') { if (st == (int)ST_NOT_FOUND) { regjb_rec(&j, 'v', r->path, w, (u32)nb, 0, NULL, 0); kept++; } continue; }
        if (st == (int)ST_NOT_FOUND || rl < 12) continue;
        u8 *b = malloc(rl); if (!rk_query_value(k, nb ? w : NULL, (u32)nb, 2, b, rl, &rl)) { regjb_rec(&j, 'V', r->path, w, (u32)nb, (int)*(u32 *)(b + 4), b + 12, *(u32 *)(b + 8)); kept++; }
        free(b); }
    char tmp[1320]; snprintf(tmp, sizeof tmp, "%s.tmp", regj_fn); int fd = open(tmp, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644); size_t o = 0;
    if (fd >= 0) { while (o < j.n) { ssize_t r = write(fd, j.b + o, j.n - o); if (r <= 0) break; o += (size_t)r; } fsync(fd); close(fd); }
    long ret = -1;
    if (fd >= 0 && o == j.n && !rename(tmp, regj_fn)) { ret = (long)j.n; if (trace) fprintf(stderr, "[reg] journal compacted: %d records -> %ld\n", regj_nr, kept); }
    else unlink(tmp);
    free(j.b); return ret;
}
static void regj_init(void)
{
    const char *e = getenv("NT_REG_PERSIST"); if (e && *e == '0') return;
    snprintf(regj_fn, sizeof regj_fn, "%s/registry.journal", sysroot_dir ? sysroot_dir : "."); regj_open(); if (regj_fd < 0) return;
    regj_lock(LOCK_EX); struct stat st; int big = !fstat(regj_fd, &st) && st.st_size > (1 << 20);
    if (big) regj_rec = regj_collect;
    regj_catchup(1); regj_rec = NULL;
    if (big) { long nl = regj_compact(); for (int i = 0; i < regj_nr; i++) { free(regj_rs[i].path); free(regj_rs[i].name); } free(regj_rs); regj_rs = NULL; regj_nr = regj_rcap = 0;
        if (nl >= 0) { int old = regj_fd; regj_open(); regj_lock(LOCK_UN); close(old); regj_off = nl; return; } }   /* the snapshot is our state; replay only what others appended since */
    regj_lock(LOCK_UN);
}
static void ntk_display_reg(void);   /* ntk.inc */
/* Trusted roots. Wine's crypt32 imports the host CA bundle through its unix side; LiberNT's crypt32 shim (reactos/unixlib.c enum_root_certs)
   only enumerates HKLM ...\SystemCertificates\{Root,AuthRoot}\Certificates, which the hives fill with just the 5 Microsoft roots crypt32 adds
   itself. Every chain to a public CA then ended in an untrusted root: CEF's page loads failed with net_error -202 (ERR_CERT_AUTHORITY_INVALID),
   leaving Battle.net's login window blank. Seed the Root store from the host bundle (NT_CAFILE overrides; NT_CAFILE= disables) as crypt32
   would persist it: subkey = uppercase SHA-1 of the DER (CRYPT_RegReadSerializedFromReg rejects any other name), value Blob = one serialized
   CERT_CERT_PROP_ID (32) property. Already-cached roots make crypt32's own import a no-op, so no per-process chain checks run. */
static void sha1(const u8 *m, size_t n, u8 out[20])
{
    u32 h[5] = { 0x67452301, 0xEFCDAB89, 0x98BADCFE, 0x10325476, 0xC3D2E1F0 }; u64 bits = (u64)n * 8; size_t tot = ((n + 8) / 64 + 1) * 64;
    for (size_t off = 0; off < tot; off += 64) {
        u8 blk[64]; for (int i = 0; i < 64; i++) { size_t j = off + i; blk[i] = j < n ? m[j] : j == n ? 0x80 : j >= tot - 8 ? (u8)(bits >> (8 * (tot - 1 - j))) : 0; }
        u32 w[80]; for (int i = 0; i < 16; i++) w[i] = (u32)blk[i * 4] << 24 | blk[i * 4 + 1] << 16 | blk[i * 4 + 2] << 8 | blk[i * 4 + 3];
        for (int i = 16; i < 80; i++) { u32 x = w[i - 3] ^ w[i - 8] ^ w[i - 14] ^ w[i - 16]; w[i] = x << 1 | x >> 31; }
        u32 a = h[0], b = h[1], c = h[2], d = h[3], e = h[4];
        for (int i = 0; i < 80; i++) {
            u32 f, k; if (i < 20) { f = (b & c) | (~b & d); k = 0x5A827999; } else if (i < 40) { f = b ^ c ^ d; k = 0x6ED9EBA1; } else if (i < 60) { f = (b & c) | (b & d) | (c & d); k = 0x8F1BBCDC; } else { f = b ^ c ^ d; k = 0xCA62C1D6; }
            u32 t = (a << 5 | a >> 27) + f + e + k + w[i]; e = d; d = c; c = b << 30 | b >> 2; b = a; a = t; }
        h[0] += a; h[1] += b; h[2] += c; h[3] += d; h[4] += e; }
    for (int i = 0; i < 20; i++) out[i] = (u8)(h[i / 4] >> (24 - 8 * (i % 4)));
}
static void reg_seed_roots(void)
{
    static const char *loc[] = { "/etc/ssl/certs/ca-certificates.crt", "/etc/pki/tls/certs/ca-bundle.crt", "/etc/ssl/ca-bundle.pem", "/etc/ssl/cert.pem", "/etc/pki/ca-trust/extracted/pem/tls-ca-bundle.pem", NULL };
    const char *e = getenv("NT_CAFILE"); FILE *f = NULL;
    if (e) { if (!*e) return; f = fopen(e, "r"); } else for (int i = 0; loc[i] && !f; i++) f = fopen(loc[i], "r");
    if (!f) return;
    static const char b64[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    char line[512]; u8 *der = NULL; size_t dl = 0, cap = 0; int in = 0, n = 0; u32 acc = 0; int bitsn = 0;
    while (fgets(line, sizeof line, f)) {
        if (!strncmp(line, "-----BEGIN CERTIFICATE-----", 27)) { in = 1; dl = 0; acc = 0; bitsn = 0; continue; }
        if (!in) continue;
        if (!strncmp(line, "-----END CERTIFICATE-----", 25)) {
            in = 0; if (dl < 64) continue;
            u8 hsh[20]; sha1(der, dl, hsh); char key[200] = "\\Registry\\Machine\\Software\\Microsoft\\SystemCertificates\\Root\\Certificates\\", *p = key + strlen(key);
            for (int i = 0; i < 20; i++) p += sprintf(p, "%02X", hsh[i]);
            u8 *blob = malloc(dl + 12); u32 hd[3] = { 32, 1, (u32)dl }; memcpy(blob, hd, 12); memcpy(blob + 12, der, dl);
            reg_setval(key, "Blob", 3, blob, (u32)(dl + 12)); free(blob); n++; continue; }
        for (char *c = line; *c; c++) { const char *q = *c ? strchr(b64, *c) : NULL; if (!q) continue;
            acc = acc << 6 | (u32)(q - b64); bitsn += 6;
            if (bitsn >= 8) { bitsn -= 8; if (dl == cap) { cap = cap ? cap * 2 : 4096; der = realloc(der, cap); } der[dl++] = (u8)(acc >> bitsn); } }
    }
    fclose(f); free(der); if (trace) fprintf(stderr, "[reg] %d host root certificates seeded\n", n);
}
/* LiberNT's vulkan-1 uses the first driver under ...\Khronos\Vulkan\Drivers that negotiates, in the key's value order, and the hives of
   LiberNT's prebuilt image already list its software driver there, ahead of anything added later. So where the GPU bridge is listed
   (registry.d/05-nekovk.db), move the other values behind it. nekovk declines without NT_GPU, and the loader then goes on to them. */
static void reg_vk_bridge_first(const char *key, const char *manifest)
{
    rk_t k; u16 mine[300]; u32 nb = reg_w16(manifest, mine, 300); unsigned r;
    if (reg_open(key, 0, &k) || rk_query_value(k, mine, nb, 2, NULL, 0, &r) == (int)ST_NOT_FOUND) return;
    struct { u16 name[300]; u32 nb, type, len; u8 data[64]; } other[16]; int n = 0;
    u8 info[1024];
    for (unsigned i = 0; n < 16 && !rk_enum_value(k, i, 1, info, sizeof info, &r); i++) {   /* KEY_VALUE_FULL_INFORMATION */
        u32 type = *(u32 *)(info + 4), off = *(u32 *)(info + 8), len = *(u32 *)(info + 12), nlen = *(u32 *)(info + 16);
        if (nlen > sizeof other[0].name || len > sizeof other[0].data || (nlen == nb && !memcmp(info + 20, mine, nb))) continue;
        memcpy(other[n].name, info + 20, nlen); other[n].nb = nlen; other[n].type = type; other[n].len = len; memcpy(other[n].data, info + off, len); n++;
    }
    for (int i = 0; i < n; i++) rk_delete_value(k, other[i].name, other[i].nb);
    for (int i = 0; i < n; i++) rk_set_value(k, other[i].name, other[i].nb, other[i].type, other[i].data, other[i].len);
}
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
    reg_vk_bridge_first("\\Registry\\Machine\\SOFTWARE\\Khronos\\Vulkan\\Drivers", "C:\\windows\\system32\\nekovk_icd.json");
    regj_init();   /* what programs wrote in earlier runs */
    /* dynamic / ntlayer-specific values */
    for (const struct regent *e = regtab; e->key; e++) { u32 type = e->type;
        if (type == 4) reg_set_dword(e->key, e->name, (u32)strtoul(e->data, 0, 0));
        else if (type == 7) { size_t n = strlen(e->data); u8 *b = calloc(n + 2, 2); for (size_t i = 0; i < n; i++) b[i * 2] = e->data[i] == '|' ? 0 : e->data[i]; reg_setval(e->key, e->name, 7, b, (u32)((n + 2) * 2)); free(b); }
        else reg_set_str(e->key, e->name, e->data, 1); }
    { char hn[256]; gethostname(hn, sizeof hn); hn[255] = 0; reg_set_str(TCPKEY, "Hostname", hn, 1); reg_set_str(TCPKEY, "NV Hostname", hn, 1); reg_set_str(TCPKEY, "Domain", "", 1); reg_set_str(TCPKEY, "NV Domain", "", 1);
      reg_set_str("\\Registry\\Machine\\System\\CurrentControlSet\\Control\\ComputerName\\ComputerName", "ComputerName", hn, 1);
      reg_set_str("\\Registry\\Machine\\System\\CurrentControlSet\\Control\\ComputerName\\ActiveComputerName", "ComputerName", hn, 1);
      long np = sysconf(_SC_NPROCESSORS_ONLN); snprintf(hn, sizeof hn, "%ld", np > 0 ? np : 1);   /* machine environment, next to SMENV in regtab */
      reg_set_str(SMENV, "NUMBER_OF_PROCESSORS", hn, 1); }
    { net_init(); char k[600], dns[INET_ADDRSTRLEN];   /* the TDI ethernet adapter (tdi_query in ntlayer.c): DNS server for dnsapi, connection name */
      inet_ntop(AF_INET, &net_dns, dns, sizeof dns);
      snprintf(k, sizeof k, "%s\\Interfaces\\" NETIF_GUID, TCPKEY); reg_set_str(k, "NameServer", dns, 1); reg_set_dword(k, "EnableDHCP", 0);
      reg_set_str("\\Registry\\Machine\\System\\CurrentControlSet\\Control\\Network\\{4D36E972-E325-11CE-BFC1-08002BE10318}\\" NETIF_GUID "\\Connection", "Name", "Ethernet", 1); }
    { char cp[600]; snprintf(cp, sizeof cp, "%s\\CodePage", NLSKEY); reg_set_str(cp, "ACP", "1252", 1); reg_set_str(cp, "OEMCP", "437", 1); reg_set_str(cp, "MACCP", "10000", 1);
      char dir[1200]; snprintf(dir, sizeof dir, "%s/c/Windows/system32", sysroot_dir ? sysroot_dir : "."); DIR *d = opendir(dir);
      if (d) { struct dirent *de; while ((de = readdir(d))) { int cpn; char tail[8]; if (sscanf(de->d_name, "c_%d.%7s", &cpn, tail) == 2 && !strcasecmp(tail, "nls")) { char nm[32]; snprintf(nm, sizeof nm, "%d", cpn); reg_set_str(cp, nm, de->d_name, 1); } } closedir(d); }
      char lang[600]; snprintf(lang, sizeof lang, "%s\\Language", NLSKEY); reg_set_str(lang, "Default", "0409", 1); reg_set_str(lang, "InstallLanguage", "0409", 1); }
    aud_reg_seed(); cam_reg_seed(); ntk_display_reg(); reg_seed_roots();
    reg_set_str("\\Registry\\Machine\\System\\Select", "x", "", 1);
    reg_set_dword("\\Registry\\Machine\\System\\ControlSet001\\Control\\TimeZoneInformation", "ActiveTimeBias", 0);
    reg_set_dword("\\Registry\\Machine\\System\\Select", "Current", 1); reg_set_dword("\\Registry\\Machine\\System\\Select", "Default", 1); reg_set_dword("\\Registry\\Machine\\System\\Select", "LastKnownGood", 1);
    /* The CurrentVersion build values, matching os_build() (RtlGetVersion/PEB). The prefix's hives carry none of them (only ReleaseId and
       DisplayVersion "24H2", which contradicted the 16384 we reported); apps and launchers that read the registry instead of RtlGetVersion
       (Chromium's OSInfo, Blizzard's sysinfo) would see no build. Both views: 32-bit code reads Wow6432Node. */
    { u32 b = os_build(); char bs[16]; snprintf(bs, sizeof bs, "%u", b);
      const char *dv = b >= 26100 ? "24H2" : b >= 22631 ? "23H2" : b >= 22621 ? "22H2" : b >= 22000 ? "21H2" : b >= 19045 ? "22H2" : b >= 19044 ? "21H2" : NULL;
      for (int i = 0; i < 2; i++) { const char *k = i ? "\\Registry\\Machine\\Software\\Wow6432Node\\Microsoft\\Windows NT\\CurrentVersion"
                                                      : "\\Registry\\Machine\\Software\\Microsoft\\Windows NT\\CurrentVersion";
        reg_set_str(k, "CurrentVersion", "6.3", 1); reg_set_str(k, "CurrentBuild", bs, 1); reg_set_str(k, "CurrentBuildNumber", bs, 1);
        reg_set_dword(k, "CurrentMajorVersionNumber", 10); reg_set_dword(k, "CurrentMinorVersionNumber", 0); reg_set_dword(k, "UBR", b == 19045 ? 5796 : 1);   /* the update level: 19045.5796, a serviced Windows 10 22H2, as Proton-GE reports */
        reg_set_str(k, "ReleaseId", "2009", 1); if (dv) reg_set_str(k, "DisplayVersion", dv, 1);
        reg_set_str(k, "EditionID", "Professional", 1); reg_set_str(k, "InstallationType", "Client", 1); reg_set_str(k, "CurrentType", "Multiprocessor Free", 1);
        char lab[64]; snprintf(lab, sizeof lab, "%u.vb_release", b); reg_set_str(k, "BuildLab", lab, 1);
        snprintf(lab, sizeof lab, "%u.1.amd64fre.vb_release", b); reg_set_str(k, "BuildLabEx", lab, 1); } }
    /* The Program Files locations, which the hives lack and every installer reads (Inno Setup aborts: "Failed to get path of 64-bit Common
       Files directory"). The 64-bit view's plain values are the 64-bit directories; the 32-bit view's are the (x86) ones. */
    for (int i = 0; i < 2; i++) { const char *k = i ? "\\Registry\\Machine\\Software\\Wow6432Node\\Microsoft\\Windows\\CurrentVersion"
                                                    : "\\Registry\\Machine\\Software\\Microsoft\\Windows\\CurrentVersion";
        reg_set_str(k, "ProgramFilesDir", i ? "C:\\Program Files (x86)" : "C:\\Program Files", 1);
        reg_set_str(k, "CommonFilesDir", i ? "C:\\Program Files (x86)\\Common Files" : "C:\\Program Files\\Common Files", 1);
        reg_set_str(k, "ProgramFilesDir (x86)", "C:\\Program Files (x86)", 1); reg_set_str(k, "CommonFilesDir (x86)", "C:\\Program Files (x86)\\Common Files", 1);
        reg_set_str(k, "ProgramW6432Dir", "C:\\Program Files", 1); reg_set_str(k, "CommonW6432Dir", "C:\\Program Files\\Common Files", 1);
        reg_set_str(k, "ProgramFilesPath", "%ProgramFiles%", 2); }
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
    if (!strncmp(name, "NtOpenKey", 9) || SCIS(name, "NtCreateKey") || !strncmp(name, "NtQueryValueKey", 15) || !strncmp(name, "NtEnumerate", 11) || SCIS(name, "NtQueryKey")
        || SCIS(name, "NtSetValueKey") || SCIS(name, "NtDeleteValueKey") || SCIS(name, "NtDeleteKey")) { reg_init(); regj_refresh(); }
    if (!strncmp(name, "NtOpenKey", 9) || SCIS(name, "NtCreateKey")) {
        reg_init(); int create = SCIS(name, "NtCreateKey"); struct objattr *oa = (struct objattr *)RA(2); char p[1100];
        if (!reg_path_of(oa, p, sizeof p)) return ST_INVALID_HANDLE;
        rk_t k; int made = 0;
        if (rk_open(p, create, &made, &k)) { if (trace) fprintf(stderr, "   key: %s -> missing\n", p); miss_log("key %s", p); return ST_NOT_FOUND; }
        if (made) { reg_note(p, NULL); if ((u32)RA(5) & 1) reg_add_volatile(p); else regj_log('K', p, NULL, 0, 0, NULL, 0); }   /* REG_OPTION_VOLATILE */
        if (create && RA(6)) *(u32 *)RA(6) = made ? 1 : 2;   /* REG_CREATED_NEW_KEY / REG_OPENED_EXISTING_KEY */
        int i = h_alloc(H_KEY); snprintf(htab[i].path, sizeof htab[i].path, "%s", p); htab[i].rk_hive = k.hive; htab[i].rk_cell = k.cell; htab[i].rk_gen = rk_gen;
        *(u64 *)RA(0) = I2H(i);
        if (trace) fprintf(stderr, "   key: %s -> found\n", p); return ST_OK;
    }
    if (SCIS(name, "NtQueryValueKey")) {
        reg_init(); rk_t k; struct handle *h; NTSTATUS st = reg_key(RA(0), &k, &h); if (st) return st;
        const u16 *w; u32 nb; reg_vname((struct ustr *)RA(1), &w, &nb); unsigned r = 0;
        st = rk_query_value(k, w, nb, (int)RA(2), (void *)RA(3), (u32)RA(4), &r);
        if (st == ST_NOT_FOUND) { if (trace || miss_on()) { char nm[300] = ""; if (nb) u16_to_ascii(w, nb / 2, nm, sizeof nm); if (trace) fprintf(stderr, "   value: %s\\%s -> missing\n", h->path, nm); miss_log("value %s\\%s", h->path, nm); } return st; }
        if (RA(5)) *(u32 *)RA(5) = r; return st;
    }
    if (SCIS(name, "NtEnumerateValueKey") || SCIS(name, "NtEnumerateKey")) {
        reg_init(); rk_t k; NTSTATUS st = reg_key(RA(0), &k, NULL); if (st) return st; unsigned r = 0;
        st = (name[11] == 'V' ? rk_enum_value : rk_enum_key)(k, (u32)RA(1), (int)RA(2), (void *)RA(3), (u32)RA(4), &r);
        if (st != (NTSTATUS)0x8000001A && RA(5)) *(u32 *)RA(5) = r; return st;
    }
    if (SCIS(name, "NtQueryKey")) {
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
    if (SCIS(name, "NtSetValueKey")) {
        reg_init(); rk_t k; struct handle *h; NTSTATUS st = reg_key(RA(0), &k, &h); if (st) return st;
        const u16 *w; u32 nb; reg_vname((struct ustr *)RA(1), &w, &nb);
        st = rk_set_value(k, w, nb, (u32)RA(3), (const void *)RA(4), (u32)RA(5));
        if (!st && reg_seeded && getenv("NT_REG_SAVE")) { char nm[300] = ""; if (nb) u16_to_ascii(w, nb / 2, nm, sizeof nm); reg_note(h->path, nm); }
        if (!st && nb <= 1024) regj_log('V', h->path, w, nb, (u32)RA(3), (const u8 *)RA(4), (u32)RA(5));
        return st;
    }
    if (SCIS(name, "NtDeleteValueKey")) {
        reg_init(); rk_t k; struct handle *h; NTSTATUS st = reg_key(RA(0), &k, &h); if (st) return st;
        const u16 *w; u32 nb; reg_vname((struct ustr *)RA(1), &w, &nb); st = rk_delete_value(k, w, nb);
        if (!st && nb <= 1024) regj_log('v', h->path, w, nb, 0, NULL, 0);
        return st;
    }
    if (SCIS(name, "NtDeleteKey")) {
        reg_init(); rk_t k; struct handle *h; NTSTATUS st = reg_key(RA(0), &k, &h); if (st) return st; st = rk_delete_key(k);
        if (!st) regj_log('D', h->path, NULL, 0, 0, NULL, 0);
        return st;
    }
    if (SCIS(name, "NtQueryObject")) {
        struct handle *h = h_get(RA(0)); u32 cls = (u32)RA(1); u8 *buf = (u8 *)RA(2); u32 len = (u32)RA(3); u32 *ret = (u32 *)RA(4);
        if (!h || h->type == H_NONE) return ST_INVALID_HANDLE;
        if (cls == 0) { if (ret) *ret = 0x38; if (len < 0x38) return ST_INFO_LEN; memset(buf, 0, 0x38); *(u32 *)(buf + 4) = h->type == H_KEY ? 0xF003F : h->gaccv ? h->gacc : 0x1F01FF; *(u32 *)(buf + 8) = 1; *(u32 *)(buf + 12) = 1; return ST_OK; }
        if (cls == 1 && h->type == H_KEY) { char full[1200]; snprintf(full, sizeof full, "%s", h->path); if (!strncasecmp(full, "\\Registry\\", 10)) memcpy(full, "\\REGISTRY\\", 10);
            u32 nl = (u32)strlen(full) * 2, need = 16 + nl + 2; if (ret) *ret = need; if (len < need) return ST_INFO_LEN; memset(buf, 0, need); *(u16 *)buf = (u16)nl; *(u16 *)(buf + 2) = (u16)(nl + 2); *(u64 *)(buf + 8) = (u64)(buf + 16);
            for (u32 i = 0; i < nl / 2; i++) ((u16 *)(buf + 16))[i] = (u8)full[i]; return ST_OK; }
        *handled = 0; return 0;
    }
    if (SCIS(name, "NtFlushKey")) { if (regj_fd >= 0) fdatasync(regj_fd); return ST_OK; }   /* the hives are in memory; the journal is the stable copy */
    if (SCIS(name, "NtNotifyChangeKey") || SCIS(name, "NtNotifyChangeMultipleKeys")) return ST_NOTIMPL;
    *handled = 0; return 0;
#undef RA
}
