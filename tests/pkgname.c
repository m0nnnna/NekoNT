/* The kernel32 app-package functions that WebView2 imports, in a process with no package identity and no installed
 * packages. Looked up by name, so a kernel32 without them gives a failure per function instead of a loader error.
 * usage: pkgname.exe <result file> */
#include <windows.h>
#include <stdio.h>
#include <string.h>

#define NOT_A_PACKAGE 15700 /* APPMODEL_ERROR_NO_PACKAGE */

typedef struct
{
    UINT32 reserved, arch;
    USHORT revision, build, minor, major;
    WCHAR *name, *publisher, *resourceId, *publisherId;
} PKG_ID;

static FILE *out;
static int checks, failed;

static void check(int ok, const char *what, long got)
{
    checks++;
    if (!ok)
    {
        failed++;
        fprintf(out, "FAIL %s (got %ld)\n", what, got);
    }
}

static void *need(const char *name)
{
    void *p = (void *)GetProcAddress(GetModuleHandleW(L"kernel32.dll"), name);
    check(p != NULL, name, 0);
    return p;
}

static const WCHAR *full = L"MSTeams_26304.1207.5384.858_x64__8wekyb3d8bbwe";

int main(int argc, char **argv)
{
    LONG (WINAPI *family)(const WCHAR *, UINT32 *, WCHAR *);
    LONG (WINAPI *idfn)(const WCHAR *, UINT32, UINT32 *, BYTE *);
    LONG (WINAPI *curfamily)(UINT32 *, WCHAR *);
    LONG (WINAPI *curpath)(UINT32 *, WCHAR *);
    LONG (WINAPI *openinfo)(const WCHAR *, UINT32, void **);
    LONG (WINAPI *appids)(void *, UINT32 *, BYTE *, UINT32 *);
    union { PKG_ID id; BYTE bytes[512]; } buf;
    WCHAR text[128];
    UINT32 len, count, need_len;
    void *ref;
    LONG r;

    if (argc < 2 || !(out = fopen(argv[1], "w")))
        return 2;

    family = need("PackageFamilyNameFromFullName");
    if (family)
    {
        len = 0;
        r = family(full, &len, NULL);
        check(r == ERROR_INSUFFICIENT_BUFFER, "family: size query", r);
        check(len == 22, "family: size", len);
        len = 128;
        r = family(full, &len, text);
        check(r == ERROR_SUCCESS && !wcscmp(text, L"MSTeams_8wekyb3d8bbwe"), "family: value", r);
        len = 21;
        r = family(full, &len, text);
        check(r == ERROR_INSUFFICIENT_BUFFER && len == 22, "family: one short", r);
        len = 128;
        r = family(L"not-a-full-name", &len, text);
        check(r == ERROR_INVALID_PARAMETER, "family: malformed name", r);
        r = family(full, NULL, text);
        check(r == ERROR_INVALID_PARAMETER, "family: no length", r);
    }

    idfn = need("PackageIdFromFullName");
    if (idfn)
    {
        need_len = 0;
        r = idfn(full, 0, &need_len, NULL);
        check(r == ERROR_INSUFFICIENT_BUFFER, "id: size query", r);
        check(need_len > sizeof(PKG_ID) && need_len <= sizeof(buf), "id: size", need_len);
        len = sizeof(buf);
        memset(&buf, 0xcc, sizeof(buf));
        r = idfn(full, 0, &len, buf.bytes);
        check(r == ERROR_SUCCESS, "id: call", r);
        if (r == ERROR_SUCCESS)
        {
            check(len == need_len, "id: returned size", len);
            check(buf.id.arch == 9 /* AMD64 */, "id: architecture", buf.id.arch);
            check(buf.id.major == 26304 && buf.id.minor == 1207 && buf.id.build == 5384 && buf.id.revision == 858,
                  "id: version", buf.id.major);
            check(buf.id.name && !wcscmp(buf.id.name, L"MSTeams"), "id: name", 0);
            check(buf.id.resourceId && !buf.id.resourceId[0], "id: empty resource id", 0);
            check(buf.id.publisherId && !wcscmp(buf.id.publisherId, L"8wekyb3d8bbwe"), "id: publisher id", 0);
        }
        len = sizeof(buf);
        r = idfn(L"MSTeams_26304.1207.5384.858_x64", 0, &len, buf.bytes);
        check(r == ERROR_INVALID_PARAMETER, "id: malformed name", r);
    }

    curfamily = need("GetCurrentPackageFamilyName");
    if (curfamily)
    {
        len = 128;
        r = curfamily(&len, text);
        check(r == NOT_A_PACKAGE, "current family: no package", r);
        r = curfamily(NULL, text);
        check(r == ERROR_INVALID_PARAMETER, "current family: no length", r);
    }

    curpath = need("GetCurrentPackagePath");
    if (curpath)
    {
        len = 128;
        r = curpath(&len, text);
        check(r == NOT_A_PACKAGE, "current path: no package", r);
        r = curpath(NULL, text);
        check(r == ERROR_INVALID_PARAMETER, "current path: no length", r);
    }

    openinfo = need("OpenPackageInfoByFullName");
    if (openinfo)
    {
        ref = NULL;
        r = openinfo(full, 0, &ref);
        check(r == ERROR_NOT_FOUND && !ref, "open info: not installed", r);
        r = openinfo(L"not-a-full-name", 0, &ref);
        check(r == ERROR_INVALID_PARAMETER, "open info: malformed name", r);
        r = openinfo(full, 0, NULL);
        check(r == ERROR_INVALID_PARAMETER, "open info: no result pointer", r);
    }

    appids = need("GetPackageApplicationIds");
    if (appids)
    {
        len = 0;
        count = 7;
        r = appids(NULL, &len, NULL, &count);
        check(r == ERROR_INVALID_PARAMETER, "application ids: no reference", r);
    }

    fprintf(out, "%d checks, %d failed\n%s\n", checks, failed, failed ? "PKGNAME FAIL" : "PKGNAME OK");
    fclose(out);
    return failed != 0;
}
