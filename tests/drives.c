/* drives: host drive letters (Z: = host '/', dosdevices links). x86_64-w64-mingw32-gcc -O1 -o drives.exe drives.c */
#include <windows.h>
#include <stdio.h>

int main(int argc, char **argv)
{
    DWORD m = GetLogicalDrives();
    printf("GetLogicalDrives = %#lx:", m);
    for (int i = 0; i < 26; i++) if (m & (1u << i)) printf(" %c:", 'A' + i);
    printf("\n");
    for (int i = 0; i < 26; i++) {
        if (!(m & (1u << i))) continue;
        WCHAR root[4] = { L'A' + i, L':', L'\\', 0 }, lab[64] = L"", fs[32] = L"", dev[64] = L"";
        DWORD ser = 0, mcl = 0, fl = 0; ULARGE_INTEGER fr, tot, tf;
        BOOL ok = GetVolumeInformationW(root, lab, 64, &ser, &mcl, &fl, fs, 32);
        BOOL ok2 = GetDiskFreeSpaceExW(root, &fr, &tot, &tf);
        WCHAR dn[3] = { L'A' + i, L':', 0 }; QueryDosDeviceW(dn, dev, 64);
        printf("  %c: type=%u vol=%d label='%ls' serial=%08lx fs='%ls' maxcomp=%lu free=%d %lluG/%lluG dosdev='%ls'\n", 'A' + i, GetDriveTypeW(root), ok, lab, ser, fs, mcl, ok2,
               ok2 ? fr.QuadPart >> 30 : 0, ok2 ? tot.QuadPart >> 30 : 0, dev);
    }
    printf("GetDriveType(Q:\\) = %u (1 = no root)\n", GetDriveTypeW(L"Q:\\"));
    printf("Q:\\x attrs = %#lx err=%lu\n", GetFileAttributesW(L"Q:\\x"), GetLastError());

    WIN32_FIND_DATAW fd; HANDLE fh = FindFirstFileW(L"Z:\\*", &fd); int n = 0;
    printf("Z:\\* :");
    if (fh != INVALID_HANDLE_VALUE) { do { if (n++ < 40) printf(" %ls%s", fd.cFileName, fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY ? "\\" : ""); } while (FindNextFileW(fh, &fd)); FindClose(fh); }
    printf(" (%d)\n", n);
    printf("Z:\\TMP attrs = %#lx (case-insensitive)\n", GetFileAttributesW(L"Z:\\TMP"));

    const char *base = argc > 1 ? argv[1] : "Z:\\tmp\\ntdrives-test";
    char p[1024], q[1024];
    char b2[600]; snprintf(b2, sizeof b2, "%s-%lu", base, GetTickCount()); base = b2; BOOL cd;
    snprintf(p, sizeof p, "%s", base); cd = CreateDirectoryA(p, NULL); printf("CreateDirectory %s = %d err=%lu\n", p, cd, cd ? 0 : GetLastError());
    snprintf(q, sizeof q, "%s\\Some Game Folder", base); cd = CreateDirectoryA(q, NULL); printf("CreateDirectory %s = %d err=%lu\n", q, cd, cd ? 0 : GetLastError());
    /* a deep path (~240 chars, within MAX_PATH) */
    snprintf(q, sizeof q, "%s\\Some Game Folder", base);
    for (int d = 0; strlen(q) < 200; d++) { size_t l = strlen(q); snprintf(q + l, sizeof q - l, "\\Level%02d_LongishDirectoryName", d); if (!CreateDirectoryA(q, NULL)) { printf("deep mkdir fail at %s err=%lu\n", q, GetLastError()); break; } }
    size_t l = strlen(q); snprintf(q + l, sizeof q - l, "\\Data.bin");
    HANDLE f = CreateFileA(q, GENERIC_WRITE, 0, NULL, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
    DWORD w = 0; BOOL wr = f != INVALID_HANDLE_VALUE && WriteFile(f, "hello host\n", 11, &w, NULL);
    char fin[1024] = ""; if (f != INVALID_HANDLE_VALUE) { GetFinalPathNameByHandleA(f, fin, sizeof fin, 0); CloseHandle(f); }
    printf("write %u-char path: ok=%d wrote=%lu err=%lu\n  final='%s'\n", (unsigned)strlen(q), wr, w, GetLastError(), fin);
    char *up = _strdup(q); for (char *c = up + 3; *c; c++) if (*c >= 'a' && *c <= 'z') *c -= 32;
    f = CreateFileA(up, GENERIC_READ, FILE_SHARE_READ, NULL, OPEN_EXISTING, 0, NULL); char rb[32] = ""; DWORD r = 0;
    if (f != INVALID_HANDLE_VALUE) { ReadFile(f, rb, 31, &r, NULL); CloseHandle(f); }
    printf("read back via upper-cased path: %lu bytes '%.*s'\n", r, r ? (int)r - 1 : 0, rb);
    return 0;
}
