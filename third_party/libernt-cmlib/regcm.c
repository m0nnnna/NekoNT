/* NekoNT glue over the LiberNT hive engine (included last by cmlib_all.c).
   GPL-3.0-or-later. Everything registry-structural is done by the engine:
   path walk + reparse points (RegpCreateOrOpenKey), key/value creation
   (CmiAddSubKey, CmpSetValueKeyNew/Existing), deletion (RegDeleteKeyW,
   RegDeleteValueW) and NT info-class formatting (CmpQueryKeyData,
   CmpQueryKeyValueData). This file only mounts hive files, maps between
   rk_t and MEMKEY, and patches the key name/time before formatting. */
#include <time.h>
#include "regcm.h"

/* ---- host replacements for three mkhive/rtl.c stubs (renamed in cmlib_all.c) ---- */
LONG NTAPI RtlCompareUnicodeString(PCUNICODE_STRING a, PCUNICODE_STRING b, BOOLEAN ci)
{
    ULONG na = a->Length / sizeof(WCHAR), nb = b->Length / sizeof(WCHAR), n = na < nb ? na : nb;
    for (ULONG i = 0; i < n; i++) {
        WCHAR c1 = a->Buffer[i], c2 = b->Buffer[i];
        if (ci) { c1 = RtlUpcaseUnicodeChar(c1); c2 = RtlUpcaseUnicodeChar(c2); }
        if (c1 != c2) return c1 < c2 ? -1 : 1;
    }
    return (LONG)na - (LONG)nb;
}
VOID NTAPI KeQuerySystemTime(PLARGE_INTEGER t)
{
    struct timespec ts; clock_gettime(CLOCK_REALTIME, &ts);
    t->QuadPart = ((LONGLONG)ts.tv_sec + 11644473600LL) * 10000000LL + ts.tv_nsec / 100;
}

unsigned rk_gen;
static LONGLONG rk_load_time;

#define RK_NOT_FOUND 0xC0000034u
#define RK_NO_MORE 0x8000001Au
#define RK_FAIL 0xC0000001u
#define RK_DENIED 0xC0000022u
#define RK_CANNOT_DELETE 0xC0000121u

static int rk_mount(const char *dir, const char *file, PCWSTR path, PCMHIVE h, PUCHAR sd, ULONG sdlen)
{
    char fn[1024]; snprintf(fn, sizeof fn, "%s/%s", dir, file);
    FILE *f = fopen(fn, "rb");
    if (!f) { if (!ConnectRegistry(NULL, path, h, sd, sdlen)) fprintf(stderr, "regcm: cannot create empty %s\n", file); return 0; }
    fseek(f, 0, SEEK_END); long sz = ftell(f); fseek(f, 0, SEEK_SET);
    void *buf = malloc(sz > 0 ? sz : 1); long got = buf ? (long)fread(buf, 1, sz, f) : 0; fclose(f);
    RtlZeroMemory(h, sizeof *h);
    NTSTATUS st = got == sz ? HvInitialize(&h->Hive, HINIT_MEMORY, 0, HFILE_TYPE_PRIMARY, buf, CmpAllocate, CmpFree, CmpFileWrite, CmpFileRead, 1, NULL) : STATUS_UNSUCCESSFUL;
    free(buf);
    if (!NT_SUCCESS(st)) { fprintf(stderr, "regcm: %s: HvInitialize 0x%08x, using an empty hive\n", fn, (unsigned)st); ConnectRegistry(NULL, path, h, sd, sdlen); return 0; }
    /* Saved hives carry stale volatile subkey lists; purge them as the kernel does at load. */
    CM_CHECK_REGISTRY_STATUS cs = CmCheckRegistry(h, CM_CHECK_REGISTRY_PURGE_VOLATILES | CM_CHECK_REGISTRY_VALIDATE_HIVE);
    if (!CM_CHECK_REGISTRY_SUCCESS(cs)) fprintf(stderr, "regcm: %s: CmCheckRegistry %u\n", fn, (unsigned)cs);
    InsertTailList(&CmiHiveListHead, &h->HiveList);
    PMEMKEY nk; PREPARSE_POINT rp = malloc(sizeof *rp);
    if (!rp || RegCreateKeyExW(NULL, path, 0, NULL, REG_OPTION_VOLATILE, 0, NULL, (PHKEY)&nk, NULL) != ERROR_SUCCESS) { free(rp); return 0; }
    rp->SourceHive = nk->RegistryHive; rp->SourceKeyCellOffset = nk->KeyCellOffset;
    rp->DestinationHive = h; rp->DestinationKeyCellOffset = h->Hive.BaseBlock->RootCell;
    InsertTailList(&CmiReparsePointsHead, &rp->ListEntry);
    free(nk);
    return 1;
}

/* Registry links (REG_LINK keys in NT) as engine reparse points. The table keeps their paths so the glue can give a
   handle the canonical (target) name, which is what NtQueryKey(KeyNameInformation) returns on Windows and what
   wow64.dll's redirection compares against. */
static struct { char *link, *target; } rk_links[64];
static int rk_nlinks;
static int rk_wpath(const char *s, WCHAR *w, size_t cap) { size_t i = 0; for (; s[i] && i + 1 < cap; i++) w[i] = (unsigned char)s[i]; w[i] = 0; return (int)i; }
static int rk_exists(const char *path) { WCHAR w[512]; HKEY k; rk_wpath(path, w, 512); if (RegpCreateOrOpenKey(NULL, w, FALSE, FALSE, &k) != ERROR_SUCCESS) return 0; RegCloseKey(k); return 1; }
/* As CmpCreateBootLink, but an existing key is shadowed rather than an error: the saved hives carry the stub keys. */
static void rk_link(const char *link, const char *target)
{
    WCHAR wl[512], wt[512]; HKEY t;
    if (rk_nlinks == 64) return;
    rk_wpath(link, wl, 512); rk_wpath(target, wt, 512);
    if (RegpCreateOrOpenKey(NULL, wt, FALSE, FALSE, &t) != ERROR_SUCCESS) return;
    if (CreateSymLink(wl, NULL, t)) { rk_links[rk_nlinks].link = strdup(link); rk_links[rk_nlinks].target = strdup(target); rk_nlinks++; }
    RegCloseKey(t);
}
/* Rewrite a link prefix to its target (case-insensitive, whole elements), repeatedly, so paths through links are canonical. */
void rk_canon(char *p, unsigned sz)
{
    for (int pass = 0, hit = 1; hit && pass < 8; pass++) {
        hit = 0;
        for (int i = 0; i < rk_nlinks; i++) {
            size_t n = strlen(rk_links[i].link), tn = strlen(rk_links[i].target), pn = strlen(p);
            if (pn < n || strncasecmp(p, rk_links[i].link, n) || (p[n] && p[n] != '\\') || pn - n + tn >= sz) continue;
            memmove(p + tn, p + n, pn - n + 1); memcpy(p, rk_links[i].target, tn); hit = 1;
        }
    }
}

/* Lifted from LiberNT ntos/config/cmstartup.c CmpCreateWow64Links/CmpLinkWow64SharedKey (the shared keys of
   "Registry Keys Affected by WOW64"): Wow6432Node\Classes is the 32-bit HKCR view, a few class trees and the
   shared SOFTWARE keys are one tree for both views. */
static void rk_wow64_links(void)
{
    static const char *SharedClasses[] = { "AppID", "Protocols", "TypeLib" };
    static const char *SharedKeys[] = {
        "Clients", "Microsoft\\COM3", "Microsoft\\Cryptography\\Calais\\Current", "Microsoft\\Cryptography\\Calais\\Readers",
        "Microsoft\\Cryptography\\Services", "Microsoft\\CTF\\SystemShared", "Microsoft\\CTF\\TIP", "Microsoft\\DFS",
        "Microsoft\\Driver Signing", "Microsoft\\EnterpriseCertificates", "Microsoft\\EventSystem", "Microsoft\\MSMQ",
        "Microsoft\\Non-Driver Signing", "Microsoft\\Notepad\\DefaultFonts", "Microsoft\\OLE", "Microsoft\\RAS", "Microsoft\\RPC",
        "Microsoft\\SystemCertificates", "Microsoft\\TermServLicensing", "Microsoft\\Transaction Server",
        "Microsoft\\Windows\\CurrentVersion\\App Paths", "Microsoft\\Windows\\CurrentVersion\\Control Panel\\Cursors\\Schemes",
        "Microsoft\\Windows\\CurrentVersion\\Explorer\\AutoplayHandlers", "Microsoft\\Windows\\CurrentVersion\\Explorer\\DriveIcons",
        "Microsoft\\Windows\\CurrentVersion\\Explorer\\KindMap", "Microsoft\\Windows\\CurrentVersion\\Group Policy",
        "Microsoft\\Windows\\CurrentVersion\\Policies", "Microsoft\\Windows\\CurrentVersion\\PreviewHandlers",
        "Microsoft\\Windows\\CurrentVersion\\Setup", "Microsoft\\Windows\\CurrentVersion\\Telephony\\Locations",
        "Microsoft\\Windows NT\\CurrentVersion\\Console", "Microsoft\\Windows NT\\CurrentVersion\\FontDpi",
        "Microsoft\\Windows NT\\CurrentVersion\\FontLink", "Microsoft\\Windows NT\\CurrentVersion\\FontMapper",
        "Microsoft\\Windows NT\\CurrentVersion\\Fonts", "Microsoft\\Windows NT\\CurrentVersion\\FontSubstitutes",
        "Microsoft\\Windows NT\\CurrentVersion\\Gre_Initialize", "Microsoft\\Windows NT\\CurrentVersion\\Image File Execution Options",
        "Microsoft\\Windows NT\\CurrentVersion\\LanguagePack", "Microsoft\\Windows NT\\CurrentVersion\\NetworkCards",
        "Microsoft\\Windows NT\\CurrentVersion\\Perflib", "Microsoft\\Windows NT\\CurrentVersion\\Ports",
        "Microsoft\\Windows NT\\CurrentVersion\\Print", "Microsoft\\Windows NT\\CurrentVersion\\ProfileList",
        "Microsoft\\Windows NT\\CurrentVersion\\Time Zones", "Policies", "RegisteredApplications",
    };
    char l[512], t[512]; HKEY k;
    if (RegCreateKeyW(NULL, L"Registry\\Machine\\SOFTWARE\\Wow6432Node", &k) != ERROR_SUCCESS) return;
    RegCloseKey(k);
    if (RegCreateKeyW(NULL, L"Registry\\Machine\\SOFTWARE\\Classes\\Wow6432Node", &k) != ERROR_SUCCESS) return;
    RegCloseKey(k);
    rk_link("\\Registry\\Machine\\SOFTWARE\\Wow6432Node\\Classes", "\\Registry\\Machine\\SOFTWARE\\Classes\\Wow6432Node");
    for (unsigned i = 0; i < sizeof SharedClasses / sizeof *SharedClasses; i++) {
        snprintf(l, sizeof l, "\\Registry\\Machine\\SOFTWARE\\Classes\\Wow6432Node\\%s", SharedClasses[i]);
        snprintf(t, sizeof t, "\\Registry\\Machine\\SOFTWARE\\Classes\\%s", SharedClasses[i]);
        rk_link(l, t);
    }
    for (unsigned i = 0; i < sizeof SharedKeys / sizeof *SharedKeys; i++) {
        snprintf(t, sizeof t, "\\Registry\\Machine\\SOFTWARE\\%s", SharedKeys[i]);
        snprintf(l, sizeof l, "\\Registry\\Machine\\SOFTWARE\\Wow6432Node\\%s", SharedKeys[i]);
        if (rk_exists(t)) rk_link(l, t);   /* CreateSymLink creates the missing parents of the link key */
    }
}

int rk_init(const char *hivedir)
{
    static const char *files[] = { "system", "software", "default", "sam", "security" };
    LARGE_INTEGER now; KeQuerySystemTime(&now); rk_load_time = now.QuadPart;
    InitializeListHead(&CmiHiveListHead); InitializeListHead(&CmiReparsePointsHead);
    if (!NT_SUCCESS(CmiInitializeHive(&RootHive, L""))) return -1;
    RootKey = CreateInMemoryStructure(&RootHive, RootHive.Hive.BaseBlock->RootCell);
    int n = 0;
    for (int i = 0; i < 5; i++) {   /* RegistryHives[0] is the setup hive, [1..5] the regular ones in the order of files[] */
        HIVE_LIST_ENTRY *e = &RegistryHives[i + 1];
        n += rk_mount(hivedir, files[i], e->HiveRegistryPath, e->CmHive, e->SecurityDescriptor, e->SecurityDescriptorLength);
    }
    HKEY cs;   /* as RegInitializeRegistry: CurrentControlSet is a volatile link to ControlSet001 */
    if (RegCreateKeyW(NULL, L"Registry\\Machine\\SYSTEM\\ControlSet001", &cs) == ERROR_SUCCESS) RegCloseKey(cs);
    rk_link("\\Registry\\Machine\\SYSTEM\\CurrentControlSet", "\\Registry\\Machine\\SYSTEM\\ControlSet001");
    rk_wow64_links();
    /* There is one user. The glue's TokenUser is S-1-5-32-544, so RtlOpenCurrentUser (advapi32, CEF) opens \Registry\User\<that SID> while
       every other HKCU path lands in .Default. Battle.net wrote its CacheDatabase EncryptionKey through one and read it through the other
       (failed_loading_encryption_key 1921). Make the SID key a link to .Default so both name one tree. */
    rk_link("\\Registry\\User\\S-1-5-32-544", "\\Registry\\User\\.Default");
    return n;
}

int rk_open(const char *path, int create, int *created, rk_t *out)
{
    WCHAR w[1024]; size_t i = 0;
    for (; path[i] && i < 1023; i++) w[i] = (unsigned char)path[i];
    w[i] = 0;
    HKEY hk; int made = 0;
    if (RegpCreateOrOpenKey(NULL, w, FALSE, FALSE, &hk) != ERROR_SUCCESS) {
        if (!create || RegpCreateOrOpenKey(NULL, w, TRUE, FALSE, &hk) != ERROR_SUCCESS) return RK_NOT_FOUND;
        made = 1;
    }
    PMEMKEY mk = HKEY_TO_MEMKEY(hk); out->hive = mk->RegistryHive; out->cell = mk->KeyCellOffset; free(mk);
    if (created) *created = made;
    return 0;
}

static PCM_KEY_NODE rk_node(rk_t k)
{
    PHHIVE hv = &((PCMHIVE)k.hive)->Hive;
    if (!k.hive || k.cell == HCELL_NIL || !HvIsCellAllocated(hv, k.cell)) return NULL;
    PCM_KEY_NODE n = (PCM_KEY_NODE)HvGetCell(hv, k.cell);
    return n && n->Signature == CM_KEY_NODE_SIGNATURE ? n : NULL;
}
int rk_valid(rk_t k) { return rk_node(k) != NULL; }

/* Format key info from a copy of the node with its name replaced (hive roots, link stubs) and
   LastWriteTime no older than process start (the hand-written registry always returned that time). */
static int rk_fmt_key(PHHIVE hv, PCM_KEY_NODE node, PCM_KEY_NODE namesrc, const char *tail, int cls, void *buf, unsigned len, unsigned *res)
{
    union { CM_KEY_NODE n; UCHAR b[sizeof(CM_KEY_NODE) + 1024]; } u; PCM_KEY_NODE f = &u.n;
    memcpy(f, node, FIELD_OFFSET(CM_KEY_NODE, Name));
    if (tail && (node->Flags & KEY_HIVE_ENTRY)) {
        size_t n = strlen(tail); if (n > 255) n = 255;
        memcpy(f->Name, tail, n); f->NameLength = (USHORT)n; f->Flags |= KEY_COMP_NAME;
    } else {
        PCM_KEY_NODE s = namesrc ? namesrc : node; USHORT nl = s->NameLength > 1020 ? 1020 : s->NameLength;
        memcpy(f->Name, s->Name, nl); f->NameLength = nl; f->Flags = (f->Flags & ~KEY_COMP_NAME) | (s->Flags & KEY_COMP_NAME);
    }
    if (f->LastWriteTime.QuadPart < rk_load_time) f->LastWriteTime.QuadPart = rk_load_time;
    ULONG r = 0; NTSTATUS st = CmpQueryKeyData(hv, f, NULL, NULL, (KEY_INFORMATION_CLASS)cls, buf, len, &r);
    if (res) *res = r;
    return st;
}

int rk_query_key(rk_t k, int cls, void *buf, unsigned len, unsigned *res, const char *tail)
{
    PCM_KEY_NODE n = rk_node(k); if (!n) return RK_FAIL;
    return rk_fmt_key(&((PCMHIVE)k.hive)->Hive, n, NULL, tail, cls, buf, len, res);
}

int rk_enum_key(rk_t k, unsigned idx, int cls, void *buf, unsigned len, unsigned *res)
{
    PCM_KEY_NODE n = rk_node(k); if (!n) return RK_FAIL;
    PHHIVE hv = &((PCMHIVE)k.hive)->Hive;
    HCELL_INDEX c = CmpFindSubKeyByNumber(hv, n, idx);
    if (c == HCELL_NIL) return RK_NO_MORE;
    PCM_KEY_NODE child = (PCM_KEY_NODE)HvGetCell(hv, c);
    for (PLIST_ENTRY p = CmiReparsePointsHead.Flink; p != &CmiReparsePointsHead; p = p->Flink) {
        PREPARSE_POINT rp = CONTAINING_RECORD(p, REPARSE_POINT, ListEntry);
        if (&rp->SourceHive->Hive == hv && rp->SourceKeyCellOffset == c) {   /* mount point or link: describe the target under the stub's name */
            PHHIVE dh = &rp->DestinationHive->Hive;
            return rk_fmt_key(dh, (PCM_KEY_NODE)HvGetCell(dh, rp->DestinationKeyCellOffset), child, NULL, cls, buf, len, res);
        }
    }
    return rk_fmt_key(hv, child, NULL, NULL, cls, buf, len, res);
}

static int rk_fmt_value(PHHIVE hv, HCELL_INDEX vc, int cls, void *buf, unsigned len, unsigned *res)
{
    CM_KEY_CONTROL_BLOCK kcb = { hv }; PCM_CACHED_VALUE cv = NULL; NTSTATUS st = STATUS_SUCCESS; ULONG r = 0;
    CmpQueryKeyValueData(&kcb, &cv, (PCM_KEY_VALUE)HvGetCell(hv, vc), FALSE, (KEY_VALUE_INFORMATION_CLASS)cls, buf, len, &r, &st);
    if (res) *res = r;
    return st;
}

int rk_query_value(rk_t k, const uint16_t *name, unsigned nbytes, int cls, void *buf, unsigned len, unsigned *res)
{
    PCM_KEY_NODE n = rk_node(k); if (!n) return RK_FAIL;
    PHHIVE hv = &((PCMHIVE)k.hive)->Hive;
    UNICODE_STRING us = { (USHORT)nbytes, (USHORT)nbytes, (PWSTR)name };
    HCELL_INDEX vc = CmpFindValueByName(hv, n, &us);
    return vc == HCELL_NIL ? RK_NOT_FOUND : rk_fmt_value(hv, vc, cls, buf, len, res);
}

int rk_enum_value(rk_t k, unsigned idx, int cls, void *buf, unsigned len, unsigned *res)
{
    PCM_KEY_NODE n = rk_node(k); if (!n) return RK_FAIL;
    PHHIVE hv = &((PCMHIVE)k.hive)->Hive;
    if (idx >= n->ValueList.Count) return RK_NO_MORE;
    PCELL_DATA list = (PCELL_DATA)HvGetCell(hv, n->ValueList.List);
    return rk_fmt_value(hv, list->u.KeyList[idx], cls, buf, len, res);
}

int rk_counts(rk_t k, unsigned *subkeys, unsigned *values)
{
    PCM_KEY_NODE n = rk_node(k); if (!n) return RK_FAIL;
    *subkeys = n->SubKeyCounts[Stable] + n->SubKeyCounts[Volatile]; *values = n->ValueList.Count;
    return 0;
}

/* As the kernel's CmSetValueKey: find the slot, write new or existing value, then fix up the key's maxima and time. */
int rk_set_value(rk_t k, const uint16_t *name, unsigned nbytes, unsigned type, const void *data, unsigned dlen)
{
    PCM_KEY_NODE n = rk_node(k); if (!n) return RK_FAIL;
    PHHIVE hv = &((PCMHIVE)k.hive)->Hive;
    UNICODE_STRING us = { (USHORT)nbytes, (USHORT)nbytes, (PWSTR)name };
    ULONG ci; HCELL_INDEX vc; ULONG small = 0;
    if (dlen <= CM_KEY_VALUE_SMALL && dlen) memcpy(&small, data, dlen);
    if (!HvMarkCellDirty(hv, k.cell, FALSE)) return 0xC000017Du; /* STATUS_NO_LOG_SPACE */
    if (!CmpFindNameInList(hv, &n->ValueList, &us, &ci, &vc)) return STATUS_INSUFFICIENT_RESOURCES;
    HSTORAGE_TYPE stype = HvGetCellType(k.cell); NTSTATUS st;
    if (vc == HCELL_NIL) st = CmpSetValueKeyNew(hv, n, &us, n->ValueList.Count, type, (PVOID)data, dlen, stype, small);
    else st = CmpSetValueKeyExisting(hv, vc, (PCM_KEY_VALUE)HvGetCell(hv, vc), type, (PVOID)data, dlen, stype, small);
    if (!NT_SUCCESS(st)) return st;
    if (n->MaxValueNameLen < nbytes) n->MaxValueNameLen = nbytes;
    if (n->MaxValueDataLen < dlen) n->MaxValueDataLen = dlen;
    KeQuerySystemTime(&n->LastWriteTime);
    return 0;
}

int rk_delete_value(rk_t k, const uint16_t *name, unsigned nbytes)
{
    if (!rk_node(k)) return RK_FAIL;
    WCHAR w[1024]; unsigned nc = nbytes / 2 < 1023 ? nbytes / 2 : 1023;
    memcpy(w, name, nc * 2); w[nc] = 0;
    MEMKEY mk = { k.cell, k.hive };
    LONG rc = RegDeleteValueW(MEMKEY_TO_HKEY(&mk), w);
    return rc == ERROR_SUCCESS ? 0 : rc == ERROR_FILE_NOT_FOUND ? RK_NOT_FOUND : RK_FAIL;
}

int rk_delete_key(rk_t k)
{
    PCM_KEY_NODE n = rk_node(k); if (!n) return RK_FAIL;
    if (k.hive == RootKey->RegistryHive && k.cell == RootKey->KeyCellOffset) return RK_DENIED;
    if (n->Flags & (KEY_HIVE_ENTRY | KEY_NO_DELETE)) return RK_CANNOT_DELETE;
    MEMKEY mk = { k.cell, k.hive };
    LONG rc = RegDeleteKeyW(MEMKEY_TO_HKEY(&mk), NULL);
    if (rc == ERROR_SUCCESS) { rk_gen++; return 0; }
    return rc == ERROR_ACCESS_DENIED ? RK_CANNOT_DELETE : RK_FAIL;
}
