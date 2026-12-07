/* Host test for w32ksyms.inc (the win32k.syms loader).   gcc -Wall -o w32k_syms_host tests/w32k_syms_host.c && ./w32k_syms_host <empty dir> */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "../w32ksyms.inc"

static int fails;
#define CHECK(x) do { if (!(x)) { printf("FAIL line %d: %s\n", __LINE__, #x); fails++; } } while (0)

static const char *GOOD = "SynchronizeDriver 0xfbc30\nUserEnterShared 0x905a0\nUserEnterExclusive 0x90100\n"
                          "UserLeave 0x90290\nProcessTimers 0xa4cd0\nco_IntGraphicsCheck 0x5d250\nMasterTimer 0x23b8f8\n";
static char dir[900], sys_path[1000], syms_path[1000];

static void put(const char *path, const void *data, size_t n)
{
    FILE *f = fopen(path, "wb"); if (!f || fwrite(data, 1, n, f) != n) { perror(path); exit(2); } fclose(f);
}
static void put_syms(const char *sha, const char *body)
{
    char b[2000]; snprintf(b, sizeof b, "sha256 %s\n%s", sha, body); put(syms_path, b, strlen(b));
}
static char err[6000];
static int load(struct w32k_syms *s) { memset(s, 0, sizeof *s); err[0] = 0; return w32k_syms_load(syms_path, sys_path, s, err, sizeof err); }

#define ABC "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad"

int main(int argc, char **argv)
{
    if (argc != 2) { fprintf(stderr, "usage: %s <empty dir>\n", argv[0]); return 2; }
    snprintf(dir, sizeof dir, "%s", argv[1]);
    snprintf(sys_path, sizeof sys_path, "%s/win32k.sys", dir); snprintf(syms_path, sizeof syms_path, "%s/win32k.syms", dir);
    struct w32k_syms s;

    put(sys_path, "abc", 3); put_syms(ABC, GOOD);
    CHECK(load(&s) == 0);
    CHECK(s.sync_driver == 0xfbc30 && s.enter_shared == 0x905a0 && s.enter_excl == 0x90100);
    CHECK(s.leave == 0x90290 && s.process_timers == 0xa4cd0 && s.master_timer == 0x23b8f8 && s.graphics_check == 0x5d250);
    CHECK(!s.pti_raw && !s.cur_session && !s.pending_sys);
    { char b[1000]; snprintf(b, sizeof b, "%sptiRawInput 0x266a10\nUserGetCurrentSession 0xaf110\n", GOOD); put_syms(ABC, b); }
    CHECK(load(&s) == 0); CHECK(s.pti_raw == 0x266a10 && s.cur_session == 0xaf110 && !s.mouse_dev && !s.pending_sys);

    /* a file longer than one read buffer, hashed by the system's sha256sum; also every length around the SHA-256 padding boundary */
    static unsigned char big[200003];
    for (size_t i = 0; i < sizeof big; i++) big[i] = (unsigned char)(i * 31 + 7);
    size_t lens[] = { sizeof big, 0, 55, 56, 63, 64, 65, 65536 };
    for (unsigned k = 0; k < sizeof lens / sizeof *lens; k++) {
        put(sys_path, big, lens[k]);
        char cmd[1100], sha[80] = ""; snprintf(cmd, sizeof cmd, "sha256sum '%s'", sys_path);
        FILE *p = popen(cmd, "r"); if (!p || fscanf(p, "%64s", sha) != 1) { perror("sha256sum"); return 2; } pclose(p);
        put_syms(sha, GOOD);
        CHECK(load(&s) == 0);
    }

    put(sys_path, "abcd", 4); put_syms(ABC, GOOD);           /* win32k.sys replaced after the tree was made */
    CHECK(load(&s) == -1); CHECK(strstr(err, sys_path)); CHECK(strstr(err, "mksysroot"));
    /* the first fix offered keeps what is installed: rewrite only win32k.syms */
    { char want_cmd[2200]; snprintf(want_cmd, sizeof want_cmd, "python3 tools/win32k_syms.py '%s' '%s'", sys_path, syms_path);
      char *keep = strstr(err, want_cmd), *erase = strstr(err, "--fresh-sysroot");
      CHECK(keep); CHECK(erase); CHECK(keep && erase && keep < erase); }

    put(sys_path, "abc", 3);
    remove(syms_path);
    CHECK(load(&s) == -1); CHECK(strstr(err, syms_path)); CHECK(strstr(err, "mksysroot"));

    put_syms(ABC, "SynchronizeDriver 0xfbc30\nUserEnterShared 0x905a0\nUserEnterExclusive 0x90100\nUserLeave 0x90290\nProcessTimers 0xa4cd0\nco_IntGraphicsCheck 0x5d250\n");
    CHECK(load(&s) == -1); CHECK(strstr(err, "MasterTimer"));

    const char *bad[] = { "MasterTimer 0x0\n", "MasterTimer zz\n", "MasterTimer 0x100000000\n", "MasterTimer 0x10junk\n" };
    for (unsigned k = 0; k < 4; k++) {
        char body[1000]; snprintf(body, sizeof body, "%.*s%s", (int)(strstr(GOOD, "MasterTimer") - GOOD), GOOD, bad[k]);
        put_syms(ABC, body);
        CHECK(load(&s) == -1);
    }

    put_syms(ABC, GOOD); remove(sys_path);
    CHECK(load(&s) == -1); CHECK(strstr(err, sys_path));

    printf(fails ? "%d checks failed\n" : "w32ksyms: all checks passed\n", fails);
    return fails != 0;
}
