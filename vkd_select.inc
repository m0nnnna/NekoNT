/* vkd_select.inc - which programs make direct driver calls, and so which build runs them (both builds).
   NT_DIRECT=Wow.exe,... lists program file names (case ignored). A 64-bit program on the list runs in ntlayer-direct, next to this binary, if
   that file is there and starts; every other program runs in ntlayer. The same rule at start-up and for every child process. A listed program
   that has to stay on the bridge says why, once, when it loads Vulkan. With NT_DIRECT unset nothing here changes anything. */
static char vkd_image[260];   /* this process's program, file name only */
static char vkd_why[120];     /* why a listed program is in the static build (from whoever chose it: NT_VKD_WHY) */
static const char *vkd_basename(const char *p) { const char *name = p; for (; *p; p++) if (*p == '\\' || *p == '/') name = p + 1; return name; }
static int vkd_listed(const char *ntpath)
{
    const char *l = getenv("NT_DIRECT"); if (!l || !ntpath) return 0;
    const char *name = vkd_basename(ntpath); size_t nl = strlen(name);
    while (*l) {
        const char *e = strchr(l, ','); size_t len = e ? (size_t)(e - l) : strlen(l);
        if (len && len == nl && !strncasecmp(l, name, len)) return 1;
        l += len + (e != NULL);
    }
    return 0;
}
/* the one line a process that could go direct prints when its Vulkan driver loads, whatever NT_QUIET says */
static void vkd_route(const char *reason)
{
    char b[700]; int n = reason ? snprintf(b, sizeof b, "[gpu] route: bridge (%s) [%llu %s]\n", reason, (unsigned long long)NTID(getpid()), vkd_image)
                                : snprintf(b, sizeof b, "[gpu] route: direct driver [%llu %s]\n", (unsigned long long)NTID(getpid()), vkd_image);
    if (n > 0 && write(2, b, (size_t)n < sizeof b ? (size_t)n : sizeof b - 1)) {}
}
static int vkd_image64(const char *hostpath)   /* a PE32+ image for x86-64 */
{
    int fd = open(hostpath, O_RDONLY | O_CLOEXEC); if (fd < 0) return 0;
    u8 h[0x40], pe[0x1a]; u32 off = 0; int r = 0;
    if (pread(fd, h, sizeof h, 0) == sizeof h && h[0] == 'M' && h[1] == 'Z') {
        memcpy(&off, h + 0x3c, 4);
        if (pread(fd, pe, sizeof pe, off) == sizeof pe && !memcmp(pe, "PE\0\0", 4)) r = pe[4] == 0x64 && pe[5] == 0x86 && pe[0x18] == 0x0b && pe[0x19] == 0x02;
    }
    close(fd); return r;
}
static int vkd_probe(const char *bin)   /* does ntlayer-direct start here, with a Vulkan loader to load? */
{
    pid_t p = fork(); if (p < 0) return 0;
    if (p == 0) { for (int s = 1; s < 32; s++) signal(s, SIG_DFL); int nul = open("/dev/null", O_WRONLY); if (nul >= 0) { dup2(nul, 1); dup2(nul, 2); }
        execl(bin, "ntlayer-direct", "--vkd-probe", (char *)NULL); _exit(127); }
    int st = 0; pid_t w; do w = waitpid(p, &st, 0); while (w < 0 && errno == EINTR);
    return w == p && WIFEXITED(st) && WEXITSTATUS(st) == 0;
}
/* the binary that should run the image ntimg. *why: set when a listed 64-bit program has to stay on the bridge */
static const char *vkd_pick(const char *ntimg, const char *self, const char **why)
{
    static __thread char path[1100]; *why = NULL;
    if (!getenv("NT_DIRECT")) return self;
    char dir[1024]; ssize_t n = readlink("/proc/self/exe", dir, sizeof dir - 1); if (n <= 0) return self; dir[n] = 0;
    char *sl = strrchr(dir, '/'); if (!sl) return self; *sl = 0;
    char host[1100];
    if (vkd_listed(ntimg) && !nt_to_host(ntimg, host, sizeof host) && vkd_image64(host)) {
        snprintf(path, sizeof path, "%s/ntlayer-direct", dir);
        if (access(path, X_OK)) *why = "missing ntlayer-direct";
        else if (!vkd_probe(path)) *why = "probe failed";
        else { if (getenv("NT_VKD_LOG")) fprintf(stderr, "[vkd] %s -> ntlayer-direct\n", vkd_basename(ntimg)); return path; }
    }
    snprintf(path, sizeof path, "%s/ntlayer", dir);
    if (access(path, X_OK)) return self;
    if (getenv("NT_VKD_LOG")) fprintf(stderr, "[vkd] %s -> ntlayer\n", vkd_basename(ntimg));
    return path;
}
/* in the child, just before exec: tell the program why it is not direct (never inherited from the parent) */
static void vkd_pass_why(const char *why) { if (why) setenv("NT_VKD_WHY", why, 1); else unsetenv("NT_VKD_WHY"); }
