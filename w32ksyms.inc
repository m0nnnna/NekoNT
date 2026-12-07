/* w32ksyms.inc - the addresses of the win32k.sys functions and data ntlayer calls directly. mksysroot.py reads them from the
   win32k.sys it installs (tools/win32k_syms.py) into sysroot/win32k.syms: a "sha256 <hex>" line, then "<name> 0x<rva>" lines.
   They are only used if win32k.sys is still the file they came from. Needs only libc; tests/w32k_syms_host.c builds it alone. */
#include <errno.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

struct w32k_syms { unsigned sync_driver, enter_shared, enter_excl, leave, process_timers, graphics_check, master_timer,
    gui_apps, mouse_dev, kbd_dev, pending_sys, pti_raw, cur_session /* optional, 0 if absent */; };

struct w32k_sha { uint32_t h[8]; uint8_t block[64]; uint64_t len; };
static void w32k_sha_block(struct w32k_sha *s)
{
    static const uint32_t k[64] = {
        0x428a2f98, 0x71374491, 0xb5c0fbcf, 0xe9b5dba5, 0x3956c25b, 0x59f111f1, 0x923f82a4, 0xab1c5ed5, 0xd807aa98, 0x12835b01, 0x243185be, 0x550c7dc3, 0x72be5d74, 0x80deb1fe, 0x9bdc06a7, 0xc19bf174,
        0xe49b69c1, 0xefbe4786, 0x0fc19dc6, 0x240ca1cc, 0x2de92c6f, 0x4a7484aa, 0x5cb0a9dc, 0x76f988da, 0x983e5152, 0xa831c66d, 0xb00327c8, 0xbf597fc7, 0xc6e00bf3, 0xd5a79147, 0x06ca6351, 0x14292967,
        0x27b70a85, 0x2e1b2138, 0x4d2c6dfc, 0x53380d13, 0x650a7354, 0x766a0abb, 0x81c2c92e, 0x92722c85, 0xa2bfe8a1, 0xa81a664b, 0xc24b8b70, 0xc76c51a3, 0xd192e819, 0xd6990624, 0xf40e3585, 0x106aa070,
        0x19a4c116, 0x1e376c08, 0x2748774c, 0x34b0bcb5, 0x391c0cb3, 0x4ed8aa4a, 0x5b9cca4f, 0x682e6ff3, 0x748f82ee, 0x78a5636f, 0x84c87814, 0x8cc70208, 0x90befffa, 0xa4506ceb, 0xbef9a3f7, 0xc67178f2 };
    uint32_t w[64], v[8];
#define W32K_ROR(x, n) (((x) >> (n)) | ((x) << (32 - (n))))
    for (int i = 0; i < 16; i++) w[i] = (uint32_t)s->block[4*i] << 24 | (uint32_t)s->block[4*i+1] << 16 | (uint32_t)s->block[4*i+2] << 8 | s->block[4*i+3];
    for (int i = 16; i < 64; i++) {
        uint32_t a = W32K_ROR(w[i-15], 7) ^ W32K_ROR(w[i-15], 18) ^ (w[i-15] >> 3), b = W32K_ROR(w[i-2], 17) ^ W32K_ROR(w[i-2], 19) ^ (w[i-2] >> 10);
        w[i] = w[i-16] + a + w[i-7] + b;
    }
    memcpy(v, s->h, sizeof v);
    for (int i = 0; i < 64; i++) {
        uint32_t e1 = W32K_ROR(v[4], 6) ^ W32K_ROR(v[4], 11) ^ W32K_ROR(v[4], 25), ch = (v[4] & v[5]) ^ (~v[4] & v[6]);
        uint32_t t1 = v[7] + e1 + ch + k[i] + w[i];
        uint32_t e0 = W32K_ROR(v[0], 2) ^ W32K_ROR(v[0], 13) ^ W32K_ROR(v[0], 22), mj = (v[0] & v[1]) ^ (v[0] & v[2]) ^ (v[1] & v[2]);
        memmove(v + 1, v, 7 * sizeof *v); v[4] += t1; v[0] = t1 + e0 + mj;
    }
    for (int i = 0; i < 8; i++) s->h[i] += v[i];
#undef W32K_ROR
}
static void w32k_sha_add(struct w32k_sha *s, const uint8_t *p, size_t n)
{
    while (n--) { s->block[s->len++ % 64] = *p++; if (!(s->len % 64)) w32k_sha_block(s); }
}
static int w32k_sha_file(const char *path, char hex[65])
{
    FILE *f = fopen(path, "rb"); if (!f) return -1;
    struct w32k_sha s = { { 0x6a09e667, 0xbb67ae85, 0x3c6ef372, 0xa54ff53a, 0x510e527f, 0x9b05688c, 0x1f83d9ab, 0x5be0cd19 }, {0}, 0 };
    uint8_t buf[16384]; size_t n;
    while ((n = fread(buf, 1, sizeof buf, f)) > 0) w32k_sha_add(&s, buf, n);
    int bad = ferror(f); fclose(f); if (bad) return -1;
    uint64_t bits = s.len * 8; uint8_t pad = 0x80;
    w32k_sha_add(&s, &pad, 1); pad = 0; while (s.len % 64 != 56) w32k_sha_add(&s, &pad, 1);
    for (int i = 7; i >= 0; i--) { uint8_t b = (uint8_t)(bits >> (8 * i)); w32k_sha_add(&s, &b, 1); }
    for (int i = 0; i < 8; i++) snprintf(hex + 8 * i, 9, "%08x", s.h[i]);
    return 0;
}

/* 0, or -1 with the reason in err */
static int w32k_syms_load(const char *syms_path, const char *win32k_path, struct w32k_syms *out, char *err, size_t errlen)
{
    enum { NSYMS = 13 };
    static const char *const names[NSYMS] = { "SynchronizeDriver", "UserEnterShared", "UserEnterExclusive", "UserLeave", "ProcessTimers", "co_IntGraphicsCheck", "MasterTimer",
        "NrGuiAppsRunning", "ghMouseDevice", "ghKeyboardDevice", "gdwPendingSystemThreads", "ptiRawInput",
        "UserGetCurrentSession" };
    unsigned *const slots[NSYMS] = { &out->sync_driver, &out->enter_shared, &out->enter_excl, &out->leave, &out->process_timers, &out->graphics_check, &out->master_timer,
        &out->gui_apps, &out->mouse_dev, &out->kbd_dev, &out->pending_sys, &out->pti_raw, &out->cur_session };
    /* the first fix keeps what is installed in the tree; remaking it does not */
    char fix[2600]; snprintf(fix, sizeof fix, "To keep what is installed, rewrite it from the NekoNT source folder:\n"
        "  python3 tools/win32k_syms.py '%s' '%s'\n"
        "or make the tree again with mksysroot.py (./build.sh --fresh-sysroot ERASES sysroot/c)", win32k_path, syms_path);
    char want[65] = "", have[65], line[256];
    for (int i = 0; i < NSYMS; i++) *slots[i] = 0;
    FILE *f = fopen(syms_path, "r");
    if (!f) { snprintf(err, errlen, "cannot read %s (%s). %s", syms_path, strerror(errno), fix); return -1; }
    while (fgets(line, sizeof line, f)) {
        char *val = strchr(line, ' '); if (!val) continue;
        *val++ = 0; val[strcspn(val, "\r\n")] = 0;
        if (!strcmp(line, "sha256")) { if (strlen(val) == 64) memcpy(want, val, 65); continue; }
        for (int i = 0; i < NSYMS; i++) if (!strcmp(line, names[i])) {
            char *end = val; unsigned long long a = !strncmp(val, "0x", 2) ? strtoull(val, &end, 16) : 0;
            *slots[i] = (*end || a > 0xffffffffull) ? 0 : (unsigned)a;
        }
    }
    fclose(f);
    for (int i = 0; i < 7; i++) if (!*slots[i]) { snprintf(err, errlen, "%s has no usable address for %s. %s", syms_path, names[i], fix); return -1; }
    if (w32k_sha_file(win32k_path, have)) { snprintf(err, errlen, "cannot read %s to check it", win32k_path); return -1; }
    if (strcmp(want, have)) { snprintf(err, errlen, "%s is not the file %s was made from. %s", win32k_path, syms_path, fix); return -1; }
    return 0;
}
